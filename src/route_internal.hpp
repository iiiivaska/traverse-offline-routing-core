#ifndef TV_ROUTE_INTERNAL_HPP
#define TV_ROUTE_INTERNAL_HPP

#include "tv_route_core.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace traverse::route::detail {

inline constexpr size_t kTarBlockSize = 512u;
inline constexpr size_t kIndexEntrySize = 16u;
inline constexpr std::string_view kIndexFileName = "index.bin";
inline constexpr std::string_view kActiveVersionFile = "active_version";

struct CanonicalTileKey {
    uint8_t level = 0;
    uint32_t tile_index = 0;

    [[nodiscard]] constexpr uint32_t packed_graph_id() const noexcept {
        return (tile_index << 3u) | static_cast<uint32_t>(level & 0x7u);
    }

    [[nodiscard]] constexpr bool operator<(const CanonicalTileKey& other) const noexcept {
        if (level != other.level) {
            return level < other.level;
        }
        return tile_index < other.tile_index;
    }

    [[nodiscard]] constexpr bool operator==(const CanonicalTileKey& other) const noexcept {
        return level == other.level && tile_index == other.tile_index;
    }
};

struct TileBBox {
    double min_lat = 0.0;
    double min_lon = 0.0;
    double max_lat = 0.0;
    double max_lon = 0.0;
};

struct ParsedTarHeader {
    std::string name;
    uint64_t size = 0;
    char typeflag = '\0';
    bool is_zero_block = false;
    bool valid = false;
};

class Sha256 {
public:
    Sha256() noexcept;
    void update(const uint8_t* data, size_t len) noexcept;
    void update(std::string_view text) noexcept;
    std::array<uint8_t, 32> finalize() noexcept;
    static std::string to_hex(const std::array<uint8_t, 32>& digest);

private:
    void transform(const uint8_t block[64]) noexcept;

    uint32_t state_[8];
    uint64_t bit_len_ = 0;
    uint8_t buffer_[64];
    size_t buffer_len_ = 0;
};

constexpr uint64_t pad_to_512(uint64_t size) noexcept {
    const uint64_t rem = size % kTarBlockSize;
    return rem == 0u ? 0u : (kTarBlockSize - rem);
}

uint32_t internal_default_search_cutoff() noexcept;
bool validate_route_buffer_len(size_t len) noexcept;

double tile_size_deg(uint8_t level) noexcept;
uint32_t tile_cols_for_level(uint8_t level) noexcept;
uint32_t tile_rows_for_level(uint8_t level) noexcept;
bool is_valid_tile_key(CanonicalTileKey key) noexcept;
bool tile_for_lat_lon(double lat, double lon, uint8_t level, CanonicalTileKey& out_key) noexcept;
TileBBox tile_bbox(CanonicalTileKey key) noexcept;
CanonicalTileKey tile_ancestor(CanonicalTileKey key, uint8_t target_level) noexcept;
std::string format_tile_rel_path(CanonicalTileKey key);
bool parse_tile_rel_path(std::string_view raw_path, CanonicalTileKey& out_key) noexcept;

bool is_all_zero_block(const uint8_t block[kTarBlockSize]) noexcept;
ParsedTarHeader parse_ustar_header(const uint8_t block[kTarBlockSize]);
bool build_ustar_header(std::string_view name, uint64_t size, uint8_t out_block[kTarBlockSize]) noexcept;

void encode_le_u64(uint64_t val, uint8_t out[8]) noexcept;
void encode_le_u32(uint32_t val, uint8_t out[4]) noexcept;
uint64_t decode_le_u64(const uint8_t in[8]) noexcept;
uint32_t decode_le_u32(const uint8_t in[4]) noexcept;

double haversine_m(double lat1, double lon1, double lat2, double lon2) noexcept;
std::string encode_polyline6(const std::vector<tv_route_coord_t>& points);
bool decode_polyline6(std::string_view encoded, std::vector<tv_route_coord_t>& out_points);
std::string build_valhalla_config_json(std::string_view tiles_tar_path);
std::string build_valhalla_locate_request_json(double lat, double lon, double cutoff_m);
std::string build_valhalla_route_request_json(
    const std::vector<tv_route_coord_t>& waypoints,
    double cutoff_m,
    double steps_factor
);
std::string build_valhalla_trace_request_json(
    const std::vector<tv_route_coord_t>& shape,
    double cutoff_m
);

tv_route_status_t parse_valhalla_route_json(
    std::string_view json,
    const std::vector<tv_route_coord_t>& req_waypoints,
    tv_route_response_t* out_resp
);

tv_route_status_t parse_valhalla_locate_json(
    std::string_view json,
    double query_lat,
    double query_lon,
    double cutoff_m,
    uint32_t (*tile_size_lookup)(uint32_t packed_tile_id, void* ctx),
    void* lookup_ctx,
    tv_route_locate_result_t* out_loc
);

tv_route_status_t parse_valhalla_trace_json(
    std::string_view json,
    tv_route_trace_result_t* out_res
);

} // namespace traverse::route::detail

#endif /* TV_ROUTE_INTERNAL_HPP */
