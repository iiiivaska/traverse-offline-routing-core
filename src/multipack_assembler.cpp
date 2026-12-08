#include "route_internal.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace traverse::route::detail {

namespace {

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() {
        reset();
    }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(other.fd_) {
        other.fd_ = -1;
    }
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    int release() noexcept {
        const int prev = fd_;
        fd_ = -1;
        return prev;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

class ScopedTempFile {
public:
    explicit ScopedTempFile(std::string path) : path_(std::move(path)) {}
    ~ScopedTempFile() {
        if (armed_ && !path_.empty()) {
            ::unlink(path_.c_str());
        }
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;

    void disarm() noexcept { armed_ = false; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
    bool armed_ = true;
};

bool pread_exact(int fd, uint8_t* dst, size_t len, uint64_t offset) noexcept {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(fd, dst + done, len - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

tv_route_status_t write_all(int fd, const uint8_t* src, size_t len) noexcept {
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::write(fd, src + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENOSPC || errno == EDQUOT) {
                return TV_ROUTE_ERR_NO_SPACE;
            }
            return TV_ROUTE_ERR_IO;
        }
        if (n == 0) {
            return TV_ROUTE_ERR_IO;
        }
        done += static_cast<size_t>(n);
    }
    return TV_ROUTE_OK;
}

tv_route_status_t write_zeros(int fd, size_t len) noexcept {
    static constexpr uint8_t kZeros[1024]{};
    size_t remaining = len;
    while (remaining > 0u) {
        const size_t chunk = std::min(remaining, sizeof(kZeros));
        const tv_route_status_t st = write_all(fd, kZeros, chunk);
        if (st != TV_ROUTE_OK) {
            return st;
        }
        remaining -= chunk;
    }
    return TV_ROUTE_OK;
}

tv_route_status_t fsync_fd(int fd) noexcept {
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == ENOSPC || errno == EDQUOT) {
            return TV_ROUTE_ERR_NO_SPACE;
        }
        return TV_ROUTE_ERR_IO;
    }
    return TV_ROUTE_OK;
}

tv_route_status_t fsync_dir_path(const std::string& dir_path) noexcept {
    UniqueFd dir_fd(::open(dir_path.c_str(), O_RDONLY));
    if (!dir_fd.valid()) {
        return TV_ROUTE_ERR_IO;
    }
    return fsync_fd(dir_fd.get());
}

bool query_free_space_bytes(const std::string& dir_path, uint64_t& out_free) noexcept {
    struct statvfs stv{};
    if (::statvfs(dir_path.c_str(), &stv) != 0) {
        return false;
    }
    const uint64_t avail = static_cast<uint64_t>(stv.f_bavail);
    const uint64_t unit = static_cast<uint64_t>(stv.f_frsize != 0u ? stv.f_frsize : stv.f_bsize);
    if (unit > 0u && avail > std::numeric_limits<uint64_t>::max() / unit) {
        out_free = std::numeric_limits<uint64_t>::max();
    } else {
        out_free = avail * unit;
    }
    return true;
}

bool is_index_bin_member(std::string_view name) noexcept {
    while (!name.empty() && (name.front() == '/' || name.front() == '\\')) {
        name.remove_prefix(1);
    }
    while (name.size() >= 2u && name[0] == '.' && (name[1] == '/' || name[1] == '\\')) {
        name.remove_prefix(2);
    }
    return name == kIndexFileName ||
           (name.size() > kIndexFileName.size() &&
            name.substr(name.size() - kIndexFileName.size()) == kIndexFileName &&
            (name[name.size() - kIndexFileName.size() - 1u] == '/' ||
             name[name.size() - kIndexFileName.size() - 1u] == '\\'));
}

struct CatalogTileRecord {
    CanonicalTileKey key{};
    std::string canonical_rel_path;
    size_t pack_idx = 0;
    uint64_t data_offset = 0;
    uint32_t size = 0;
    std::array<uint8_t, 32> sha256{};
    std::string sha256_hex;
};

tv_route_status_t hash_tile_region(
    int fd,
    uint64_t data_offset,
    uint64_t size,
    std::array<uint8_t, 32>& out_digest
) {
    Sha256 hasher;
    std::array<uint8_t, static_cast<size_t>(64u) * 1024u> chunk{};
    uint64_t remaining = size;
    uint64_t cursor = data_offset;
    while (remaining > 0u) {
        const size_t to_read = static_cast<size_t>(std::min<uint64_t>(remaining, chunk.size()));
        if (!pread_exact(fd, chunk.data(), to_read, cursor)) {
            return TV_ROUTE_ERR_IO;
        }
        hasher.update(chunk.data(), to_read);
        cursor += to_read;
        remaining -= to_read;
    }
    out_digest = hasher.finalize();
    return TV_ROUTE_OK;
}

std::string unique_tmp_suffix() {
    static std::atomic<uint64_t> seq{0u};
    return ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
           std::to_string(seq.fetch_add(1u, std::memory_order_relaxed));
}

tv_route_status_t atomic_write_active_version(
    const std::string& output_dir,
    const std::string& active_filename
) {
    const std::string final_ptr = output_dir + "/" + std::string(kActiveVersionFile);
    const std::string tmp_ptr = final_ptr + unique_tmp_suffix();
    ScopedTempFile guard(tmp_ptr);

    UniqueFd fd(::open(tmp_ptr.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
    if (!fd.valid()) {
        return (errno == ENOSPC || errno == EDQUOT) ? TV_ROUTE_ERR_NO_SPACE : TV_ROUTE_ERR_IO;
    }

    const std::string payload = active_filename + "\n";
    tv_route_status_t st =
        write_all(fd.get(), reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (st != TV_ROUTE_OK) {
        return st;
    }
    st = fsync_fd(fd.get());
    if (st != TV_ROUTE_OK) {
        return st;
    }
    fd.reset();

    if (::rename(tmp_ptr.c_str(), final_ptr.c_str()) != 0) {
        return (errno == ENOSPC || errno == EDQUOT) ? TV_ROUTE_ERR_NO_SPACE : TV_ROUTE_ERR_IO;
    }
    guard.disarm();
    return fsync_dir_path(output_dir);
}

tv_route_status_t assemble_packs_impl(
    const tv_route_pack_input_t* packs,
    size_t pack_count,
    const char* output_dir_cstr,
    uint64_t wal_reserve_bytes,
    uint64_t override_free_bytes,
    tv_route_assembly_result_t* out_result
) {
    if (packs == nullptr || pack_count == 0u || output_dir_cstr == nullptr ||
        output_dir_cstr[0] == '\0' || out_result == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    std::memset(out_result, 0, sizeof(*out_result));

    // 1. Validate uniform graph_epoch_id across all packs before touching filesystem.
    if (packs[0].tar_path == nullptr || packs[0].tar_path[0] == '\0' ||
        packs[0].graph_epoch_id == nullptr || packs[0].graph_epoch_id[0] == '\0') {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    const std::string_view expected_epoch(packs[0].graph_epoch_id);
    for (size_t i = 0; i < pack_count; ++i) {
        if (packs[i].tar_path == nullptr || packs[i].tar_path[0] == '\0' ||
            packs[i].graph_epoch_id == nullptr || packs[i].graph_epoch_id[0] == '\0') {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        if (std::string_view(packs[i].graph_epoch_id) != expected_epoch) {
            return TV_ROUTE_ERR_EPOCH_MISMATCH;
        }
    }

    // 2. Open and scan every input POSIX ustar pack, validating checksums and 512 B alignment,
    //    stripping any embedded index.bin, and deduplicating tiles with SHA-256 byte-equality checks.
    std::vector<UniqueFd> pack_fds;
    pack_fds.reserve(pack_count);
    std::map<CanonicalTileKey, CatalogTileRecord> catalog;
    uint32_t dedup_count = 0u;

    for (size_t i = 0; i < pack_count; ++i) {
        UniqueFd fd(::open(packs[i].tar_path, O_RDONLY));
        if (!fd.valid()) {
            return (errno == ENOENT) ? TV_ROUTE_ERR_NOT_FOUND : TV_ROUTE_ERR_IO;
        }

        struct stat st{};
        if (::fstat(fd.get(), &st) != 0) {
            return TV_ROUTE_ERR_IO;
        }
        if (!S_ISREG(st.st_mode)) {
            return TV_ROUTE_ERR_INVALID_ARG;
        }
        if (st.st_size < static_cast<off_t>(2) * static_cast<off_t>(kTarBlockSize) ||
            (static_cast<uint64_t>(st.st_size) % kTarBlockSize) != 0u) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        const uint64_t file_size = static_cast<uint64_t>(st.st_size);

        uint64_t offset = 0u;
        uint8_t hdr_block[kTarBlockSize]{};
        while (offset < file_size) {
            if (file_size - offset < kTarBlockSize) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }
            if (!pread_exact(fd.get(), hdr_block, kTarBlockSize, offset)) {
                return TV_ROUTE_ERR_IO;
            }
            const ParsedTarHeader hdr = parse_ustar_header(hdr_block);
            if (!hdr.valid) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }
            if (hdr.is_zero_block) {
                // Verify remaining trailer blocks up to EOF are clean zero blocks
                uint64_t scan = offset + kTarBlockSize;
                while (scan < file_size) {
                    if (!pread_exact(fd.get(), hdr_block, kTarBlockSize, scan)) {
                        return TV_ROUTE_ERR_IO;
                    }
                    if (!is_all_zero_block(hdr_block)) {
                        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
                    }
                    scan += kTarBlockSize;
                }
                break;
            }

            const uint64_t data_offset = offset + kTarBlockSize;
            const uint64_t padded_size = hdr.size + pad_to_512(hdr.size);
            if (padded_size < hdr.size || data_offset > file_size || padded_size > (file_size - data_offset)) {
                return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
            }

            const bool is_regular = (hdr.typeflag == '0' || hdr.typeflag == '\0');
            if (is_regular && !is_index_bin_member(hdr.name)) {
                CanonicalTileKey key{};
                if (parse_tile_rel_path(hdr.name, key)) {
                    if (hdr.size == 0u || hdr.size > std::numeric_limits<uint32_t>::max()) {
                        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
                    }
                    std::array<uint8_t, 32> digest{};
                    const tv_route_status_t hash_st = hash_tile_region(fd.get(), data_offset, hdr.size, digest);
                    if (hash_st != TV_ROUTE_OK) {
                        return hash_st;
                    }

                    auto it = catalog.find(key);
                    if (it != catalog.end()) {
                        if (it->second.size != static_cast<uint32_t>(hdr.size) ||
                            it->second.sha256 != digest) {
                            return TV_ROUTE_ERR_EPOCH_MISMATCH;
                        }
                        ++dedup_count;
                    } else {
                        CatalogTileRecord rec{};
                        rec.key = key;
                        rec.canonical_rel_path = format_tile_rel_path(key);
                        rec.pack_idx = i;
                        rec.data_offset = data_offset;
                        rec.size = static_cast<uint32_t>(hdr.size);
                        rec.sha256 = digest;
                        rec.sha256_hex = Sha256::to_hex(digest);
                        catalog.emplace(key, std::move(rec));
                    }
                }
            }

            offset = data_offset + padded_size;
        }

        pack_fds.push_back(std::move(fd));
    }

    if (catalog.empty()) {
        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
    }

    // 3. Compute deterministic version_tag (sha256[:12]) and exact combined tar byte size.
    Sha256 version_hasher;
    uint32_t l0_count = 0u;
    uint32_t l1_count = 0u;
    uint32_t l2_count = 0u;

    const uint64_t index_size = static_cast<uint64_t>(catalog.size()) * kIndexEntrySize;
    uint64_t cur_offset = kTarBlockSize + index_size + pad_to_512(index_size);
    std::vector<uint8_t> index_bytes;
    index_bytes.resize(static_cast<size_t>(index_size));

    size_t entry_idx = 0u;
    for (const auto& [key, rec] : catalog) {
        const std::string line =
            std::to_string(key.packed_graph_id()) + ":" + std::to_string(rec.size) + ":" + rec.sha256_hex + "\n";
        version_hasher.update(line);

        if (key.level == 0u) {
            ++l0_count;
        } else if (key.level == 1u) {
            ++l1_count;
        } else if (key.level == 2u) {
            ++l2_count;
        }

        const uint64_t tile_data_offset = cur_offset + kTarBlockSize;
        uint8_t* slot = index_bytes.data() + entry_idx * kIndexEntrySize;
        encode_le_u64(tile_data_offset, slot);
        encode_le_u32(key.packed_graph_id(), slot + 8u);
        encode_le_u32(rec.size, slot + 12u);

        const uint64_t tile_padded = static_cast<uint64_t>(rec.size) + pad_to_512(rec.size);
        if (std::numeric_limits<uint64_t>::max() - tile_padded < tile_data_offset) {
            return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
        }
        cur_offset = tile_data_offset + tile_padded;
        ++entry_idx;
    }

    const uint64_t eof_bytes = 2u * kTarBlockSize;
    if (std::numeric_limits<uint64_t>::max() - eof_bytes < cur_offset) {
        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
    }
    const uint64_t estimated_tar_bytes = cur_offset + eof_bytes;

    const std::string full_ver_hex = Sha256::to_hex(version_hasher.finalize());
    const std::string version_tag = full_ver_hex.substr(0u, 12u);
    const std::string active_filename = "active_tiles_" + version_tag + ".tar";

    // 4. Ensure output_dir exists and enforce preflight ENOSPC + 150 MiB WAL safety reserve.
    std::string output_dir(output_dir_cstr);
    while (output_dir.size() > 1u && output_dir.back() == '/') {
        output_dir.pop_back();
    }
    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);
    if (ec) {
        return TV_ROUTE_ERR_IO;
    }

    const uint64_t reserve =
        (wal_reserve_bytes > 0u) ? wal_reserve_bytes : TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES;
    if (std::numeric_limits<uint64_t>::max() - reserve < estimated_tar_bytes) {
        return TV_ROUTE_ERR_NO_SPACE;
    }
    const uint64_t required_bytes = estimated_tar_bytes + reserve;

    uint64_t free_bytes = 0u;
    if (override_free_bytes > 0u) {
        free_bytes = override_free_bytes;
    } else if (!query_free_space_bytes(output_dir, free_bytes)) {
        return TV_ROUTE_ERR_IO;
    }
    if (free_bytes < required_bytes) {
        return TV_ROUTE_ERR_NO_SPACE;
    }

    const std::string final_tar_path = output_dir + "/" + active_filename;
    const std::string tmp_tar_path = final_tar_path + unique_tmp_suffix();
    if (final_tar_path.size() >= sizeof(out_result->combined_tar_path) ||
        active_filename.size() >= sizeof(out_result->active_filename)) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }

    // 5. Write member #0 index.bin + sorted deduplicated .gph tiles + 1024-byte EOF to unique .tmp.
    ScopedTempFile tmp_guard(tmp_tar_path);
    UniqueFd out_fd(::open(tmp_tar_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
    if (!out_fd.valid()) {
        return (errno == ENOSPC || errno == EDQUOT) ? TV_ROUTE_ERR_NO_SPACE : TV_ROUTE_ERR_IO;
    }

    uint8_t hdr_buf[kTarBlockSize]{};
    if (!build_ustar_header(kIndexFileName, index_bytes.size(), hdr_buf)) {
        return TV_ROUTE_ERR_INTERNAL;
    }
    tv_route_status_t st = write_all(out_fd.get(), hdr_buf, kTarBlockSize);
    if (st != TV_ROUTE_OK) {
        return st;
    }
    st = write_all(out_fd.get(), index_bytes.data(), index_bytes.size());
    if (st != TV_ROUTE_OK) {
        return st;
    }
    const uint64_t idx_pad = pad_to_512(index_bytes.size());
    if (idx_pad > 0u) {
        st = write_zeros(out_fd.get(), static_cast<size_t>(idx_pad));
        if (st != TV_ROUTE_OK) {
            return st;
        }
    }

    std::array<uint8_t, static_cast<size_t>(64u) * 1024u> copy_buf{};
    for (const auto& [key, rec] : catalog) {
        (void)key;
        if (!build_ustar_header(rec.canonical_rel_path, rec.size, hdr_buf)) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        st = write_all(out_fd.get(), hdr_buf, kTarBlockSize);
        if (st != TV_ROUTE_OK) {
            return st;
        }

        const int src_fd = pack_fds[rec.pack_idx].get();
        uint64_t remaining = rec.size;
        uint64_t cursor = rec.data_offset;
        while (remaining > 0u) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, copy_buf.size()));
            if (!pread_exact(src_fd, copy_buf.data(), chunk, cursor)) {
                return TV_ROUTE_ERR_IO;
            }
            st = write_all(out_fd.get(), copy_buf.data(), chunk);
            if (st != TV_ROUTE_OK) {
                return st;
            }
            cursor += chunk;
            remaining -= chunk;
        }

        const uint64_t tile_pad = pad_to_512(rec.size);
        if (tile_pad > 0u) {
            st = write_zeros(out_fd.get(), static_cast<size_t>(tile_pad));
            if (st != TV_ROUTE_OK) {
                return st;
            }
        }
    }

    // Standard 1024-byte zero EOF trailer
    st = write_zeros(out_fd.get(), static_cast<size_t>(eof_bytes));
    if (st != TV_ROUTE_OK) {
        return st;
    }
    st = fsync_fd(out_fd.get());
    if (st != TV_ROUTE_OK) {
        return st;
    }
    out_fd.reset();

    // 6. Atomic swap: rename(.tmp -> active_tiles_<hash>.tar) -> atomic active_version -> fsync(dir).
    if (::rename(tmp_tar_path.c_str(), final_tar_path.c_str()) != 0) {
        return (errno == ENOSPC || errno == EDQUOT) ? TV_ROUTE_ERR_NO_SPACE : TV_ROUTE_ERR_IO;
    }
    tmp_guard.disarm();

    st = fsync_dir_path(output_dir);
    if (st != TV_ROUTE_OK) {
        return st;
    }
    st = atomic_write_active_version(output_dir, active_filename);
    if (st != TV_ROUTE_OK) {
        return st;
    }

    std::memcpy(out_result->combined_tar_path, final_tar_path.c_str(), final_tar_path.size() + 1u);
    std::memcpy(out_result->active_filename, active_filename.c_str(), active_filename.size() + 1u);
    std::memcpy(out_result->version_tag, version_tag.c_str(), version_tag.size() + 1u);
    out_result->tile_count = static_cast<uint32_t>(catalog.size());
    out_result->dedup_shared_tiles = dedup_count;
    out_result->l0_tile_count = l0_count;
    out_result->l1_tile_count = l1_count;
    out_result->l2_tile_count = l2_count;
    out_result->tar_bytes = estimated_tar_bytes;
    return TV_ROUTE_OK;
}

tv_route_status_t read_active_version_impl(
    const char* output_dir_cstr,
    char* out_filename,
    size_t out_filename_cap,
    size_t* out_len
) {
    if (output_dir_cstr == nullptr || output_dir_cstr[0] == '\0' ||
        out_filename == nullptr || out_filename_cap == 0u) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    out_filename[0] = '\0';
    if (out_len != nullptr) {
        *out_len = 0u;
    }

    std::string dir(output_dir_cstr);
    while (dir.size() > 1u && dir.back() == '/') {
        dir.pop_back();
    }
    const std::string ptr_path = dir + "/" + std::string(kActiveVersionFile);
    UniqueFd fd(::open(ptr_path.c_str(), O_RDONLY));
    if (!fd.valid()) {
        return (errno == ENOENT) ? TV_ROUTE_ERR_NOT_FOUND : TV_ROUTE_ERR_IO;
    }

    char raw[256]{};
    ssize_t n = 0;
    do {
        n = ::read(fd.get(), raw, sizeof(raw) - 1u);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return TV_ROUTE_ERR_IO;
    }
    size_t len = static_cast<size_t>(n);
    while (len > 0u && (raw[len - 1u] == '\n' || raw[len - 1u] == '\r' || raw[len - 1u] == ' ')) {
        --len;
    }
    if (len == 0u) {
        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
    }

    std::string_view name(raw, len);
    if (name.find('/') != std::string_view::npos || name.find('\\') != std::string_view::npos ||
        name.find("..") != std::string_view::npos) {
        return TV_ROUTE_ERR_CORRUPT_ARCHIVE;
    }
    if (len + 1u > out_filename_cap) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }

    std::memcpy(out_filename, name.data(), len);
    out_filename[len] = '\0';
    if (out_len != nullptr) {
        *out_len = len;
    }
    return TV_ROUTE_OK;
}

} // namespace

} // namespace traverse::route::detail

