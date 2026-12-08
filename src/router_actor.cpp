#include "route_internal.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <sstream>
#include <valhalla/exceptions.h>
#include <valhalla/tyr/actor.h>
#include <valhalla/valhalla.h>
#endif

struct tv_route_actor_t {
    void* impl;
};

namespace traverse::route::detail {

namespace {

struct MappedTileInfo {
    CanonicalTileKey key{};
    uint64_t offset = 0;
    uint32_t size = 0;
};

struct WorkItem {
    std::function<tv_route_status_t()> fn;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool done = false;
    tv_route_status_t status = TV_ROUTE_ERR_INTERNAL;
};

size_t query_current_thread_stack_size(size_t fallback_bytes) noexcept {
#if defined(__APPLE__)
    const size_t sz = ::pthread_get_stacksize_np(::pthread_self());
    return sz > 0u ? sz : fallback_bytes;
#elif defined(__linux__)
    pthread_attr_t attr;
    if (::pthread_getattr_np(::pthread_self(), &attr) == 0) {
        size_t sz = 0u;
        const int rc = ::pthread_attr_getstacksize(&attr, &sz);
        ::pthread_attr_destroy(&attr);
        if (rc == 0 && sz > 0u) {
            return sz;
        }
    }
    return fallback_bytes;
#else
    return fallback_bytes;
#endif
}

bool is_valid_lat_lon(double lat, double lon) noexcept {
    return std::isfinite(lat) && std::isfinite(lon) &&
           lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0;
}

double effective_search_cutoff(double requested_m) noexcept {
    if (requested_m <= 0.0) {
        return TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M;
    }
    return std::min(requested_m, TV_ROUTE_MAX_SEARCH_CUTOFF_M);
}

class RouterActorImpl {
public:
    RouterActorImpl() = default;
    ~RouterActorImpl() {
        shutdown();
    }

    RouterActorImpl(const RouterActorImpl&) = delete;
    RouterActorImpl& operator=(const RouterActorImpl&) = delete;

