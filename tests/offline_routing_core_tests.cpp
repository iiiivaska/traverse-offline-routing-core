#include "tv_route_core.h"

#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

#define REQUIRE(cond)                                                                      \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "TEST FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::_Exit(EXIT_FAILURE);                                                      \
        }                                                                                  \
    } while (0)

struct TempDir {
    fs::path path;

    explicit TempDir(const char* prefix) {
        const std::string name =
            std::string(prefix) + "-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
            std::to_string(counter().fetch_add(1u));
        path = fs::temp_directory_path() / name;
        fs::remove_all(path);
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    static std::atomic<uint64_t>& counter() {
        static std::atomic<uint64_t> c{0u};
        return c;
    }
};

struct TarMemberSpec {
    std::string name;
    std::vector<uint8_t> payload;
};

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

void write_synthetic_tar(const fs::path& tar_path, const std::vector<TarMemberSpec>& members) {
    std::ofstream out(tar_path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    uint8_t hdr[512]{};
    static constexpr uint8_t kZeroBlock[512]{};
    for (const auto& m : members) {
        write_ustar_header(m.name, m.payload.size(), hdr);
        out.write(reinterpret_cast<const char*>(hdr), 512);
        if (!m.payload.empty()) {
            out.write(reinterpret_cast<const char*>(m.payload.data()),
                      static_cast<std::streamsize>(m.payload.size()));
            const size_t rem = m.payload.size() % 512u;
            if (rem != 0u) {
                out.write(reinterpret_cast<const char*>(kZeroBlock),
                          static_cast<std::streamsize>(512u - rem));
            }
        }
    }
    out.write(reinterpret_cast<const char*>(kZeroBlock), 512);
    out.write(reinterpret_cast<const char*>(kZeroBlock), 512);
    out.flush();
    REQUIRE(out.good());
}

std::vector<uint8_t> make_synthetic_tile_payload(uint32_t seed, size_t byte_len) {
    std::vector<uint8_t> buf(byte_len);
    uint32_t x = seed ^ 0x9e3779b9u;
    for (size_t i = 0; i < byte_len; ++i) {
        x ^= x << 13u;
        x ^= x >> 17u;
        x ^= x << 5u;
        buf[i] = static_cast<uint8_t>(x & 0xffu);
    }
    return buf;
}

uint64_t read_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (size_t i = 0; i < 8u; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    }
    return v;
}

uint32_t read_le32(const uint8_t* p) {
    uint32_t v = 0;
    for (size_t i = 0; i < 4u; ++i) {
        v |= static_cast<uint32_t>(p[i]) << (i * 8u);
    }
    return v;
}

void test_abi_and_tile_grid() {
    REQUIRE(tv_route_abi_version() == TV_ROUTE_CORE_ABI_VERSION);

    tv_route_buffer_t buf{};
    REQUIRE(tv_route_buffer_alloc(128u, &buf) == TV_ROUTE_OK);
    REQUIRE(buf.data != nullptr && buf.len == 128u);
    for (size_t i = 0; i < buf.len; ++i) {
        REQUIRE(buf.data[i] == 0u);
    }
    tv_route_buffer_free(&buf);
    REQUIRE(buf.data == nullptr && buf.len == 0u);
    REQUIRE(tv_route_buffer_alloc(0u, &buf) == TV_ROUTE_ERR_INVALID_ARG);

    // Canonical Valhalla grid check for Berlin lat = 52.50 seam (verified in Gate #35):
    // L0: 0/003/198.gph (3198), L1: 1/051/313.gph (51313)
    // L2 South (Pack A): 2/000/820/133.gph (820133)
    // L2 North (Pack B / Berlin Tiergarten): 2/000/821/573.gph (821573)
    uint32_t idx = 0u;
    uint32_t packed = 0u;

    REQUIRE(tv_route_tile_id_for_lat_lon(52.51450, 13.35010, 0u, &idx, &packed) == TV_ROUTE_OK);
    REQUIRE(idx == 3198u);
    REQUIRE(packed == ((3198u << 3u) | 0u));

    REQUIRE(tv_route_tile_id_for_lat_lon(52.51450, 13.35010, 1u, &idx, &packed) == TV_ROUTE_OK);
    REQUIRE(idx == 51313u);
    REQUIRE(packed == ((51313u << 3u) | 1u));

    REQUIRE(tv_route_tile_id_for_lat_lon(52.49000, 13.35010, 2u, &idx, &packed) == TV_ROUTE_OK);
    REQUIRE(idx == 820133u);
    REQUIRE(packed == ((820133u << 3u) | 2u));

    REQUIRE(tv_route_tile_id_for_lat_lon(52.51450, 13.35010, 2u, &idx, &packed) == TV_ROUTE_OK);
    REQUIRE(idx == 821573u);
    REQUIRE(packed == ((821573u << 3u) | 2u));

    REQUIRE(tv_route_tile_id_for_lat_lon(95.0, 13.35, 2u, &idx, &packed) == TV_ROUTE_ERR_INVALID_ARG);
    REQUIRE(tv_route_tile_id_for_lat_lon(52.5, 13.35, 3u, &idx, &packed) == TV_ROUTE_ERR_INVALID_ARG);
}

void test_multipack_assembly_and_unified_index() {
    TempDir tmp("tv-route-asm");
    const auto l0_bytes = make_synthetic_tile_payload(1001u, 16384u);
    const auto l1_bytes = make_synthetic_tile_payload(1002u, 20480u);
    const auto l2_a_bytes = make_synthetic_tile_payload(2001u, 24576u);
    const auto l2_b_bytes = make_synthetic_tile_payload(2002u, 28672u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";

    write_synthetic_tar(pack_a, {
                                    {"0/003/198.gph", l0_bytes},
                                    {"1/051/313.gph", l1_bytes},
                                    {"2/000/820/133.gph", l2_a_bytes},
                                });
    write_synthetic_tar(pack_b, {
                                    {"0/003/198.gph", l0_bytes},
                                    {"1/051/313.gph", l1_bytes},
                                    {"2/000/821/573.gph", l2_b_bytes},
                                });

    const std::string a_str = pack_a.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    tv_route_pack_input_t inputs[2]{
        {a_str.c_str(), "2026-12-01-eu-v1"},
        {b_str.c_str(), "2026-12-01-eu-v1"},
    };
    tv_route_assembly_result_t res1{};
    REQUIRE(tv_route_assemble_packs(inputs, 2u, out_str.c_str(), 0u, 0u, &res1) == TV_ROUTE_OK);

    REQUIRE(res1.tile_count == 4u);
    REQUIRE(res1.dedup_shared_tiles == 2u);
    REQUIRE(res1.l0_tile_count == 1u);
    REQUIRE(res1.l1_tile_count == 1u);
    REQUIRE(res1.l2_tile_count == 2u);
    REQUIRE((res1.tar_bytes % 512u) == 0u);
    REQUIRE(fs::file_size(res1.combined_tar_path) == res1.tar_bytes);
    REQUIRE(std::strlen(res1.version_tag) == 12u);

    char active_name[64]{};
    size_t active_len = 0u;
    REQUIRE(tv_route_read_active_version(out_str.c_str(), active_name, sizeof(active_name), &active_len) ==
            TV_ROUTE_OK);
    REQUIRE(std::string_view(active_name, active_len) == std::string_view(res1.active_filename));

    // Verify member #0 is index.bin (<QII, 4 * 16 = 64 bytes) with exact offsets & packed GraphIds
    std::ifstream combined(res1.combined_tar_path, std::ios::binary);
    REQUIRE(combined.good());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(combined)), std::istreambuf_iterator<char>());
    REQUIRE(raw.size() == res1.tar_bytes);
    REQUIRE(std::string_view(reinterpret_cast<const char*>(raw.data()), 9u) == "index.bin");