extern "C" {

TV_ROUTE_API tv_route_status_t tv_route_assemble_packs(
    const tv_route_pack_input_t* packs,
    size_t pack_count,
    const char* output_dir,
    uint64_t wal_reserve_bytes,
    uint64_t override_free_bytes,
    tv_route_assembly_result_t* out_result
) {
    try {
        const tv_route_status_t st = traverse::route::detail::assemble_packs_impl(
            packs, pack_count, output_dir, wal_reserve_bytes, override_free_bytes, out_result);
        if (st == TV_ROUTE_OK && out_result != nullptr) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_MULTIPACK,
                TV_ROUTE_LOG_INFO,
                TV_ROUTE_EV_MULTIPACK_OK,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_PACK_COUNT, pack_count),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILE_COUNT, out_result->tile_count),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_DEDUP_TILES, out_result->dedup_shared_tiles),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_TAR_BYTES, out_result->tar_bytes));
        } else if (st == TV_ROUTE_ERR_NO_SPACE) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_MULTIPACK,
                TV_ROUTE_LOG_WARN,
                TV_ROUTE_EV_MULTIPACK_ENOSPC,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_PACK_COUNT, pack_count),
                traverse::route::detail::kv_u64(
                    TV_ROUTE_KEY_RESERVE_BYTES,
                    wal_reserve_bytes == 0ull ? TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES : wal_reserve_bytes));
        } else if (st == TV_ROUTE_ERR_EPOCH_MISMATCH) {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_MULTIPACK,
                TV_ROUTE_LOG_ERROR,
                TV_ROUTE_EV_MULTIPACK_EPOCH_ERR,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_PACK_COUNT, pack_count));
        } else {
            TV_ROUTE_LOG_EMIT(
                TV_ROUTE_LOG_CH_MULTIPACK,
                TV_ROUTE_LOG_ERROR,
                TV_ROUTE_EV_MULTIPACK_ERR,
                static_cast<int32_t>(st),
                traverse::route::detail::kv_u64(TV_ROUTE_KEY_PACK_COUNT, pack_count));
        }
        return st;
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

TV_ROUTE_API tv_route_status_t tv_route_read_active_version(
    const char* output_dir,
    char* out_filename,
    size_t out_filename_cap,
    size_t* out_len
) {
    try {
        return traverse::route::detail::read_active_version_impl(
            output_dir, out_filename, out_filename_cap, out_len);
    } catch (const std::bad_alloc&) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_ROUTE_ERR_INTERNAL;
    }
}

} // extern "C"
