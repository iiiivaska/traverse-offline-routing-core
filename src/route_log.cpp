#include "route_internal.hpp"
#include "tv_route_core.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <type_traits>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#else
#include <chrono>
#endif

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
#include <valhalla/midgard/logging.h>
#endif

static_assert(sizeof(tv_route_log_kv_t) == 16u, "tv_route_log_kv_t must be 16 bytes");
static_assert(sizeof(tv_route_log_record_t) == 128u, "tv_route_log_record_t must be 128 bytes");
static_assert(std::is_standard_layout_v<tv_route_log_record_t>, "tv_route_log_record_t must be standard layout");
static_assert(std::is_trivially_copyable_v<tv_route_log_record_t>, "tv_route_log_record_t must be trivially copyable");

namespace traverse::route::detail {

namespace {

#if defined(NDEBUG)
constexpr uint8_t kDefaultRouteLogLevel = static_cast<uint8_t>(TV_ROUTE_LOG_WARN);
constexpr uint8_t kDefaultMidgardLogLevel = static_cast<uint8_t>(TV_ROUTE_LOG_ERROR);
constexpr uint8_t kDefaultProfile = static_cast<uint8_t>(TV_ROUTE_PROFILE_RELEASE);
#else
constexpr uint8_t kDefaultRouteLogLevel = static_cast<uint8_t>(TV_ROUTE_LOG_INFO);
constexpr uint8_t kDefaultMidgardLogLevel = static_cast<uint8_t>(TV_ROUTE_LOG_INFO);
constexpr uint8_t kDefaultProfile = static_cast<uint8_t>(TV_ROUTE_PROFILE_DEBUG);
#endif

std::atomic<bool> g_handle_created{false};
std::atomic<uint8_t> g_runtime_profile{kDefaultProfile};
tv_route_log_sink_fn g_sink_fn = nullptr;
void* g_sink_ctx = nullptr;

uint8_t midgard_min_floor_for_profile(uint8_t profile) noexcept {
    switch (profile) {
        case static_cast<uint8_t>(TV_ROUTE_PROFILE_RELEASE):
            return static_cast<uint8_t>(TV_ROUTE_LOG_ERROR);
        case static_cast<uint8_t>(TV_ROUTE_PROFILE_BETA_DIAGNOSTIC):
            return static_cast<uint8_t>(TV_ROUTE_LOG_WARN);
        default:
            return static_cast<uint8_t>(TV_ROUTE_LOG_DEBUG);
    }
}

uint32_t current_tid_hash() noexcept {
    uint64_t raw_tid = 0u;
#if defined(__APPLE__)
    (void)::pthread_threadid_np(nullptr, &raw_tid);
#elif defined(__linux__)
    raw_tid = static_cast<uint64_t>(::syscall(SYS_gettid));
#else
    raw_tid = reinterpret_cast<uintptr_t>(::pthread_self());
#endif
    uint64_t x = raw_tid ^ 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
    return static_cast<uint32_t>(x ^ (x >> 31u));
}

bool contains_icase(const char* haystack, const char* needle) noexcept {
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0') {
        return false;
    }
    for (const char* h = haystack; *h != '\0'; ++h) {
        const char* p = h;
        const char* q = needle;
        while (*p != '\0' && *q != '\0' &&
               std::tolower(static_cast<unsigned char>(*p)) ==
                   std::tolower(static_cast<unsigned char>(*q))) {
            ++p;
            ++q;
        }
        if (*q == '\0') {
            return true;
        }
    }
    return false;
}

uint16_t classify_midgard_event(const char* raw_message, int32_t code, int32_t& out_status) noexcept {
    if (code == 171 || contains_icase(raw_message, "171") ||
        contains_icase(raw_message, "no suitable edges")) {
        out_status = static_cast<int32_t>(TV_ROUTE_ERR_NO_SUITABLE_EDGES);
        return static_cast<uint16_t>(TV_ROUTE_EV_MIDGARD_ERR_171);
    }
    if (contains_icase(raw_message, "tile") || contains_icase(raw_message, "mmap") ||
        contains_icase(raw_message, "tar") || contains_icase(raw_message, "index.bin")) {
        out_status = (code != 0) ? code : static_cast<int32_t>(TV_ROUTE_ERR_IO);
        return static_cast<uint16_t>(TV_ROUTE_EV_MIDGARD_TILE_IO);
    }
    if (contains_icase(raw_message, "memory") || contains_icase(raw_message, "alloc") ||
        contains_icase(raw_message, "oom")) {
        out_status = (code != 0) ? code : static_cast<int32_t>(TV_ROUTE_ERR_OUT_OF_MEMORY);
        return static_cast<uint16_t>(TV_ROUTE_EV_MIDGARD_MEM_WARN);
    }
    out_status = code;
    return static_cast<uint16_t>(TV_ROUTE_EV_MIDGARD_LOG);
}

#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
class TraVerseMidgardLogger final : public valhalla::midgard::logging::Logger {
public:
    explicit TraVerseMidgardLogger(const valhalla::midgard::logging::LoggingConfig& config)
        : valhalla::midgard::logging::Logger(config) {}