    const uint32_t expected_ids[4] = {
        (3198u << 3u) | 0u,
        (51313u << 3u) | 1u,
        (820133u << 3u) | 2u,
        (821573u << 3u) | 2u,
    };
    const uint32_t expected_sizes[4] = {16384u, 20480u, 24576u, 28672u};
    for (size_t i = 0; i < 4u; ++i) {
        const uint8_t* entry = raw.data() + 512u + i * 16u;
        const uint64_t off = read_le64(entry);
        const uint32_t pid = read_le32(entry + 8u);
        const uint32_t sz = read_le32(entry + 12u);
        REQUIRE(pid == expected_ids[i]);
        REQUIRE(sz == expected_sizes[i]);
        REQUIRE(off >= 1024u && (off % 512u) == 0u);
        REQUIRE(off + sz <= raw.size());
    }

    // Determinism check: assembling in reverse pack order produces identical version_tag
    tv_route_pack_input_t reversed[2]{inputs[1], inputs[0]};
    tv_route_assembly_result_t res2{};
    REQUIRE(tv_route_assemble_packs(reversed, 2u, out_str.c_str(), 0u, 0u, &res2) == TV_ROUTE_OK);
    REQUIRE(std::string_view(res1.version_tag) == std::string_view(res2.version_tag));

