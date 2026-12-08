#include "tv_route_core.h"

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

void write_ustar_header(std::string_view name, uint64_t size, uint8_t out[512]) {
    std::memset(out, 0, 512u);
    std::memcpy(out, name.data(), name.size());
    std::snprintf(reinterpret_cast<char*>(out + 100u), 8u, "%07o", 0644u);
    std::snprintf(reinterpret_cast<char*>(out + 108u), 8u, "%07o", 0u);
    std::snprintf(reinterpret_cast<char*>(out + 116u), 8u, "%07o", 0u);
    std::snprintf(reinterpret_cast<char*>(out + 124u), 12u, "%011llo",
                  static_cast<unsigned long long>(size));
    std::snprintf(reinterpret_cast<char*>(out + 136u), 12u, "%011llo", 0ull);
    std::memset(out + 148u, ' ', 8u);
    out[156u] = '0';
    std::memcpy(out + 257u, "ustar\0", 6u);
    out[263u] = '0';
    out[264u] = '0';

    uint32_t sum = 0;
    for (size_t i = 0; i < 512u; ++i) {
        sum += out[i];
    }
    char chk[8]{};
    std::snprintf(chk, sizeof(chk), "%06o", static_cast<unsigned>(sum));
    std::memcpy(out + 148u, chk, 6u);
    out[154u] = '\0';
    out[155u] = ' ';
}

struct DemoTile {
    std::string name;
    std::vector<uint8_t> data;
};

bool write_demo_pack(const fs::path& tar_path, const std::vector<DemoTile>& tiles) {
    std::ofstream out(tar_path, std::ios::binary | std::ios::trunc);
    if (!out.good()) {
        return false;
    }
    uint8_t hdr[512]{};
    static constexpr uint8_t kZeros[512]{};
    for (const auto& t : tiles) {
        write_ustar_header(t.name, t.data.size(), hdr);
        out.write(reinterpret_cast<const char*>(hdr), 512);
        out.write(reinterpret_cast<const char*>(t.data.data()),
                  static_cast<std::streamsize>(t.data.size()));
        const size_t rem = t.data.size() % 512u;
        if (rem != 0u) {
            out.write(reinterpret_cast<const char*>(kZeros),
                      static_cast<std::streamsize>(512u - rem));
        }
    }
    out.write(reinterpret_cast<const char*>(kZeros), 512);
    out.write(reinterpret_cast<const char*>(kZeros), 512);
    out.flush();
    return out.good();
}

std::vector<uint8_t> synthetic_tile(uint32_t seed, size_t len) {
    std::vector<uint8_t> buf(len);
    uint32_t x = seed ^ 0x85ebca6bu;
    for (size_t i = 0; i < len; ++i) {
        x ^= x << 13u;
        x ^= x >> 17u;
        x ^= x << 5u;
        buf[i] = static_cast<uint8_t>(x & 0xffu);
    }
    return buf;
}

} // namespace

