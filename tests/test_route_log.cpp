#include "tv_route_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

static_assert(sizeof(tv_route_log_kv_t) == 16u, "tv_route_log_kv_t must be 16 B");
static_assert(sizeof(tv_route_log_record_t) == 128u, "tv_route_log_record_t must be 128 B");
static_assert(TV_ROUTE_LOG_MAX_KV == 6u, "TV_ROUTE_LOG_MAX_KV must be 6");

namespace {

struct Capture {
    std::mutex mu;
    std::vector<tv_route_log_record_t> records;
};

void capture_sink(const tv_route_log_record_t* record, void* ctx) {
    if (record == nullptr || ctx == nullptr) {
        return;
    }
    auto* cap = static_cast<Capture*>(ctx);
    std::lock_guard<std::mutex> lock(cap->mu);
    cap->records.push_back(*record);
}

void dummy_sink(const tv_route_log_record_t*, void*) {}

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));          \
            return EXIT_FAILURE;                                                            \
        }                                                                                   \
    } while (0)

} // namespace

int main() {
    REQUIRE(tv_route_log_dict_version() == TV_ROUTE_LOG_DICT_VERSION, "dict version");
    REQUIRE(tv_route_log_register_sink(nullptr, nullptr) == TV_ROUTE_ERR_INVALID_ARG,
            "null sink must fail");

    Capture cap;
    REQUIRE(tv_route_log_register_sink(&capture_sink, &cap) == TV_ROUTE_OK,
            "first registration must succeed");
    REQUIRE(tv_route_log_register_sink(&dummy_sink, nullptr) == TV_ROUTE_ERR_INVALID_ARG,
            "second registration must fail without mutating sink");

    for (uint16_t ch = 0u; ch < static_cast<uint16_t>(TV_ROUTE_LOG_CH_COUNT); ++ch) {
        const char* cname = tv_route_log_channel_name(ch);
        REQUIRE(cname != nullptr && std::strncmp(cname, "sdk.route.", 10u) == 0, "channel prefix");
    }
    REQUIRE(tv_route_log_channel_name(9999u) != nullptr, "unknown channel non-null");
    REQUIRE(tv_route_log_event_name(9999u) != nullptr, "unknown event non-null");
    REQUIRE(tv_route_log_key_name(9999u) != nullptr, "unknown key non-null");
    REQUIRE(std::strcmp(tv_route_log_event_name(TV_ROUTE_EV_MIDGARD_ERR_171), "MIDGARD_ERR_171") == 0,
            "midgard 171 event name");

    // 1. Release profile hard-clamps sdk.route.midgard to ERROR even if caller tries DEBUG.
    tv_route_log_set_runtime_profile(TV_ROUTE_PROFILE_RELEASE);
    tv_route_log_set_channel_level(TV_ROUTE_LOG_CH_MIDGARD, TV_ROUTE_LOG_DEBUG);
    REQUIRE(tv_route_log_get_channel_level(TV_ROUTE_LOG_CH_MIDGARD) == TV_ROUTE_LOG_ERROR,
            "Release profile must hard-clamp midgard to ERROR");

    // INFO & WARN messages containing raw coordinates must be completely dropped in Release.
    tv_route_midgard_ingest_message(TV_ROUTE_LOG_INFO, "route lat=52.5150 lon=13.3600", 0);
    tv_route_midgard_ingest_message(TV_ROUTE_LOG_WARN, "tile slow lat=52.5150 lon=13.3600", 0);
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.empty(), "Release clamp must suppress midgard INFO/WARN");
    }

    // ERROR message passes as strictly numeric MIDGARD_ERR_171 with zero raw text.
    tv_route_midgard_ingest_message(
        TV_ROUTE_LOG_ERROR,
        "No suitable edges near lat=52.5150,lon=13.3600 error 171",
        171);
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.size() == 1u, "Release midgard ERROR must emit 1 record");
        const auto& r = cap.records.back();
        REQUIRE(r.struct_size == 128u, "struct_size == 128");
        REQUIRE(r.channel_id == TV_ROUTE_LOG_CH_MIDGARD, "midgard channel");
        REQUIRE(r.event_id == TV_ROUTE_EV_MIDGARD_ERR_171, "mapped to MIDGARD_ERR_171");
        REQUIRE(r.status_code == TV_ROUTE_ERR_NO_SUITABLE_EDGES, "status 171");
        REQUIRE(r.mono_ns > 0ull, "mono_ns > 0");
    }

    // 2. Beta/Diagnostic profile allows WARN but still clamps INFO/DEBUG.
    tv_route_log_set_runtime_profile(TV_ROUTE_PROFILE_BETA_DIAGNOSTIC);
    tv_route_log_set_channel_level(TV_ROUTE_LOG_CH_MIDGARD, TV_ROUTE_LOG_DEBUG);
    REQUIRE(tv_route_log_get_channel_level(TV_ROUTE_LOG_CH_MIDGARD) == TV_ROUTE_LOG_WARN,
            "Beta/Diagnostic must clamp midgard to WARN");
    tv_route_midgard_ingest_message(TV_ROUTE_LOG_INFO, "ignored info", 0);
    tv_route_midgard_ingest_message(TV_ROUTE_LOG_WARN, "tile mmap slow", 3);
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.size() == 2u, "Beta profile must emit WARN and drop INFO");
        REQUIRE(cap.records.back().event_id == TV_ROUTE_EV_MIDGARD_TILE_IO, "tile io signature");
    }

    // 3. Actor open failure emits ACTOR_OPEN_ERR with PATH sensitivity hash.
    tv_route_log_set_channel_level(TV_ROUTE_LOG_CH_ACTOR, TV_ROUTE_LOG_INFO);
    tv_route_actor_t* missing_actor = nullptr;
    REQUIRE(tv_route_actor_open("/tmp/nonexistent_tv_route_pack_85.tar", &missing_actor) == TV_ROUTE_ERR_NOT_FOUND,
            "missing tar returns NOT_FOUND");
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.size() == 3u, "ACTOR_OPEN_ERR emitted");
        const auto& r = cap.records.back();
        REQUIRE(r.channel_id == TV_ROUTE_LOG_CH_ACTOR, "actor channel");
        REQUIRE(r.event_id == TV_ROUTE_EV_ACTOR_OPEN_ERR, "ACTOR_OPEN_ERR event");
        REQUIRE(r.kv_count == 1u && r.kvs[0].sensitivity == TV_ROUTE_SENS_PATH, "PATH sensitivity");
    }

    std::printf("test_route_log: PASS (records=3, midgard Release clamp verified)\n");
    return EXIT_SUCCESS;
}