    void Log(const std::string& message, const valhalla::midgard::logging::LogLevel level) override {
        tv_route_log_level_t mapped = TV_ROUTE_LOG_INFO;
        switch (level) {
            case valhalla::midgard::logging::LogLevel::LogError: mapped = TV_ROUTE_LOG_ERROR; break;
            case valhalla::midgard::logging::LogLevel::LogWarn: mapped = TV_ROUTE_LOG_WARN; break;
            case valhalla::midgard::logging::LogLevel::LogInfo: mapped = TV_ROUTE_LOG_INFO; break;
            case valhalla::midgard::logging::LogLevel::LogDebug: mapped = TV_ROUTE_LOG_DEBUG; break;
            case valhalla::midgard::logging::LogLevel::LogTrace: mapped = TV_ROUTE_LOG_TRACE; break;
        }
        tv_route_midgard_ingest_message(mapped, message.c_str(), 0);
    }

    void Log(const std::string& message, const std::string& /*custom_directive*/) override {
        tv_route_midgard_ingest_message(TV_ROUTE_LOG_INFO, message.c_str(), 0);
    }
};
#endif

} // namespace

std::atomic<uint8_t> g_channel_levels[TV_ROUTE_LOG_CH_COUNT] = {
    {kDefaultRouteLogLevel},
    {kDefaultRouteLogLevel},
    {kDefaultMidgardLogLevel},
};

std::atomic<uint8_t> g_sink_state{0u};

void log_mark_handle_created() noexcept {
    g_handle_created.store(true, std::memory_order_release);
}

void install_midgard_logger_once() noexcept {
#if defined(TV_ROUTE_WITH_VALHALLA) && TV_ROUTE_WITH_VALHALLA
    static std::once_flag once;
    std::call_once(once, []() {
        valhalla::midgard::logging::RegisterLogger(
            "traverse_midgard",
            [](const valhalla::midgard::logging::LoggingConfig& cfg)
                -> valhalla::midgard::logging::Logger* {
                return new TraVerseMidgardLogger(cfg);
            });
        valhalla::midgard::logging::Configure({{"type", "traverse_midgard"}, {"color", "false"}});
    });
#endif
}

uint64_t log_monotonic_boot_ns() noexcept {
#if defined(__APPLE__)
    static mach_timebase_info_data_t tb = []() noexcept {
        mach_timebase_info_data_t info{1u, 1u};
        (void)::mach_timebase_info(&info);
        if (info.denom == 0u) {
            info.numer = 1u;
            info.denom = 1u;
        }
        return info;
    }();
    const uint64_t ticks = ::mach_continuous_time();
    return static_cast<uint64_t>((static_cast<unsigned __int128>(ticks) * tb.numer) / tb.denom);
#elif defined(__linux__)
    struct timespec ts{};
    if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        (void)::clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
#endif
}

uint64_t log_hash_path(const char* path) noexcept {
    if (path == nullptr) {
        return 0ull;
    }
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(path); *p != 0u; ++p) {
        h ^= static_cast<uint64_t>(*p);
        h *= 1099511628211ull;
    }
    return h;
}

