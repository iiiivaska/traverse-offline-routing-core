#include "route_internal.hpp"
#include "tv_route_core.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace {

std::atomic<int> g_sink_calls{0};
std::atomic<int> g_arg_evals{0};

void counting_sink(const tv_route_log_record_t* record, void*) {
    if (record != nullptr) {
        g_sink_calls.fetch_add(1, std::memory_order_relaxed);
    }
}

uint64_t side_effect_arg() noexcept {
    g_arg_evals.fetch_add(1, std::memory_order_relaxed);
    return 777ull;
}

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));          \
            return EXIT_FAILURE;                                                            \
        }                                                                                   \
    } while (0)

} // namespace

int main() {
    REQUIRE(tv_route_log_register_sink(&counting_sink, nullptr) == TV_ROUTE_OK, "register sink");
    tv_route_log_set_channel_level(TV_ROUTE_LOG_CH_ACTOR, TV_ROUTE_LOG_WARN);

    TV_ROUTE_LOG_EMIT(
        TV_ROUTE_LOG_CH_ACTOR,
        TV_ROUTE_LOG_INFO,
        TV_ROUTE_EV_ACTOR_OPEN,
        static_cast<int32_t>(TV_ROUTE_OK),
        traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILE_COUNT, side_effect_arg()));
    REQUIRE(g_arg_evals.load() == 0, "arguments must not evaluate when level < min_level");
    REQUIRE(g_sink_calls.load() == 0, "sink must not be called when level < min_level");

    TV_ROUTE_LOG_EMIT(
        TV_ROUTE_LOG_CH_ACTOR,
        TV_ROUTE_LOG_ERROR,
        TV_ROUTE_EV_ACTOR_OPEN_ERR,
        static_cast<int32_t>(TV_ROUTE_ERR_IO),
        traverse::route::detail::kv_u64(TV_ROUTE_KEY_TILE_COUNT, side_effect_arg()));
    REQUIRE(g_arg_evals.load() == 1, "argument must evaluate once when enabled");
    REQUIRE(g_sink_calls.load() == 1, "sink must be invoked once");

    traverse::route::detail::log_mark_handle_created();
    REQUIRE(tv_route_log_register_sink(&counting_sink, nullptr) == TV_ROUTE_ERR_INVALID_ARG,
            "register after handle creation must fail");

    std::printf("test_route_log_macro: PASS\n");
    return EXIT_SUCCESS;
}