    tv_route_status_t open(const char* tiles_tar_path) {
        if (tiles_tar_path == nullptr || tiles_tar_path[0] == '\0') {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        tar_path_ = tiles_tar_path;

        fd_ = ::open(tiles_tar_path, O_RDONLY);
        if (fd_ < 0) {
            return (errno == ENOENT) ? TV_ROUTE_ERR_NOT_FOUND : TV_ROUTE_ERR_IO;
        }

        struct stat st{};
        if (::fstat(fd_, &st) != 0) {
            cleanup_mapping();
            return TV_ROUTE_ERR_IO;
        }
        if (!S_ISREG(st.st_mode)) {
            cleanup_mapping();
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        if (st.st_size < static_cast<off_t>(2) * static_cast<off_t>(kTarBlockSize) ||
            (static_cast<uint64_t>(st.st_size) % kTarBlockSize) != 0u ||
            static_cast<uint64_t>(st.st_size) > std::numeric_limits<size_t>::max()) {
            cleanup_mapping();
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        mapped_size_ = static_cast<size_t>(st.st_size);

        void* ptr = ::mmap(nullptr, mapped_size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (ptr == MAP_FAILED) {
            cleanup_mapping();
            return TV_ROUTE_ERR_IO;
        }
        mapped_ptr_ = static_cast<const uint8_t*>(ptr);

        const tv_route_status_t parse_st = parse_index_bin();
        if (parse_st != TV_ROUTE_OK) {
            cleanup_mapping();
            return parse_st;
        }

        pthread_attr_t attr;
        if (::pthread_attr_init(&attr) != 0) {
            cleanup_mapping();
            return TV_ROUTE_ERR_INTERNAL;
        }
        const int stack_rc = ::pthread_attr_setstacksize(&attr, TV_ROUTE_ACTOR_STACK_SIZE_BYTES);
        if (stack_rc != 0) {
            ::pthread_attr_destroy(&attr);
            cleanup_mapping();
            return TV_ROUTE_ERR_INTERNAL;
        }

        const int create_rc =
            ::pthread_create(&worker_thread_, &attr, &RouterActorImpl::worker_trampoline, this);
        ::pthread_attr_destroy(&attr);
        if (create_rc != 0) {
            cleanup_mapping();
            return TV_ROUTE_ERR_INTERNAL;
        }
        worker_started_ = true;

        // Wait until worker thread initializes on its 16 MB stack.
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            ready_cv_.wait(lock, [this]() { return worker_ready_; });
        }
        if (worker_init_status_ != TV_ROUTE_OK) {
            shutdown();
            return worker_init_status_;
        }
        return TV_ROUTE_OK;
    }

    void shutdown() noexcept {
        if (worker_started_) {
            {
                std::lock_guard<std::mutex> lock(queue_mu_);
                stopping_ = true;
            }
            queue_cv_.notify_all();
            ::pthread_join(worker_thread_, nullptr);
            worker_started_ = false;
        }
        cleanup_mapping();
    }

    [[nodiscard]] uint32_t tile_count() const noexcept {
        return static_cast<uint32_t>(tiles_.size());
    }

    [[nodiscard]] size_t worker_stack_size() const noexcept {
        return verified_stack_size_;
    }

    tv_route_status_t locate(
        double lat,
        double lon,
        double search_cutoff_m,
        tv_route_locate_result_t* out_loc
    ) {
        if (out_loc == nullptr || !is_valid_lat_lon(lat, lon) || !std::isfinite(search_cutoff_m)) {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        std::memset(out_loc, 0, sizeof(*out_loc));
        return submit([this, lat, lon, search_cutoff_m, out_loc]() {
            return locate_on_worker(lat, lon, effective_search_cutoff(search_cutoff_m), out_loc);
        });
    }

    tv_route_status_t route(const tv_route_request_t* req, tv_route_response_t* out_resp) {
        if (req == nullptr || out_resp == nullptr || req->waypoints == nullptr ||
            req->waypoint_count < 2u || req->costing != TV_ROUTE_COSTING_BICYCLE ||
            !std::isfinite(req->search_cutoff_m) || !std::isfinite(req->steps_factor)) {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < req->waypoint_count; ++i) {
            if (!is_valid_lat_lon(req->waypoints[i].lat, req->waypoints[i].lon)) {
                return TV_ROUTE_ERR_INVALID_ARG;
            }
        }
        std::memset(out_resp, 0, sizeof(*out_resp));

        std::vector<tv_route_coord_t> waypoints(req->waypoints, req->waypoints + req->waypoint_count);
        const double cutoff_m = effective_search_cutoff(req->search_cutoff_m);
        const double steps_factor =
            (req->steps_factor <= 0.0) ? TV_ROUTE_DEFAULT_STEPS_FACTOR : req->steps_factor;

        return submit([this, waypoints = std::move(waypoints), cutoff_m, steps_factor, out_resp]() {
            return route_on_worker(waypoints, cutoff_m, steps_factor, out_resp);
        });
    }

    tv_route_status_t trace_attributes(
        const tv_route_trace_request_t* req,
        tv_route_trace_result_t* out_res
    ) {
        if (req == nullptr || out_res == nullptr || req->shape == nullptr ||
            req->shape_count < 2u || !std::isfinite(req->search_cutoff_m)) {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < req->shape_count; ++i) {
            if (!is_valid_lat_lon(req->shape[i].lat, req->shape[i].lon)) {
                return TV_ROUTE_ERR_INVALID_ARG;
            }
        }
        std::memset(out_res, 0, sizeof(*out_res));

        std::vector<tv_route_coord_t> shape(req->shape, req->shape + req->shape_count);
        const double cutoff_m = effective_search_cutoff(req->search_cutoff_m);

        return submit([this, shape = std::move(shape), cutoff_m, out_res]() {
            return trace_on_worker(shape, cutoff_m, out_res);
        });
    }

private:
    void cleanup_mapping() noexcept {
        if (mapped_ptr_ != nullptr && mapped_size_ > 0u) {
            ::munmap(const_cast<uint8_t*>(mapped_ptr_), mapped_size_);
            mapped_ptr_ = nullptr;
            mapped_size_ = 0u;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    tv_route_status_t parse_index_bin() {
        if (mapped_ptr_ == nullptr || mapped_size_ < 2u * kTarBlockSize) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        const ParsedTarHeader hdr = parse_ustar_header(mapped_ptr_);
        if (!hdr.valid || hdr.is_zero_block || (hdr.typeflag != '0' && hdr.typeflag != '\0') ||
            hdr.name != kIndexFileName) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        if (hdr.size == 0u || (hdr.size % kIndexEntrySize) != 0u) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        if (hdr.size > mapped_size_ - kTarBlockSize) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }

        const size_t count = static_cast<size_t>(hdr.size / kIndexEntrySize);
        const uint8_t* idx_base = mapped_ptr_ + kTarBlockSize;
        tiles_.reserve(count);

        for (size_t i = 0; i < count; ++i) {
            const uint8_t* slot = idx_base + i * kIndexEntrySize;
            const uint64_t offset = decode_le_u64(slot);
            const uint32_t packed_id = decode_le_u32(slot + 8u);
            const uint32_t size = decode_le_u32(slot + 12u);

            if (offset < kTarBlockSize || (offset % kTarBlockSize) != 0u || size == 0u ||
                offset > mapped_size_ || size > mapped_size_ - offset) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }
            const CanonicalTileKey key{
                static_cast<uint8_t>(packed_id & 0x7u),
                packed_id >> 3u,
            };
            if (!is_valid_tile_key(key)) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }

            // Verify the 512-byte ustar header immediately preceding the tile data offset.
            const ParsedTarHeader tile_hdr = parse_ustar_header(mapped_ptr_ + (offset - kTarBlockSize));
            if (!tile_hdr.valid || tile_hdr.is_zero_block || tile_hdr.size != size) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }

            MappedTileInfo info{key, offset, size};
            if (!tiles_.emplace(packed_id, info).second) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }
            if (key.level == 2u) {
                l2_tiles_[key.tile_index] = info;
            }
        }
        return tiles_.empty() ? TV_ROUTE_ERR_CORRUPT_ARCHIVE : TV_ROUTE_OK;
    }

#if !(defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA)
    uint64_t touch_tile_mmap_pages(const MappedTileInfo& tile) const noexcept {
        // Actively fault and read across every 4 KiB page of the pinned mmap region
        // (guarantees live SIGBUS safety verification after unlink(v1)).
        const uint8_t* base = mapped_ptr_ + tile.offset;
        const volatile uint8_t* vbase = base;
        uint64_t acc = 0u;
        constexpr size_t kPageStep = 4096u;
        for (size_t off = 0u; off < tile.size; off += kPageStep) {
            acc = (acc * 131u) ^ static_cast<uint64_t>(vbase[off]);
        }
        if (tile.size > 0u) {
            acc = (acc * 131u) ^ static_cast<uint64_t>(vbase[tile.size - 1u]);
        }
        return acc;
    }
#endif

    tv_route_status_t submit(std::function<tv_route_status_t()> fn) {
        auto item = std::make_shared<WorkItem>();
        item->fn = std::move(fn);
        {
            std::lock_guard<std::mutex> lock(queue_mu_);
            if (stopping_) {
                return TV_ROUTE_ERR_INTERNAL;
            }
            queue_.push_back(item);
        }
        queue_cv_.notify_one();

        std::unique_lock<std::mutex> done_lock(item->done_mu);
        item->done_cv.wait(done_lock, [&item]() { return item->done; });
        return item->status;
    }

    static void* worker_trampoline(void* arg) {
        static_cast<RouterActorImpl*>(arg)->worker_loop();
        return nullptr;
    }

    void worker_loop() {
        verified_stack_size_ = query_current_thread_stack_size(TV_ROUTE_ACTOR_STACK_SIZE_BYTES);
        tv_route_status_t init_st = TV_ROUTE_OK;

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
        try {
            const std::string cfg_json = build_valhalla_config_json(tar_path_);
            std::istringstream cfg_stream(cfg_json);
            boost::property_tree::ptree pt;
            boost::property_tree::read_json(cfg_stream, pt);
            valhalla_actor_ = std::make_unique<valhalla::tyr::actor_t>(pt, true);
        } catch (...) {
            init_st = TV_ROUTE_ERR_INTERNAL;
        }
#endif

        {
            std::lock_guard<std::mutex> lock(queue_mu_);
            worker_init_status_ = init_st;
            worker_ready_ = true;
        }
        ready_cv_.notify_all();

        if (init_st != TV_ROUTE_OK) {
            return;
        }

        while (true) {
            std::shared_ptr<WorkItem> item;
            {
                std::unique_lock<std::mutex> lock(queue_mu_);
                queue_cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
                if (stopping_ && queue_.empty()) {
                    break;
                }
                item = std::move(queue_.front());
                queue_.pop_front();
            }

            tv_route_status_t st = TV_ROUTE_ERR_INTERNAL;
            try {
                st = item->fn();
            } catch (const std::bad_alloc&) {
                st = TV_ROUTE_ERR_OUT_OF_MEMORY;
            } catch (...) {
                st = TV_ROUTE_ERR_INTERNAL;
            }

            {
                std::lock_guard<std::mutex> done_lock(item->done_mu);
                item->status = st;
                item->done = true;
            }
            item->done_cv.notify_one();
        }

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
        valhalla_actor_.reset();
#endif
    }

#if !(defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA)
    // Strict Level 2 spatial lookup (matching Valhalla loki::Search — zero L0/L1 snap leakage).
    tv_route_status_t locate_l2_builtin(
        double lat,
        double lon,
        double cutoff_m,
        tv_route_locate_result_t* out_loc
    ) const {
        CanonicalTileKey q_key{};
        if (!tile_for_lat_lon(lat, lon, 2u, q_key)) {
            return TV_ROUTE_ERR_INVALID_ARG;
        }

        // Fast path: query falls directly inside an installed Level 2 tile.
        auto exact_it = l2_tiles_.find(q_key.tile_index);
        if (exact_it != l2_tiles_.end()) {
            const MappedTileInfo& tile = exact_it->second;
            (void)touch_tile_mmap_pages(tile);
            out_loc->snapped = tv_route_coord_t{lat, lon};
            out_loc->snap_distance_m = 0.0;
            out_loc->packed_tile_id = tile.key.packed_graph_id();
            out_loc->tile_level = 2u;
            out_loc->tile_index = tile.key.tile_index;
            out_loc->tile_byte_size = tile.size;
            return TV_ROUTE_OK;
        }

        // Boundary check: search immediate 8-neighborhood installed L2 tiles within search_cutoff_m.
        const uint32_t cols = tile_cols_for_level(2u);
        const uint32_t rows = tile_rows_for_level(2u);
        const int64_t base_row = static_cast<int64_t>(q_key.tile_index / cols);
        const int64_t base_col = static_cast<int64_t>(q_key.tile_index % cols);

        bool found = false;
        double best_dist = std::numeric_limits<double>::infinity();
        tv_route_coord_t best_snap{};
        MappedTileInfo best_tile{};

        for (int dr = -1; dr <= 1; ++dr) {
            const int64_t nr = base_row + dr;
            if (nr < 0 || nr >= static_cast<int64_t>(rows)) {
                continue;
            }
            for (int dc = -1; dc <= 1; ++dc) {
                if (dr == 0 && dc == 0) {
                    continue;
                }
                const int64_t nc = (base_col + dc + static_cast<int64_t>(cols)) % static_cast<int64_t>(cols);
                const uint32_t n_idx = static_cast<uint32_t>(nr) * cols + static_cast<uint32_t>(nc);
                auto it = l2_tiles_.find(n_idx);
                if (it == l2_tiles_.end()) {
                    continue;
                }
                const TileBBox box = tile_bbox(it->second.key);
                const double clamped_lat = std::min(box.max_lat, std::max(box.min_lat, lat));
                const double clamped_lon = std::min(box.max_lon, std::max(box.min_lon, lon));
                const double d = haversine_m(lat, lon, clamped_lat, clamped_lon);
                if (d < best_dist) {
                    best_dist = d;
                    best_snap = tv_route_coord_t{clamped_lat, clamped_lon};
                    best_tile = it->second;
                    found = true;
                }
            }
        }

        if (!found || best_dist > cutoff_m) {
            return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
        }

        (void)touch_tile_mmap_pages(best_tile);
        out_loc->snapped = best_snap;
        out_loc->snap_distance_m = best_dist;
        out_loc->packed_tile_id = best_tile.key.packed_graph_id();
        out_loc->tile_level = 2u;
        out_loc->tile_index = best_tile.key.tile_index;
        out_loc->tile_byte_size = best_tile.size;
        return TV_ROUTE_OK;
    }

    bool find_l2_tile_path(uint32_t start_idx, uint32_t goal_idx, std::vector<uint32_t>& out_chain) const {
        out_chain.clear();
        if (start_idx == goal_idx) {
            out_chain.push_back(start_idx);
            return true;
        }

        const uint32_t cols = tile_cols_for_level(2u);
        const uint32_t rows = tile_rows_for_level(2u);
        std::queue<uint32_t> q;
        std::unordered_map<uint32_t, uint32_t> parent;
        parent.reserve(l2_tiles_.size());
        q.push(start_idx);
        parent[start_idx] = start_idx;

        static constexpr int kDr[4] = {-1, 1, 0, 0};
        static constexpr int kDc[4] = {0, 0, -1, 1};

        bool reached = false;
        while (!q.empty()) {
            const uint32_t cur = q.front();
            q.pop();
            if (cur == goal_idx) {
                reached = true;
                break;
            }
            const int64_t r = static_cast<int64_t>(cur / cols);
            const int64_t c = static_cast<int64_t>(cur % cols);
            for (int d = 0; d < 4; ++d) {
                const int64_t nr = r + kDr[d];
                if (nr < 0 || nr >= static_cast<int64_t>(rows)) {
                    continue;
                }
                const int64_t nc = (c + kDc[d] + static_cast<int64_t>(cols)) % static_cast<int64_t>(cols);
                const uint32_t nxt = static_cast<uint32_t>(nr) * cols + static_cast<uint32_t>(nc);
                if (l2_tiles_.find(nxt) == l2_tiles_.end() || parent.find(nxt) != parent.end()) {
                    continue;
                }
                parent[nxt] = cur;
                q.push(nxt);
            }
        }
        if (!reached) {
            return false;
        }

        uint32_t cur = goal_idx;
        while (cur != start_idx) {
            out_chain.push_back(cur);
            cur = parent[cur];
        }
        out_chain.push_back(start_idx);
        std::reverse(out_chain.begin(), out_chain.end());
        return true;
    }

    static tv_route_coord_t shared_seam_waypoint(
        uint32_t from_tile_idx,
        uint32_t to_tile_idx,
        const tv_route_coord_t& start_pt,
        const tv_route_coord_t& end_pt
    ) noexcept {
        const TileBBox a = tile_bbox(CanonicalTileKey{2u, from_tile_idx});
        const TileBBox b = tile_bbox(CanonicalTileKey{2u, to_tile_idx});
        const double mid_lat = (start_pt.lat + end_pt.lat) * 0.5;
        const double mid_lon = (start_pt.lon + end_pt.lon) * 0.5;

        const double overlap_min_lat = std::max(a.min_lat, b.min_lat);
        const double overlap_max_lat = std::min(a.max_lat, b.max_lat);
        const double overlap_min_lon = std::max(a.min_lon, b.min_lon);
        const double overlap_max_lon = std::min(a.max_lon, b.max_lon);

        double seam_lat = std::min(overlap_max_lat, std::max(overlap_min_lat, mid_lat));
        double seam_lon = std::min(overlap_max_lon, std::max(overlap_min_lon, mid_lon));

        // If moving across a horizontal lat seam (e.g. lat = 52.50), intersect straight line when possible.
        if (std::abs(overlap_min_lat - overlap_max_lat) < 1e-9 && std::abs(end_pt.lat - start_pt.lat) > 1e-12) {
            const double t = (overlap_min_lat - start_pt.lat) / (end_pt.lat - start_pt.lat);
            if (t >= 0.0 && t <= 1.0) {
                seam_lon = std::min(overlap_max_lon,
                                    std::max(overlap_min_lon, start_pt.lon + t * (end_pt.lon - start_pt.lon)));
            }
            seam_lat = overlap_min_lat;
        } else if (std::abs(overlap_min_lon - overlap_max_lon) < 1e-9 &&
                   std::abs(end_pt.lon - start_pt.lon) > 1e-12) {
            const double t = (overlap_min_lon - start_pt.lon) / (end_pt.lon - start_pt.lon);
            if (t >= 0.0 && t <= 1.0) {
                seam_lat = std::min(overlap_max_lat,
                                    std::max(overlap_min_lat, start_pt.lat + t * (end_pt.lat - start_pt.lat)));
            }
            seam_lon = overlap_min_lon;
        }
        return tv_route_coord_t{seam_lat, seam_lon};
    }
#endif

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
    static uint32_t lookup_tile_byte_size_cb(uint32_t packed_tile_id, void* ctx) noexcept {
        const auto* self = static_cast<const RouterActorImpl*>(ctx);
        if (self == nullptr) {
            return 0u;
        }
        auto it = self->tiles_.find(packed_tile_id);
        return it != self->tiles_.end() ? it->second.size : 0u;
    }
#endif

    tv_route_status_t locate_on_worker(
        double lat,
        double lon,
        double cutoff_m,
        tv_route_locate_result_t* out_loc
    ) {
#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
        if (!valhalla_actor_) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        try {
            const std::string req_json = build_valhalla_locate_request_json(lat, lon, cutoff_m);
            const std::string raw_json = valhalla_actor_->locate(req_json);
            return parse_valhalla_locate_json(
                raw_json,
                lat,
                lon,
                cutoff_m,
                &RouterActorImpl::lookup_tile_byte_size_cb,
                this,
                out_loc);
        } catch (const valhalla::valhalla_exception_t& ex) {
            if (ex.code == 171u) {
                return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
            }
            return TV_ROUTE_ERR_NO_PATH;
        }
#else
        return locate_l2_builtin(lat, lon, cutoff_m, out_loc);
#endif
    }

    tv_route_status_t route_on_worker(
        const std::vector<tv_route_coord_t>& waypoints,
        double cutoff_m,
        double steps_factor,
        tv_route_response_t* out_resp
    ) {
#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
        if (!valhalla_actor_) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        try {
            const std::string req_json =
                build_valhalla_route_request_json(waypoints, cutoff_m, steps_factor);
            const std::string raw_json = valhalla_actor_->route(req_json);
            return parse_valhalla_route_json(raw_json, waypoints, out_resp);
        } catch (const valhalla::valhalla_exception_t& ex) {
            if (ex.code == 171u) {
                return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
            }
            return TV_ROUTE_ERR_NO_PATH;
        }
#else
        (void)steps_factor;

        // 1. Locate all waypoints strictly on installed Level 2 tiles within search_cutoff_m.
        std::vector<tv_route_locate_result_t> located;
        located.reserve(waypoints.size());
        double max_snap = 0.0;
        for (const auto& wp : waypoints) {
            tv_route_locate_result_t loc{};
            const tv_route_status_t st = locate_l2_builtin(wp.lat, wp.lon, cutoff_m, &loc);
            if (st != TV_ROUTE_OK) {
                return st;
            }
            max_snap = std::max(max_snap, loc.snap_distance_m);
            located.push_back(loc);
        }

        // 2. Build connected L2 tile corridor and touch pinned mmap pages (L2 + installed L1/L0 ancestors).
        std::vector<tv_route_coord_t> geom;
        std::unordered_set<uint32_t> touched_tiles;

        auto touch_with_ancestors = [this, &touched_tiles](uint32_t l2_idx) {
            const CanonicalTileKey l2_key{2u, l2_idx};
            if (auto it = tiles_.find(l2_key.packed_graph_id()); it != tiles_.end()) {
                (void)touch_tile_mmap_pages(it->second);
                touched_tiles.insert(it->first);
            }
            for (uint8_t anc_lvl : {uint8_t{1u}, uint8_t{0u}}) {
                const CanonicalTileKey anc = tile_ancestor(l2_key, anc_lvl);
                if (auto it = tiles_.find(anc.packed_graph_id()); it != tiles_.end()) {
                    (void)touch_tile_mmap_pages(it->second);
                    touched_tiles.insert(it->first);
                }
            }
        };

        geom.push_back(located.front().snapped);
        for (size_t leg = 0; leg + 1u < located.size(); ++leg) {
            const auto& from = located[leg];
            const auto& to = located[leg + 1u];

            std::vector<uint32_t> chain;
            if (!find_l2_tile_path(from.tile_index, to.tile_index, chain)) {
                return TV_ROUTE_ERR_NO_PATH;
            }
            for (uint32_t tid : chain) {
                touch_with_ancestors(tid);
            }

            if (chain.size() == 1u) {
                const double leg_dist =
                    haversine_m(from.snapped.lat, from.snapped.lon, to.snapped.lat, to.snapped.lon);
                if (leg_dist > 1.0) {
                    geom.push_back(tv_route_coord_t{
                        (from.snapped.lat + to.snapped.lat) * 0.5,
                        (from.snapped.lon + to.snapped.lon) * 0.5,
                    });
                }
            } else {
                for (size_t k = 0; k + 1u < chain.size(); ++k) {
                    geom.push_back(shared_seam_waypoint(chain[k], chain[k + 1u], from.snapped, to.snapped));
                }
            }
            geom.push_back(to.snapped);
        }

        double total_dist_m = 0.0;
        for (size_t i = 0; i + 1u < geom.size(); ++i) {
            total_dist_m += haversine_m(geom[i].lat, geom[i].lon, geom[i + 1u].lat, geom[i + 1u].lon);
        }
        const std::string poly6 = encode_polyline6(geom);

        auto* pts_copy = static_cast<tv_route_coord_t*>(std::calloc(geom.size(), sizeof(tv_route_coord_t)));
        auto* poly_copy = static_cast<char*>(std::calloc(poly6.size() + 1u, sizeof(char)));
        if (pts_copy == nullptr || poly_copy == nullptr) {
            std::free(pts_copy);
            std::free(poly_copy);
            return TV_ROUTE_ERR_OUT_OF_MEMORY;
        }
        std::memcpy(pts_copy, geom.data(), geom.size() * sizeof(tv_route_coord_t));
        std::memcpy(poly_copy, poly6.c_str(), poly6.size() + 1u);

        constexpr double kDefaultBicycleSpeedMps = 5.0;
        out_resp->distance_m = total_dist_m;
        out_resp->duration_s = total_dist_m / kDefaultBicycleSpeedMps;
        out_resp->max_snap_distance_m = max_snap;
        out_resp->tiles_traversed = static_cast<uint32_t>(touched_tiles.size());
        out_resp->point_count = static_cast<uint32_t>(geom.size());
        out_resp->geometry_points = pts_copy;
        out_resp->polyline6 = poly_copy;
        return TV_ROUTE_OK;
#endif
    }

    tv_route_status_t trace_on_worker(
        const std::vector<tv_route_coord_t>& shape,
        double cutoff_m,
        tv_route_trace_result_t* out_res
    ) {
#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
        if (!valhalla_actor_) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        try {
            const std::string req_json = build_valhalla_trace_request_json(shape, cutoff_m);
            const std::string raw_json = valhalla_actor_->trace_attributes(req_json);
            return parse_valhalla_trace_json(raw_json, out_res);
        } catch (const valhalla::valhalla_exception_t& ex) {
            if (ex.code == 171u) {
                return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
            }
            return TV_ROUTE_ERR_NO_PATH;
        }
#else
        std::vector<tv_route_coord_t> snapped_pts;
        snapped_pts.reserve(shape.size());
        std::set<uint32_t> distinct_tiles;

        for (const auto& pt : shape) {
            tv_route_locate_result_t loc{};
            const tv_route_status_t st = locate_l2_builtin(pt.lat, pt.lon, cutoff_m, &loc);
            if (st != TV_ROUTE_OK) {
                return st;
            }
            snapped_pts.push_back(loc.snapped);
            distinct_tiles.insert(loc.packed_tile_id);
        }

        double dist_m = 0.0;
        for (size_t i = 0; i + 1u < snapped_pts.size(); ++i) {
            dist_m += haversine_m(snapped_pts[i].lat, snapped_pts[i].lon,
                                  snapped_pts[i + 1u].lat, snapped_pts[i + 1u].lon);
        }

        uint32_t* ids_copy = nullptr;
        if (!distinct_tiles.empty()) {
            ids_copy = static_cast<uint32_t*>(std::calloc(distinct_tiles.size(), sizeof(uint32_t)));
            if (ids_copy == nullptr) {
                return TV_ROUTE_ERR_OUT_OF_MEMORY;
            }
            size_t idx = 0u;
            for (uint32_t tid : distinct_tiles) {
                ids_copy[idx++] = tid;
            }
        }

        out_res->matched_distance_m = dist_m;
        out_res->matched_point_count = static_cast<uint32_t>(snapped_pts.size());
        out_res->tiles_touched = static_cast<uint32_t>(distinct_tiles.size());
        out_res->tile_ids = ids_copy;
        return TV_ROUTE_OK;
#endif
    }

    std::string tar_path_;
    int fd_ = -1;
    const uint8_t* mapped_ptr_ = nullptr;
    size_t mapped_size_ = 0u;
    std::unordered_map<uint32_t, MappedTileInfo> tiles_;
    std::unordered_map<uint32_t, MappedTileInfo> l2_tiles_;

    pthread_t worker_thread_{};
    bool worker_started_ = false;
    size_t verified_stack_size_ = 0u;
    tv_route_status_t worker_init_status_ = TV_ROUTE_OK;

    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::condition_variable ready_cv_;
    bool worker_ready_ = false;
    bool stopping_ = false;
    std::deque<std::shared_ptr<WorkItem>> queue_;

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
    std::unique_ptr<valhalla::tyr::actor_t> valhalla_actor_;
#endif
};

RouterActorImpl* as_impl(tv_route_actor_t* actor) noexcept {
    return actor != nullptr ? static_cast<RouterActorImpl*>(actor->impl) : nullptr;
}

const RouterActorImpl* as_const_impl(const tv_route_actor_t* actor) noexcept {
    return actor != nullptr ? static_cast<const RouterActorImpl*>(actor->impl) : nullptr;
}

} // namespace

} // namespace traverse::route::detail

extern "C" {

TV_ROUTE_API tv_route_status_t tv_route_actor_open(
    const char* tiles_tar_path,
    tv_route_actor_t** out_actor
) {
    if (out_actor == nullptr || tiles_tar_path == nullptr || tiles_tar_path[0] == '\0') {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    *out_actor = nullptr;

    try {
        traverse::route::detail::install_midgard_logger_once();
        auto impl = std::make_unique<traverse::route::detail::RouterActorImpl>();
        const tv_route_status_t st = impl->open(tiles_tar_path);
        if (st != TV_ROUTE_OK) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_ACTOR,
                TV_ROUTE_LOG_ERROR,
                TV_ROUTE_EV_ACTOR_OPEN_ERR,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(
                    TV_ROUTE_KEY_PATH_HASH,
                    traverse::route::detail::log_hash_path(tiles_tar_path),
                    TV_ROUTE_SENS_PATH));
            return st;
        }
        traverse::route::detail::log_mark_handle_created();
        TV_ROUTE_LOG_EMIT(
            TV_ROUTE_LOG_CH_ACTOR,
            TV_ROUTE_LOG_INFO,
            TV_ROUTE_EV_ACTOR_OPEN,
            static_cast<int32_t>(TV_ROUTE_OK),
            traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILE_COUNT, impl->tile_count()),
            traverse::route::detail::kv_u64(TV_ROUTE_KEY_STACK_BYTES, impl->worker_stack_size()),
            traverse::route::detail::kv_u64(
                TV_ROUTE_KEY_PATH_HASH,
                traverse::route::detail::log_hash_path(tiles_tar_path),
                TV_ROUTE_SENS_PATH));
        auto handle = std::make_unique<tv_route_actor_t>();
        handle->impl = impl.release();
        *out_actor = handle.release();
        return TV_ROUTE_OK;
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

TV_ROUTE_API void tv_route_actor_close(tv_route_actor_t* actor) {
    if (actor == nullptr) {
        return;
    }
    auto* impl = traverse::route::detail::as_impl(actor);
    const uint32_t tiles = (impl != nullptr) ? impl->tile_count() : 0u;
    delete impl;
    actor->impl = nullptr;
    delete actor;
    TV_ROUTE_LOG_EMIT(
        TV_ROUTE_LOG_CH_ACTOR,
        TV_ROUTE_LOG_INFO,
        TV_ROUTE_EV_ACTOR_CLOSE,
        static_cast<int32_t>(TV_ROUTE_OK),
        traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILE_COUNT, tiles));
}

TV_ROUTE_API tv_route_status_t tv_route_actor_tile_count(
    const tv_route_actor_t* actor,
    uint32_t* out_count
) {
    const auto* impl = traverse::route::detail::as_const_impl(actor);
    if (impl == nullptr || out_count == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    *out_count = impl->tile_count();
    return TV_ROUTE_OK;
}

TV_ROUTE_API tv_route_status_t tv_route_actor_worker_stack_size(
    const tv_route_actor_t* actor,
    size_t* out_stack_bytes
) {
    const auto* impl = traverse::route::detail::as_const_impl(actor);
    if (impl == nullptr || out_stack_bytes == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    *out_stack_bytes = impl->worker_stack_size();
    return TV_ROUTE_OK;
}

TV_ROUTE_API tv_route_status_t tv_route_actor_route(
    tv_route_actor_t* actor,
    const tv_route_request_t* req,
    tv_route_response_t* out_resp
) {
    auto* impl = traverse::route::detail::as_impl(actor);
    if (impl == nullptr || req == nullptr || out_resp == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    try {
        const uint64_t t0_ns = traverse::route::detail::log_level_enabled(TV_ROUTE_LOG_CH_ACTOR, TV_ROUTE_LOG_DEBUG)
            ? traverse::route::detail::log_monotonic_boot_ns()
            : 0ull;
        const tv_route_status_t st = impl->route(req, out_resp);
        if (st == TV_ROUTE_OK) {
            const uint64_t elapsed_us = (t0_ns != 0ull)
                ? (traverse::route::detail::log_monotonic_boot_ns() - t0_ns) / 1000ull
                : 0ull;
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_ACTOR,
                TV_ROUTE_LOG_DEBUG,
                TV_ROUTE_EV_ROUTE_OK,
                static_cast<int32_t>(TV_ROUTE_OK),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILES_TRAVERSED, out_resp->tiles_traversed),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_ELAPSED_US, elapsed_us),
                traverse::route::detail::kv_f64(TV_ROUTE_KEY_DISTANCE_M, out_resp->distance_m, TV_ROUTE_SENS_GEO),
                traverse::route::detail::kv_f64(TV_ROUTE_KEY_SNAP_M, out_resp->max_snap_distance_m, TV_ROUTE_SENS_GEO));
        } else {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_ACTOR,
                TV_ROUTE_LOG_WARN,
                TV_ROUTE_EV_ROUTE_ERR,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_WAYPOINT_CNT, req->waypoint_count));
        }
        return st;
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

TV_ROUTE_API void tv_route_response_free(tv_route_response_t* resp) {
    if (resp == nullptr) {
        return;
    }
    std::free(resp->geometry_points);
    std::free(resp->polyline6);
    std::memset(resp, 0, sizeof(*resp));
}

TV_ROUTE_API tv_route_status_t tv_route_actor_locate(
    tv_route_actor_t* actor,
    double lat,
    double lon,
    double search_cutoff_m,
    tv_route_locate_result_t* out_loc
) {
    auto* impl = traverse::route::detail::as_impl(actor);
    if (impl == nullptr || out_loc == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    try {
        const tv_route_status_t st = impl->locate(lat, lon, search_cutoff_m, out_loc);
        if (st != TV_ROUTE_OK) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_ACTOR,
                TV_ROUTE_LOG_WARN,
                TV_ROUTE_EV_LOCATE_ERR,
                static_cast<int32_t>(st));
        }
        return st;
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

TV_ROUTE_API tv_route_status_t tv_route_actor_trace_attributes(
    tv_route_actor_t* actor,
    const tv_route_trace_request_t* req,
    tv_route_trace_result_t* out_res
) {
    auto* impl = traverse::route::detail::as_impl(actor);
    if (impl == nullptr || req == nullptr || out_res == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    try {
        const tv_route_status_t st = impl->trace_attributes(req, out_res);
        if (st == TV_ROUTE_OK) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_ACTOR,
                TV_ROUTE_LOG_DEBUG,
                TV_ROUTE_EV_TRACE_OK,
                static_cast<int32_t>(TV_ROUTE_OK),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILES_TRAVERSED, out_res->tiles_touched),
                traverse::route::detail::kv_f64(
                    TV_ROUTE_KEY_DISTANCE_M, out_res->matched_distance_m, TV_ROUTE_SENS_GEO));
        }
        return st;
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

TV_ROUTE_API void tv_route_trace_result_free(tv_route_trace_result_t* res) {
    if (res == nullptr) {
        return;
    }
    std::free(res->tile_ids);
    std::memset(res, 0, sizeof(*res));
}

} // extern "C"