void log_emit_impl(
    uint16_t channel_id,
    tv_route_log_level_t level,
    uint16_t event_id,
    int32_t status_code,
    std::initializer_list<tv_route_log_kv_t> kvs
) noexcept {
    if (g_sink_state.load(std::memory_order_acquire) != 2u) {
        return;
    }
    const tv_route_log_sink_fn sink = g_sink_fn;
    void* const ctx = g_sink_ctx;
    if (sink == nullptr) {
        return;
    }

    tv_route_log_record_t rec{};
    rec.struct_size = static_cast<uint32_t>(sizeof(tv_route_log_record_t));
    rec.abi_version = static_cast<uint16_t>(TV_ROUTE_LOG_ABI_VERSION);
    rec.dict_version = static_cast<uint16_t>(TV_ROUTE_LOG_DICT_VERSION);
    rec.channel_id = channel_id;
    rec.event_id = event_id;
    rec.level = static_cast<uint8_t>(level);
    rec.status_code = status_code;
    rec.tid_hash = current_tid_hash();
    rec.mono_ns = log_monotonic_boot_ns();

    uint8_t n = 0u;
    for (const tv_route_log_kv_t& kv : kvs) {
        if (n >= TV_ROUTE_LOG_MAX_KV) {
            break;
        }
        if (kv.type == static_cast<uint8_t>(TV_ROUTE_KV_NONE)) {
            continue;
        }
        rec.kvs[n] = kv;
        rec.kvs[n].reserved = 0u;
        ++n;
    }
    rec.kv_count = n;
    sink(&rec, ctx);
}

} // namespace traverse::route::detail