int run_demo(int argc, char** argv) {
    if (tv_route_abi_version() != TV_ROUTE_CORE_ABI_VERSION) {
        std::fprintf(stderr, "ABI version mismatch: got %u\n", tv_route_abi_version());
        return EXIT_FAILURE;
    }

    if (argc > 1) {
        std::ifstream fixture(argv[1]);
        if (!fixture.good()) {
            std::fprintf(stderr, "Failed to open synthetic fixture: %s\n", argv[1]);
            return EXIT_FAILURE;
        }
    }

    const fs::path work_dir =
        fs::temp_directory_path() / ("tv-route-demo-" + std::to_string(static_cast<long long>(::getpid())));
    std::error_code ec;
    fs::remove_all(work_dir, ec);
    fs::create_directories(work_dir, ec);
    if (ec) {
        std::fprintf(stderr, "Failed to create demo temp directory\n");
        return EXIT_FAILURE;
    }

    auto cleanup = [&]() {
        std::error_code rm_ec;
        fs::remove_all(work_dir, rm_ec);
    };

    // Synthetic Berlin lat = 52.50 seam packs (Pack A: South 2/000/820/133.gph;
    // Pack B: Berlin Tiergarten North 2/000/821/573.gph; shared L0 0/003/198.gph & L1 1/051/313.gph)
    const auto l0 = synthetic_tile(101u, 32768u);
    const auto l1 = synthetic_tile(102u, 32768u);
    const auto l2_a = synthetic_tile(201u, 32768u);
    const auto l2_b = synthetic_tile(202u, 32768u);

    const fs::path pack_a = work_dir / "pack_a.tar";
    const fs::path pack_b = work_dir / "pack_b.tar";
    const fs::path active_dir = work_dir / "active";
    if (!write_demo_pack(pack_a, {{"0/003/198.gph", l0},
                                  {"1/051/313.gph", l1},
                                  {"2/000/820/133.gph", l2_a}}) ||
        !write_demo_pack(pack_b, {{"0/003/198.gph", l0},
                                  {"1/051/313.gph", l1},
                                  {"2/000/821/573.gph", l2_b}})) {
        std::fprintf(stderr, "Failed to generate synthetic pack archives\n");
        cleanup();
        return EXIT_FAILURE;
    }

    const std::string pack_a_str = pack_a.string();
    const std::string pack_b_str = pack_b.string();
    const std::string active_str = active_dir.string();

    // Step 1: Assemble Pack A -> open Actor v1
    tv_route_pack_input_t v1_in[1]{{pack_a_str.c_str(), "2026-12-01-demo-epoch"}};
    tv_route_assembly_result_t v1_res{};
    if (tv_route_assemble_packs(v1_in, 1u, active_str.c_str(), 0u, 0u, &v1_res) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Failed to assemble Pack A v1\n");
        cleanup();
        return EXIT_FAILURE;
    }

    tv_route_actor_t* actor_v1 = nullptr;
    if (tv_route_actor_open(v1_res.combined_tar_path, &actor_v1) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Failed to open Actor v1\n");
        cleanup();
        return EXIT_FAILURE;
    }

    // Step 2: Verify error 171 when probing un-installed Pack B (Berlin Tiergarten) on Actor v1
    const tv_route_coord_t cross_waypoints[2] = {
        {52.49000, 13.35010}, // Pack A (South of lat=52.50 seam)
        {52.51450, 13.35010}, // Pack B (Berlin Tiergarten bbox)
    };
    tv_route_request_t cross_req{
        cross_waypoints,
        2u,
        TV_ROUTE_COSTING_BICYCLE,
        TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M,
        TV_ROUTE_DEFAULT_STEPS_FACTOR,
    };
    tv_route_response_t resp_171{};
    const tv_route_status_t st_171 = tv_route_actor_route(actor_v1, &cross_req, &resp_171);
    if (st_171 != TV_ROUTE_ERR_NO_SUITABLE_EDGES) {
        std::fprintf(stderr, "Expected error 171 on Pack A only, got %d\n", static_cast<int>(st_171));
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    // Step 3: Assemble Pack A + Pack B -> atomic swap active_version to v2
    tv_route_pack_input_t v2_in[2]{
        {pack_a_str.c_str(), "2026-12-01-demo-epoch"},
        {pack_b_str.c_str(), "2026-12-01-demo-epoch"},
    };
    tv_route_assembly_result_t v2_res{};
    if (tv_route_assemble_packs(v2_in, 2u, active_str.c_str(), 0u, 0u, &v2_res) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Failed to assemble Pack A + Pack B v2\n");
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    // Step 4: Unlink v1 from disk immediately while Actor v1 remains pinned!
    if (::unlink(v1_res.combined_tar_path) != 0) {
        std::fprintf(stderr, "Failed to unlink v1 archive\n");
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    // Step 5: Open Actor v2 and serve requests on BOTH pinned Actor v1 and Actor v2 (0 SIGBUS!)
    tv_route_actor_t* actor_v2 = nullptr;
    if (tv_route_actor_open(v2_res.combined_tar_path, &actor_v2) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Failed to open Actor v2\n");
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    const tv_route_coord_t intra_a[2] = {{52.48600, 13.34500}, {52.49400, 13.35500}};
    tv_route_request_t intra_req{intra_a, 2u, TV_ROUTE_COSTING_BICYCLE, 500.0, 50.0};
    tv_route_response_t resp_v1{};
    if (tv_route_actor_route(actor_v1, &intra_req, &resp_v1) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Pinned Actor v1 failed after unlink(v1)\n");
        tv_route_actor_close(actor_v2);
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    tv_route_response_t resp_v2{};
    if (tv_route_actor_route(actor_v2, &cross_req, &resp_v2) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Actor v2 cross-border route failed\n");
        tv_route_response_free(&resp_v1);
        tv_route_actor_close(actor_v2);
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    // Also route Berlin Tiergarten fixture pair inside Pack B on Actor v2
    const tv_route_coord_t tiergarten_pts[2] = {{52.51450, 13.35010}, {52.51820, 13.37610}};
    tv_route_request_t tiergarten_req{tiergarten_pts, 2u, TV_ROUTE_COSTING_BICYCLE, 500.0, 50.0};
    tv_route_response_t resp_tg{};
    if (tv_route_actor_route(actor_v2, &tiergarten_req, &resp_tg) != TV_ROUTE_OK) {
        std::fprintf(stderr, "Actor v2 Tiergarten fixture route failed\n");
        tv_route_response_free(&resp_v2);
        tv_route_response_free(&resp_v1);
        tv_route_actor_close(actor_v2);
        tv_route_actor_close(actor_v1);
        cleanup();
        return EXIT_FAILURE;
    }

    std::printf(
        "offline-routing-core standalone demo: PASS (ABI=%u, v1_tiles=%u, v2_tiles=%u, "
        "v1_err_pack_b=%d, v1_pinned_dist=%.1fm, v2_cross_border=%.1fm, tiergarten=%.1fm, "
        "0 SIGBUS after unlink(v1))\n",
        tv_route_abi_version(),
        v1_res.tile_count,
        v2_res.tile_count,
        static_cast<int>(st_171),
        resp_v1.distance_m,
        resp_v2.distance_m,
        resp_tg.distance_m);

    tv_route_response_free(&resp_tg);
    tv_route_response_free(&resp_v2);
    tv_route_response_free(&resp_v1);
    tv_route_actor_close(actor_v2);
    tv_route_actor_close(actor_v1);
    cleanup();
    return EXIT_SUCCESS;
}

int main(int argc, char** argv) {
    try {
        return run_demo(argc, argv);
    } catch (...) {
        std::fprintf(stderr, "offline-routing-core demo: uncaught exception\n");
        return EXIT_FAILURE;
    }
}