    // FIPS 180-4 SHA-256 & Gate #35 parity check:
    // tile 0/003/198.gph with payload "abc" -> version_tag MUST equal "650f73931e35"
    const fs::path fips_pack = tmp.path / "fips_abc.tar";
    const fs::path fips_out = tmp.path / "fips_out";
    write_synthetic_tar(fips_pack, {{"0/003/198.gph", {'a', 'b', 'c'}}});
    const std::string fips_str = fips_pack.string();
    const std::string fips_out_str = fips_out.string();
    tv_route_pack_input_t fips_in[1]{{fips_str.c_str(), "epoch-fips"}};
    tv_route_assembly_result_t fips_res{};
    REQUIRE(tv_route_assemble_packs(fips_in, 1u, fips_out_str.c_str(), 0u, 0u, &fips_res) == TV_ROUTE_OK);
    REQUIRE(std::string_view(fips_res.version_tag) == "650f73931e35");
}

void test_hypothesis_1_epoch_and_shared_tile_mismatch() {
    TempDir tmp("tv-route-h1");
    const auto l0_bytes = make_synthetic_tile_payload(3001u, 8192u);
    auto l0_mutated = l0_bytes;
    l0_mutated[4096u] ^= 0xffu; // Single flipped byte in shared L0 ancestor!

    const auto l1_bytes = make_synthetic_tile_payload(3002u, 8192u);
    const auto l2_a = make_synthetic_tile_payload(3003u, 8192u);
    const auto l2_b = make_synthetic_tile_payload(3004u, 8192u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b_clean = tmp.path / "pack_b_clean.tar";
    const fs::path pack_b_mut = tmp.path / "pack_b_mut.tar";
    const fs::path out_dir = tmp.path / "active";

    write_synthetic_tar(pack_a, {{"0/003/198.gph", l0_bytes},
                                 {"1/051/313.gph", l1_bytes},
                                 {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b_clean, {{"0/003/198.gph", l0_bytes},
                                       {"1/051/313.gph", l1_bytes},
                                       {"2/000/821/573.gph", l2_b}});
    write_synthetic_tar(pack_b_mut, {{"0/003/198.gph", l0_mutated},
                                     {"1/051/313.gph", l1_bytes},
                                     {"2/000/821/573.gph", l2_b}});

    // Establish initial valid v1 active_version
    const std::string a_str = pack_a.string();
    const std::string b_clean_str = pack_b_clean.string();
    const std::string b_mut_str = pack_b_mut.string();
    const std::string out_str = out_dir.string();

    tv_route_pack_input_t v1_in[1]{{a_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t v1_res{};
    REQUIRE(tv_route_assemble_packs(v1_in, 1u, out_str.c_str(), 0u, 0u, &v1_res) == TV_ROUTE_OK);

    // 1a. Mismatched graph_epoch_id
    tv_route_pack_input_t bad_epoch[2]{
        {a_str.c_str(), "epoch-2026-12"},
        {b_clean_str.c_str(), "epoch-2027-01"},
    };
    tv_route_assembly_result_t fail_res{};
    REQUIRE(tv_route_assemble_packs(bad_epoch, 2u, out_str.c_str(), 0u, 0u, &fail_res) ==
            TV_ROUTE_ERR_EPOCH_MISMATCH);

    // 1b. Same graph_epoch_id, mutated byte in shared L0 tile -> SHA-256 mismatch
    tv_route_pack_input_t bad_sha[2]{
        {a_str.c_str(), "epoch-2026-12"},
        {b_mut_str.c_str(), "epoch-2026-12"},
    };
    REQUIRE(tv_route_assemble_packs(bad_sha, 2u, out_str.c_str(), 0u, 0u, &fail_res) ==
            TV_ROUTE_ERR_EPOCH_MISMATCH);

    // Confirm prior active_version is completely untouched
    char active_name[64]{};
    REQUIRE(tv_route_read_active_version(out_str.c_str(), active_name, sizeof(active_name), nullptr) ==
            TV_ROUTE_OK);
    REQUIRE(std::string_view(active_name) == std::string_view(v1_res.active_filename));
}

void test_hypothesis_2_strip_embedded_index_bin_and_corrupt_guards() {
    TempDir tmp("tv-route-h2");
    const auto l0_bytes = make_synthetic_tile_payload(4001u, 4096u);
    const auto l1_bytes = make_synthetic_tile_payload(4002u, 4096u);
    const auto l2_a = make_synthetic_tile_payload(4003u, 4096u);
    const auto l2_b = make_synthetic_tile_payload(4004u, 4096u);
    const std::vector<uint8_t> stale_index(48u, 0xaa); // Bogus embedded index.bin inside Pack A!

    const fs::path pack_a_indexed = tmp.path / "pack_a_with_index.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";

    write_synthetic_tar(pack_a_indexed, {{"index.bin", stale_index},
                                         {"0/003/198.gph", l0_bytes},
                                         {"1/051/313.gph", l1_bytes},
                                         {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b, {{"index.bin", stale_index},
                                 {"0/003/198.gph", l0_bytes},
                                 {"1/051/313.gph", l1_bytes},
                                 {"2/000/821/573.gph", l2_b}});

    const std::string a_str = pack_a_indexed.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    tv_route_pack_input_t inputs[2]{
        {a_str.c_str(), "epoch-2026-12"},
        {b_str.c_str(), "epoch-2026-12"},
    };
    tv_route_assembly_result_t res{};
    REQUIRE(tv_route_assemble_packs(inputs, 2u, out_str.c_str(), 0u, 0u, &res) == TV_ROUTE_OK);
    REQUIRE(res.tile_count == 4u);

    // Open actor and confirm Pack B was NOT dropped!
    tv_route_actor_t* actor = nullptr;
    REQUIRE(tv_route_actor_open(res.combined_tar_path, &actor) == TV_ROUTE_OK);
    uint32_t tile_count = 0u;
    REQUIRE(tv_route_actor_tile_count(actor, &tile_count) == TV_ROUTE_OK);
    REQUIRE(tile_count == 4u);

    tv_route_locate_result_t loc_b{};
    REQUIRE(tv_route_actor_locate(actor, 52.51450, 13.35010, 500.0, &loc_b) == TV_ROUTE_OK);
    REQUIRE(loc_b.tile_index == 821573u);
    tv_route_actor_close(actor);

    // Negative C4a: Unaligned tar tail (size % 512 != 0)
    const fs::path unaligned = tmp.path / "unaligned.tar";
    {
        fs::copy_file(pack_b, unaligned);
        std::ofstream append(unaligned, std::ios::binary | std::ios::app);
        const std::string junk(137u, 'X');
        append.write(junk.data(), static_cast<std::streamsize>(junk.size()));
    }
    const std::string unaligned_str = unaligned.string();
    tv_route_pack_input_t bad_unaligned[1]{{unaligned_str.c_str(), "epoch-2026-12"}};
    REQUIRE(tv_route_assemble_packs(bad_unaligned, 1u, out_str.c_str(), 0u, 0u, &res) ==
            TV_ROUTE_ERR_CORRUPT_ARCHIVE);

    // Negative C4b: Corrupted ustar header checksum
    const fs::path bad_chk = tmp.path / "bad_checksum.tar";
    {
        std::ifstream src(pack_b, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(src)),
                                   std::istreambuf_iterator<char>());
        std::memcpy(bytes.data() + 148u, "999999", 6u);
        std::ofstream dst(bad_chk, std::ios::binary | std::ios::trunc);
        dst.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    const std::string bad_chk_str = bad_chk.string();
    tv_route_pack_input_t bad_chk_in[1]{{bad_chk_str.c_str(), "epoch-2026-12"}};
    REQUIRE(tv_route_assemble_packs(bad_chk_in, 1u, out_str.c_str(), 0u, 0u, &res) ==
            TV_ROUTE_ERR_CORRUPT_ARCHIVE);
}

void test_hypothesis_3_enospc_and_150mib_reserve() {
    TempDir tmp("tv-route-h3");
    const auto l0 = make_synthetic_tile_payload(5001u, 8192u);
    const auto l2_a = make_synthetic_tile_payload(5002u, 8192u);
    const auto l2_b = make_synthetic_tile_payload(5003u, 8192u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";
    write_synthetic_tar(pack_a, {{"0/003/198.gph", l0}, {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b, {{"0/003/198.gph", l0}, {"2/000/821/573.gph", l2_b}});

    const std::string a_str = pack_a.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    // Assemble valid v1 first
    tv_route_pack_input_t v1_in[1]{{a_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t v1_res{};
    REQUIRE(tv_route_assemble_packs(v1_in, 1u, out_str.c_str(), 0u, 0u, &v1_res) == TV_ROUTE_OK);

    // Simulate free_bytes == 150 MiB exactly (< estimated_tar_bytes + 150 MiB reserve)
    tv_route_pack_input_t v2_in[2]{
        {a_str.c_str(), "epoch-2026-12"},
        {b_str.c_str(), "epoch-2026-12"},
    };
    tv_route_assembly_result_t fail_res{};
    const tv_route_status_t st = tv_route_assemble_packs(
        v2_in, 2u, out_str.c_str(), 0u, TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES, &fail_res);
    REQUIRE(st == TV_ROUTE_ERR_NO_SPACE);
    REQUIRE(st == TV_ROUTE_ERR_ENOSPC);

    // Ensure zero .tmp files remain and active_version still points to v1
    for (const auto& entry : fs::directory_iterator(out_dir)) {
        const std::string fname = entry.path().filename().string();
        REQUIRE(fname.find(".tmp") == std::string::npos);
    }
    char active_name[64]{};
    REQUIRE(tv_route_read_active_version(out_str.c_str(), active_name, sizeof(active_name), nullptr) ==
            TV_ROUTE_OK);
    REQUIRE(std::string_view(active_name) == std::string_view(v1_res.active_filename));
}

void test_actor_stack_cutoff_171_routing_and_trace() {
    TempDir tmp("tv-route-actor");
    const auto l0 = make_synthetic_tile_payload(6001u, 16384u);
    const auto l1 = make_synthetic_tile_payload(6002u, 16384u);
    const auto l2_a = make_synthetic_tile_payload(6003u, 16384u);
    const auto l2_b = make_synthetic_tile_payload(6004u, 16384u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";
    write_synthetic_tar(pack_a, {{"0/003/198.gph", l0},
                                 {"1/051/313.gph", l1},
                                 {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b, {{"0/003/198.gph", l0},
                                 {"1/051/313.gph", l1},
                                 {"2/000/821/573.gph", l2_b}});

    const std::string a_str = pack_a.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    // 1. Pack A only: verify 16 MB stack, intra-pack locate/route OK, Pack B -> 171 (zero L0/L1 leak!)
    tv_route_pack_input_t a_only[1]{{a_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t a_res{};
    REQUIRE(tv_route_assemble_packs(a_only, 1u, out_str.c_str(), 0u, 0u, &a_res) == TV_ROUTE_OK);

    tv_route_actor_t* actor_a = nullptr;
    REQUIRE(tv_route_actor_open(a_res.combined_tar_path, &actor_a) == TV_ROUTE_OK);

    size_t stack_bytes = 0u;
    REQUIRE(tv_route_actor_worker_stack_size(actor_a, &stack_bytes) == TV_ROUTE_OK);
    REQUIRE(stack_bytes >= TV_ROUTE_ACTOR_STACK_SIZE_BYTES);

    // Probe inside Pack B (1.61 km north of 52.50 seam) -> MUST return 171 even if caller asks for 35 km cutoff!
    tv_route_locate_result_t loc_fail{};
    REQUIRE(tv_route_actor_locate(actor_a, 52.51450, 13.35010, 500.0, &loc_fail) ==
            TV_ROUTE_ERR_NO_SUITABLE_EDGES);
    REQUIRE(tv_route_actor_locate(actor_a, 52.51450, 13.35010, 35000.0, &loc_fail) ==
            TV_ROUTE_ERR_NO_SUITABLE_EDGES);

    // Probe 220 m past seam into Pack B -> snaps onto Pack A border within 500 m cutoff
    tv_route_locate_result_t loc_border{};
    REQUIRE(tv_route_actor_locate(actor_a, 52.50200, 13.35010, 500.0, &loc_border) == TV_ROUTE_OK);
    REQUIRE(loc_border.tile_index == 820133u);
    REQUIRE(loc_border.snap_distance_m > 100.0 && loc_border.snap_distance_m <= 500.0);

    // Route Pack A -> Pack B on Pack A only -> 171
    const tv_route_coord_t cross_pts[2] = {{52.49000, 13.35010}, {52.51450, 13.35010}};
    tv_route_request_t cross_req{};
    cross_req.waypoints = cross_pts;
    cross_req.waypoint_count = 2u;
    cross_req.costing = TV_ROUTE_COSTING_BICYCLE;
    cross_req.search_cutoff_m = 500.0;
    cross_req.steps_factor = 50.0;
    tv_route_response_t resp{};
    REQUIRE(tv_route_actor_route(actor_a, &cross_req, &resp) == TV_ROUTE_ERR_NO_SUITABLE_EDGES);

    tv_route_actor_close(actor_a);

    // 2. Pack A + Pack B combined: cross-border route and trace_attributes succeed
    tv_route_pack_input_t ab_in[2]{{a_str.c_str(), "epoch-2026-12"},
                                   {b_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t ab_res{};
    REQUIRE(tv_route_assemble_packs(ab_in, 2u, out_str.c_str(), 0u, 0u, &ab_res) == TV_ROUTE_OK);

    tv_route_actor_t* actor_ab = nullptr;
    REQUIRE(tv_route_actor_open(ab_res.combined_tar_path, &actor_ab) == TV_ROUTE_OK);

    REQUIRE(tv_route_actor_route(actor_ab, &cross_req, &resp) == TV_ROUTE_OK);
    REQUIRE(resp.distance_m > 2500.0 && resp.distance_m < 3500.0);
    REQUIRE(resp.duration_s > 0.0);
    REQUIRE(resp.max_snap_distance_m <= 500.0);
    REQUIRE(resp.tiles_traversed == 4u);
    REQUIRE(resp.point_count == 3u); // start, lat=52.50 seam crossing, end
    REQUIRE(std::abs(resp.geometry_points[1].lat - 52.50) < 1e-6);
    REQUIRE(resp.polyline6 != nullptr && std::strlen(resp.polyline6) > 0u);
    tv_route_response_free(&resp);
    REQUIRE(resp.geometry_points == nullptr && resp.polyline6 == nullptr);

    tv_route_trace_request_t trace_req{cross_pts, 2u, 500.0};
    tv_route_trace_result_t trace_res{};
    REQUIRE(tv_route_actor_trace_attributes(actor_ab, &trace_req, &trace_res) == TV_ROUTE_OK);
    REQUIRE(trace_res.matched_point_count == 2u);
    REQUIRE(trace_res.tiles_touched == 2u);
    REQUIRE(trace_res.matched_distance_m > 2500.0);
    REQUIRE(trace_res.tile_ids != nullptr);
    tv_route_trace_result_free(&trace_res);
    REQUIRE(trace_res.tile_ids == nullptr);

    tv_route_actor_close(actor_ab);
}

void test_hypothesis_4_live_unlink_v1_concurrent_dual_actor_zero_sigbus() {
    const int fd_probe_before = ::dup(0);
    REQUIRE(fd_probe_before >= 0);
    REQUIRE(::close(fd_probe_before) == 0);

    TempDir tmp("tv-route-h4");
    // Multi-page (>= 64 KiB) tiles so mmap spans many 4 KiB OS pages
    const auto l0 = make_synthetic_tile_payload(7001u, 65536u);
    const auto l1 = make_synthetic_tile_payload(7002u, 65536u);
    const auto l2_a = make_synthetic_tile_payload(7003u, 65536u);
    const auto l2_b = make_synthetic_tile_payload(7004u, 65536u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";
    write_synthetic_tar(pack_a, {{"0/003/198.gph", l0},
                                 {"1/051/313.gph", l1},
                                 {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b, {{"0/003/198.gph", l0},
                                 {"1/051/313.gph", l1},
                                 {"2/000/821/573.gph", l2_b}});

    const std::string a_str = pack_a.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    // 1. Assemble v1 (Pack A only) and open pinned Actor v1
    tv_route_pack_input_t v1_in[1]{{a_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t v1_res{};
    REQUIRE(tv_route_assemble_packs(v1_in, 1u, out_str.c_str(), 0u, 0u, &v1_res) == TV_ROUTE_OK);

    tv_route_actor_t* actor_v1 = nullptr;
    REQUIRE(tv_route_actor_open(v1_res.combined_tar_path, &actor_v1) == TV_ROUTE_OK);

    // 2. Assemble v2 (Pack A + Pack B) -> atomic active_version swap
    tv_route_pack_input_t v2_in[2]{{a_str.c_str(), "epoch-2026-12"},
                                   {b_str.c_str(), "epoch-2026-12"}};
    tv_route_assembly_result_t v2_res{};
    REQUIRE(tv_route_assemble_packs(v2_in, 2u, out_str.c_str(), 0u, 0u, &v2_res) == TV_ROUTE_OK);
    REQUIRE(std::string_view(v1_res.combined_tar_path) != std::string_view(v2_res.combined_tar_path));

    // 3. Unlink v1 from filesystem immediately while Actor v1 holds pinned mmap FD!
    REQUIRE(::unlink(v1_res.combined_tar_path) == 0);
    REQUIRE(!fs::exists(v1_res.combined_tar_path));

    // 4. Open Actor v2 in the same process
    tv_route_actor_t* actor_v2 = nullptr;
    REQUIRE(tv_route_actor_open(v2_res.combined_tar_path, &actor_v2) == TV_ROUTE_OK);

    // 5. Run concurrent & interleaved queries on BOTH pinned Actor v1 and Actor v2 -> 0 SIGBUS!
    std::atomic<bool> failed{false};

    std::thread t1([&]() {
        const tv_route_coord_t intra_a[2] = {{52.48500, 13.34000}, {52.49500, 13.36000}};
        const tv_route_coord_t cross_ab[2] = {{52.49000, 13.35010}, {52.51450, 13.35010}};
        for (int i = 0; i < 20; ++i) {
            tv_route_request_t req_ok{intra_a, 2u, TV_ROUTE_COSTING_BICYCLE, 500.0, 50.0};
            tv_route_response_t resp_ok{};
            if (tv_route_actor_route(actor_v1, &req_ok, &resp_ok) != TV_ROUTE_OK ||
                resp_ok.distance_m <= 0.0) {
                failed.store(true);
                return;
            }
            tv_route_response_free(&resp_ok);

            tv_route_request_t req_171{cross_ab, 2u, TV_ROUTE_COSTING_BICYCLE, 500.0, 50.0};
            tv_route_response_t resp_171{};
            if (tv_route_actor_route(actor_v1, &req_171, &resp_171) !=
                TV_ROUTE_ERR_NO_SUITABLE_EDGES) {
                failed.store(true);
                return;
            }
        }
    });

    std::thread t2([&]() {
        const tv_route_coord_t cross_ab[2] = {{52.49000, 13.35010}, {52.51450, 13.35010}};
        for (int i = 0; i < 20; ++i) {
            tv_route_request_t req{cross_ab, 2u, TV_ROUTE_COSTING_BICYCLE, 500.0, 50.0};
            tv_route_response_t resp{};
            if (tv_route_actor_route(actor_v2, &req, &resp) != TV_ROUTE_OK ||
                resp.tiles_traversed != 4u || resp.distance_m <= 2500.0) {
                failed.store(true);
                return;
            }
            tv_route_response_free(&resp);
        }
    });

    t1.join();
    t2.join();
    REQUIRE(!failed.load());

    tv_route_actor_close(actor_v1);
    tv_route_actor_close(actor_v2);

    // Confirm zero leaked file descriptors across assembly + dual actor open/close lifecycle
    const int fd_probe_after = ::dup(0);
    REQUIRE(fd_probe_after == fd_probe_before);
    REQUIRE(::close(fd_probe_after) == 0);
}

void test_concurrent_assemble_same_output_dir() {
    // Regression test for PR #53 P1 finding:
    // 4 concurrent calls to tv_route_assemble_packs targeting the same output_dir MUST use
    // isolated unique temp files (tar + active_version) with zero O_TRUNC/ENOENT races.
    TempDir tmp("tv-route-concurrent-asm");
    const auto l0 = make_synthetic_tile_payload(8001u, 16384u);
    const auto l2_a = make_synthetic_tile_payload(8002u, 16384u);
    const auto l2_b = make_synthetic_tile_payload(8003u, 16384u);

    const fs::path pack_a = tmp.path / "pack_a.tar";
    const fs::path pack_b = tmp.path / "pack_b.tar";
    const fs::path out_dir = tmp.path / "active";
    write_synthetic_tar(pack_a, {{"0/003/198.gph", l0}, {"2/000/820/133.gph", l2_a}});
    write_synthetic_tar(pack_b, {{"0/003/198.gph", l0}, {"2/000/821/573.gph", l2_b}});

    const std::string a_str = pack_a.string();
    const std::string b_str = pack_b.string();
    const std::string out_str = out_dir.string();

    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    workers.reserve(4u);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 10; ++iter) {
                tv_route_pack_input_t inputs[2]{
                    {a_str.c_str(), "epoch-concurrent"},
                    {b_str.c_str(), "epoch-concurrent"},
                };
                const size_t count = ((t + iter) % 2 == 0) ? 2u : 1u;
                tv_route_assembly_result_t res{};
                if (tv_route_assemble_packs(inputs, count, out_str.c_str(), 0u, 0u, &res) !=
                    TV_ROUTE_OK) {
                    failed.store(true);
                    return;
                }
                char active_name[64]{};
                size_t active_len = 0u;
                if (tv_route_read_active_version(out_str.c_str(), active_name, sizeof(active_name),
                                                 &active_len) != TV_ROUTE_OK ||
                    active_len == 0u) {
                    failed.store(true);
                    return;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    REQUIRE(!failed.load());

    // Zero leftover .tmp* files after all concurrent assemblies finish
    for (const auto& entry : fs::directory_iterator(out_dir)) {
        const std::string fname = entry.path().filename().string();
        REQUIRE(fname.find(".tmp") == std::string::npos);
    }
}

} // namespace

int main() {
    try {
        test_abi_and_tile_grid();
        test_multipack_assembly_and_unified_index();
        test_hypothesis_1_epoch_and_shared_tile_mismatch();
        test_hypothesis_2_strip_embedded_index_bin_and_corrupt_guards();
        test_hypothesis_3_enospc_and_150mib_reserve();
        test_actor_stack_cutoff_171_routing_and_trace();
        test_hypothesis_4_live_unlink_v1_concurrent_dual_actor_zero_sigbus();
        test_concurrent_assemble_same_output_dir();

        std::printf("offline-routing-core C++20 TDD suite: ALL 8 SUITES PASS\n");
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "TEST FAILED: uncaught exception: %s\n", e.what());
        return EXIT_FAILURE;
    }
}