extern "C" {

TV_ROUTE_API tv_route_status_t tv_route_log_register_sink(tv_route_log_sink_fn fn, void* ctx) {
    if (fn == nullptr || traverse::route::detail::g_handle_created.load(std::memory_order_acquire)) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    uint8_t expected = 0u;
    if (!traverse::route::detail::g_sink_state.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    traverse::route::detail::g_sink_fn = fn;
    traverse::route::detail::g_sink_ctx = ctx;
    traverse::route::detail::g_sink_state.store(2u, std::memory_order_release);
    return TV_ROUTE_OK;
}

TV_ROUTE_API void tv_route_log_set_channel_level(uint16_t channel_id, tv_route_log_level_t min_level) {
    if (channel_id >= static_cast<uint16_t>(TV_ROUTE_LOG_CH_COUNT)) {
        return;
    }
    uint8_t clamped =
        (static_cast<uint8_t>(min_level) > static_cast<uint8_t>(TV_ROUTE_LOG_OFF))
            ? static_cast<uint8_t>(TV_ROUTE_LOG_OFF)
            : static_cast<uint8_t>(min_level);
    if (channel_id == static_cast<uint16_t>(TV_ROUTE_LOG_CH_MIDGARD)) {
        const uint8_t floor_lvl = traverse::route::detail::midgard_min_floor_for_profile(
            traverse::route::detail::g_runtime_profile.load(std::memory_order_relaxed));
        if (clamped < floor_lvl) {
            clamped = floor_lvl;
        }
    }
    traverse::route::detail::g_channel_levels[channel_id].store(clamped, std::memory_order_relaxed);
}

TV_ROUTE_API tv_route_log_level_t tv_route_log_get_channel_level(uint16_t channel_id) {
    if (channel_id >= static_cast<uint16_t>(TV_ROUTE_LOG_CH_COUNT)) {
        return TV_ROUTE_LOG_OFF;
    }
    return static_cast<tv_route_log_level_t>(
        traverse::route::detail::g_channel_levels[channel_id].load(std::memory_order_relaxed));
}

TV_ROUTE_API void tv_route_log_set_runtime_profile(tv_route_log_profile_t profile) {
    const uint8_t p = (profile == TV_ROUTE_PROFILE_DEBUG || profile == TV_ROUTE_PROFILE_BETA_DIAGNOSTIC)
        ? static_cast<uint8_t>(profile)
        : static_cast<uint8_t>(TV_ROUTE_PROFILE_RELEASE);
    traverse::route::detail::g_runtime_profile.store(p, std::memory_order_relaxed);
    const uint8_t floor_lvl = traverse::route::detail::midgard_min_floor_for_profile(p);
    auto& midgard_lvl = traverse::route::detail::g_channel_levels[TV_ROUTE_LOG_CH_MIDGARD];
    uint8_t cur = midgard_lvl.load(std::memory_order_relaxed);
    if (cur < floor_lvl) {
        midgard_lvl.store(floor_lvl, std::memory_order_relaxed);
    }
}

TV_ROUTE_API void tv_route_midgard_ingest_message(
    tv_route_log_level_t severity,
    const char* raw_message,
    int32_t code
) {
    const uint8_t floor_lvl = traverse::route::detail::midgard_min_floor_for_profile(
        traverse::route::detail::g_runtime_profile.load(std::memory_order_relaxed));
    if (static_cast<uint8_t>(severity) < floor_lvl) {
        return;
    }
    if (!traverse::route::detail::log_level_enabled(TV_ROUTE_LOG_CH_MIDGARD, severity)) {
        return;
    }
    // INVARIANT (ADR-006 §3.3): discard raw_message free text; emit strictly numeric event_id & status_code.
    int32_t status = code;
    const uint16_t ev = traverse::route::detail::classify_midgard_event(raw_message, code, status);
    traverse::route::detail::log_emit_impl(
        TV_ROUTE_LOG_CH_MIDGARD,
        severity,
        ev,
        status,
        {
            traverse::route::detail::kv_i64(TV_ROUTE_KEY_MIDGARD_CODE, static_cast<int64_t>(code)),
            traverse::route::detail::kv_enum(TV_ROUTE_KEY_MIDGARD_SEVERITY, static_cast<uint32_t>(severity)),
        });
}

TV_ROUTE_API const char* tv_route_log_event_name(uint16_t event_id) {
    switch (event_id) {
        case TV_ROUTE_EV_ACTOR_OPEN: return "ACTOR_OPEN";
        case TV_ROUTE_EV_ACTOR_CLOSE: return "ACTOR_CLOSE";
        case TV_ROUTE_EV_ACTOR_OPEN_ERR: return "ACTOR_OPEN_ERR";
        case TV_ROUTE_EV_ROUTE_OK: return "ROUTE_OK";
        case TV_ROUTE_EV_ROUTE_ERR: return "ROUTE_ERR";
        case TV_ROUTE_EV_LOCATE_ERR: return "LOCATE_ERR";
        case TV_ROUTE_EV_TRACE_OK: return "TRACE_OK";
        case TV_ROUTE_EV_MULTIPACK_OK: return "MULTIPACK_OK";
        case TV_ROUTE_EV_MULTIPACK_ERR: return "MULTIPACK_ERR";
        case TV_ROUTE_EV_MULTIPACK_ENOSPC: return "MULTIPACK_ENOSPC";
        case TV_ROUTE_EV_MULTIPACK_EPOCH_ERR: return "MULTIPACK_EPOCH_ERR";
        case TV_ROUTE_EV_MIDGARD_LOG: return "MIDGARD_LOG";
        case TV_ROUTE_EV_MIDGARD_ERR_171: return "MIDGARD_ERR_171";
        case TV_ROUTE_EV_MIDGARD_TILE_IO: return "MIDGARD_TILE_IO";
        case TV_ROUTE_EV_MIDGARD_MEM_WARN: return "MIDGARD_MEM_WARN";
        default: return "UNKNOWN_EVENT";
    }
}

TV_ROUTE_API const char* tv_route_log_channel_name(uint16_t channel_id) {
    switch (channel_id) {
        case TV_ROUTE_LOG_CH_ACTOR: return "sdk.route.actor";
        case TV_ROUTE_LOG_CH_MULTIPACK: return "sdk.route.multipack";
        case TV_ROUTE_LOG_CH_MIDGARD: return "sdk.route.midgard";
        default: return "sdk.route.unknown";
    }
}

TV_ROUTE_API const char* tv_route_log_key_name(uint16_t key_id) {
    switch (key_id) {
        case TV_ROUTE_KEY_NONE: return "none";
        case TV_ROUTE_KEY_TILE_COUNT: return "tile_count";
        case TV_ROUTE_KEY_STACK_BYTES: return "stack_bytes";
        case TV_ROUTE_KEY_PACK_COUNT: return "pack_count";
        case TV_ROUTE_KEY_TAR_BYTES: return "tar_bytes";
        case TV_ROUTE_KEY_DEDUP_TILES: return "dedup_tiles";
        case TV_ROUTE_KEY_ELAPSED_US: return "elapsed_us";
        case TV_ROUTE_KEY_TILES_TRAVERSED: return "tiles_traversed";
        case TV_ROUTE_KEY_DISTANCE_M: return "distance_m";
        case TV_ROUTE_KEY_SNAP_M: return "snap_m";
        case TV_ROUTE_KEY_WAYPOINT_CNT: return "waypoint_cnt";
        case TV_ROUTE_KEY_FREE_BYTES: return "free_bytes";
        case TV_ROUTE_KEY_RESERVE_BYTES: return "reserve_bytes";
        case TV_ROUTE_KEY_MIDGARD_CODE: return "midgard_code";
        case TV_ROUTE_KEY_MIDGARD_SEVERITY: return "midgard_severity";
        case TV_ROUTE_KEY_PATH_HASH: return "path_hash";
        default: return "unknown_key";
    }
}

TV_ROUTE_API uint16_t tv_route_log_dict_version(void) {
    return static_cast<uint16_t>(TV_ROUTE_LOG_DICT_VERSION);
}

} // extern "C"
