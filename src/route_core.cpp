#include "route_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>

namespace traverse::route::detail {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEarthRadiusM = 6371008.8;

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

bool parse_octal_field(const uint8_t* field, size_t len, uint64_t& out_val) noexcept {
    size_t i = 0;
    while (i < len && (field[i] == ' ' || field[i] == '\0')) {
        ++i;
    }
    if (i == len) {
        out_val = 0;
        return false;
    }
    uint64_t val = 0;
    bool has_digit = false;
    for (; i < len; ++i) {
        const uint8_t c = field[i];
        if (c == '\0' || c == ' ') {
            break;
        }
        if (c < '0' || c > '7') {
            return false;
        }
        if (val > (std::numeric_limits<uint64_t>::max() >> 3u)) {
            return false;
        }
        val = (val << 3u) | static_cast<uint64_t>(c - '0');
        has_digit = true;
    }
    for (; i < len; ++i) {
        if (field[i] != '\0' && field[i] != ' ') {
            return false;
        }
    }
    out_val = val;
    return has_digit;
}

std::string extract_cstr_field(const uint8_t* field, size_t max_len) {
    size_t len = 0;
    while (len < max_len && field[len] != '\0') {
        ++len;
    }
    return std::string(reinterpret_cast<const char*>(field), len);
}

void encode_signed_polyline_value(int64_t delta, std::string& out) {
    uint64_t v = static_cast<uint64_t>(delta) << 1u;
    if (delta < 0) {
        v = ~v;
    }
    while (v >= 0x20u) {
        out.push_back(static_cast<char>((0x20u | (v & 0x1fu)) + 63u));
        v >>= 5u;
    }
    out.push_back(static_cast<char>(v + 63u));
}

} // namespace

// Deliberately non-static internal C++ symbol used to verify symbol hygiene:
// MUST stay hidden from exported dynamic symbol tables.
uint32_t internal_default_search_cutoff() noexcept {
    return 500u;
}

bool validate_route_buffer_len(size_t len) noexcept {
    constexpr size_t kMaxRouteBufferBytes = static_cast<size_t>(32u) * 1024u * 1024u;
    return len > 0u && len <= kMaxRouteBufferBytes && internal_default_search_cutoff() == 500u;
}

Sha256::Sha256() noexcept
    : state_{
          0x6a09e667u,
          0xbb67ae85u,
          0x3c6ef372u,
          0xa54ff53au,
          0x510e527fu,
          0x9b05688cu,
          0x1f83d9abu,
          0x5be0cd19u,
      },
      bit_len_(0u),
      buffer_{},
      buffer_len_(0u) {}

void Sha256::transform(const uint8_t block[64]) noexcept {
    uint32_t w[64];
    for (size_t i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4u]) << 24u) |
               (static_cast<uint32_t>(block[i * 4u + 1u]) << 16u) |
               (static_cast<uint32_t>(block[i * 4u + 2u]) << 8u) |
               static_cast<uint32_t>(block[i * 4u + 3u]);
    }
    for (size_t i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    uint32_t e = state_[4];
    uint32_t f = state_[5];
    uint32_t g = state_[6];
    uint32_t h = state_[7];

    for (size_t i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::update(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len == 0u) {
        return;
    }
    size_t offset = 0;
    if (buffer_len_ > 0u) {
        const size_t take = std::min(len, size_t{64u} - buffer_len_);
        std::memcpy(buffer_ + buffer_len_, data, take);
        buffer_len_ += take;
        offset += take;
        if (buffer_len_ == 64u) {
            transform(buffer_);
            bit_len_ += 512u;
            buffer_len_ = 0u;
        }
    }
    while (offset + 64u <= len) {
        transform(data + offset);
        bit_len_ += 512u;
        offset += 64u;
    }
    if (offset < len) {
        buffer_len_ = len - offset;
        std::memcpy(buffer_, data + offset, buffer_len_);
    }
}

void Sha256::update(std::string_view text) noexcept {
    update(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::array<uint8_t, 32> Sha256::finalize() noexcept {
    const uint64_t total_bits = bit_len_ + static_cast<uint64_t>(buffer_len_) * 8u;
    buffer_[buffer_len_++] = 0x80u;
    if (buffer_len_ > 56u) {
        std::memset(buffer_ + buffer_len_, 0, 64u - buffer_len_);
        transform(buffer_);
        buffer_len_ = 0u;
    }
    std::memset(buffer_ + buffer_len_, 0, 56u - buffer_len_);
    for (int i = 0; i < 8; ++i) {
        buffer_[56u + static_cast<size_t>(i)] =
            static_cast<uint8_t>((total_bits >> (56u - static_cast<unsigned>(i) * 8u)) & 0xffu);
    }
    transform(buffer_);

    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 8; ++i) {
        out[i * 4u] = static_cast<uint8_t>((state_[i] >> 24u) & 0xffu);
        out[i * 4u + 1u] = static_cast<uint8_t>((state_[i] >> 16u) & 0xffu);
        out[i * 4u + 2u] = static_cast<uint8_t>((state_[i] >> 8u) & 0xffu);
        out[i * 4u + 3u] = static_cast<uint8_t>(state_[i] & 0xffu);
    }
    return out;
}

std::string Sha256::to_hex(const std::array<uint8_t, 32>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(64u);
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2u] = kHex[(digest[i] >> 4u) & 0xfu];
        out[i * 2u + 1u] = kHex[digest[i] & 0xfu];
    }
    return out;
}

double tile_size_deg(uint8_t level) noexcept {
    switch (level) {
        case 0u:
            return 4.0;
        case 1u:
            return 1.0;
        case 2u:
            return 0.25;
        default:
            return 0.0;
    }
}

uint32_t tile_cols_for_level(uint8_t level) noexcept {
    switch (level) {
        case 0u:
            return 90u;
        case 1u:
            return 360u;
        case 2u:
            return 1440u;
        default:
            return 0u;
    }
}

uint32_t tile_rows_for_level(uint8_t level) noexcept {
    switch (level) {
        case 0u:
            return 45u;
        case 1u:
            return 180u;
        case 2u:
            return 720u;
        default:
            return 0u;
    }
}

bool is_valid_tile_key(CanonicalTileKey key) noexcept {
    const uint32_t cols = tile_cols_for_level(key.level);
    const uint32_t rows = tile_rows_for_level(key.level);
    if (cols == 0u || rows == 0u) {
        return false;
    }
    return key.tile_index < (cols * rows);
}

bool tile_for_lat_lon(double lat, double lon, uint8_t level, CanonicalTileKey& out_key) noexcept {
    if (!std::isfinite(lat) || !std::isfinite(lon)) {
        return false;
    }
    if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
        return false;
    }
    const double sz = tile_size_deg(level);
    const uint32_t cols = tile_cols_for_level(level);
    const uint32_t rows = tile_rows_for_level(level);
    if (sz <= 0.0 || cols == 0u || rows == 0u) {
        return false;
    }

    int64_t col = static_cast<int64_t>(std::floor((lon + 180.0) / sz));
    int64_t row = static_cast<int64_t>(std::floor((lat + 90.0) / sz));
    if (col < 0) {
        col = 0;
    } else if (col >= static_cast<int64_t>(cols)) {
        col = static_cast<int64_t>(cols) - 1;
    }
    if (row < 0) {
        row = 0;
    } else if (row >= static_cast<int64_t>(rows)) {
        row = static_cast<int64_t>(rows) - 1;
    }

    out_key.level = level;
    out_key.tile_index = static_cast<uint32_t>(row) * cols + static_cast<uint32_t>(col);
    return true;
}

TileBBox tile_bbox(CanonicalTileKey key) noexcept {
    const double sz = tile_size_deg(key.level);
    const uint32_t cols = tile_cols_for_level(key.level);
    if (sz <= 0.0 || cols == 0u) {
        return TileBBox{};
    }
    const uint32_t row = key.tile_index / cols;
    const uint32_t col = key.tile_index % cols;
    const double min_lon = -180.0 + static_cast<double>(col) * sz;
    const double min_lat = -90.0 + static_cast<double>(row) * sz;
    return TileBBox{min_lat, min_lon, min_lat + sz, min_lon + sz};
}

CanonicalTileKey tile_ancestor(CanonicalTileKey key, uint8_t target_level) noexcept {
    const TileBBox box = tile_bbox(key);
    const double center_lat = (box.min_lat + box.max_lat) * 0.5;
    const double center_lon = (box.min_lon + box.max_lon) * 0.5;
    CanonicalTileKey out{};
    tile_for_lat_lon(center_lat, center_lon, target_level, out);
    return out;
}

std::string format_tile_rel_path(CanonicalTileKey key) {
    char buf[32]{};
    if (key.level == 0u || key.level == 1u) {
        std::snprintf(buf, sizeof(buf), "%u/%03u/%03u.gph",
                      static_cast<unsigned>(key.level),
                      static_cast<unsigned>(key.tile_index / 1000u),
                      static_cast<unsigned>(key.tile_index % 1000u));
    } else if (key.level == 2u) {
        std::snprintf(buf, sizeof(buf), "2/%03u/%03u/%03u.gph",
                      static_cast<unsigned>(key.tile_index / 1000000u),
                      static_cast<unsigned>((key.tile_index / 1000u) % 1000u),
                      static_cast<unsigned>(key.tile_index % 1000u));
    }
    return std::string(buf);
}

bool parse_tile_rel_path(std::string_view raw_path, CanonicalTileKey& out_key) noexcept {
    // Strip leading "./" or "/"
    while (!raw_path.empty() && (raw_path.front() == '/' || raw_path.front() == '\\')) {
        raw_path.remove_prefix(1);
    }
    while (raw_path.size() >= 2u && raw_path[0] == '.' && (raw_path[1] == '/' || raw_path[1] == '\\')) {
        raw_path.remove_prefix(2);
    }
    if (raw_path.size() < 7u ||
        std::string_view(raw_path.data() + (raw_path.size() - 4u), 4u) != ".gph") {
        return false;
    }
    const std::string_view stem(raw_path.data(), raw_path.size() - 4u);

    // Split on '/' or '\\'
    size_t pos = 0;
    size_t part_count = 0;
    std::string_view parts[4];
    while (pos <= stem.size()) {
        size_t sep = stem.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) {
            sep = stem.size();
        }
        if (sep == pos || part_count >= 4u) {
            return false;
        }
        parts[part_count++] = std::string_view(stem.data() + pos, sep - pos);
        if (sep == stem.size()) {
            break;
        }
        pos = sep + 1u;
    }
    if (part_count < 2u || parts[0].size() != 1u) {
        return false;
    }
    if (parts[0][0] < '0' || parts[0][0] > '2') {
        return false;
    }
    const uint8_t level = static_cast<uint8_t>(parts[0][0] - '0');
    uint64_t tile_id = 0;
    size_t digit_count = 0;
    for (size_t i = 1; i < part_count; ++i) {
        for (char c : parts[i]) {
            if (c < '0' || c > '9') {
                return false;
            }
            tile_id = tile_id * 10u + static_cast<uint64_t>(c - '0');
            ++digit_count;
            if (digit_count > 9u) {
                return false;
            }
        }
    }
    if (digit_count == 0u || tile_id > std::numeric_limits<uint32_t>::max()) {
        return false;
    }

    CanonicalTileKey candidate{level, static_cast<uint32_t>(tile_id)};
    if (!is_valid_tile_key(candidate)) {
        return false;
    }
    out_key = candidate;
    return true;
}

bool is_all_zero_block(const uint8_t block[kTarBlockSize]) noexcept {
    for (size_t i = 0; i < kTarBlockSize; ++i) {
        if (block[i] != 0u) {
            return false;
        }
    }
    return true;
}

ParsedTarHeader parse_ustar_header(const uint8_t block[kTarBlockSize]) {
    ParsedTarHeader out{};
    if (is_all_zero_block(block)) {
        out.is_zero_block = true;
        out.valid = true;
        return out;
    }

    // Verify POSIX ustar or GNU tar magic at bytes [257..263)
    const bool is_ustar = (std::memcmp(block + 257u, "ustar\0", 6u) == 0);
    const bool is_gnu_ustar = (std::memcmp(block + 257u, "ustar ", 6u) == 0);
    if (!is_ustar && !is_gnu_ustar) {
        out.valid = false;
        return out;
    }

    uint64_t expected_chksum = 0;
    if (!parse_octal_field(block + 148u, 8u, expected_chksum)) {
        out.valid = false;
        return out;
    }

    uint64_t computed_unsigned = 0;
    for (size_t i = 0; i < kTarBlockSize; ++i) {
        if (i >= 148u && i < 156u) {
            computed_unsigned += static_cast<uint64_t>(' ');
        } else {
            computed_unsigned += static_cast<uint64_t>(block[i]);
        }
    }
    if (computed_unsigned != expected_chksum) {
        out.valid = false;
        return out;
    }

    uint64_t file_size = 0;
    if (!parse_octal_field(block + 124u, 12u, file_size)) {
        out.valid = false;
        return out;
    }

    std::string base_name = extract_cstr_field(block, 100u);
    std::string prefix = extract_cstr_field(block + 345u, 155u);
    if (!prefix.empty()) {
        out.name = prefix + "/" + base_name;
    } else {
        out.name = std::move(base_name);
    }

    out.size = file_size;
    out.typeflag = static_cast<char>(block[156u]);
    out.is_zero_block = false;
    out.valid = !out.name.empty();
    return out;
}

bool build_ustar_header(std::string_view name, uint64_t size, uint8_t out_block[kTarBlockSize]) noexcept {
    if (name.empty() || name.size() >= 100u) {
        return false;
    }
    if (size > 077777777777ull) {
        return false;
    }

    std::memset(out_block, 0, kTarBlockSize);
    std::memcpy(out_block, name.data(), name.size());
    std::snprintf(reinterpret_cast<char*>(out_block + 100u), 8u, "%07o", 0644u);
    std::snprintf(reinterpret_cast<char*>(out_block + 108u), 8u, "%07o", 0u);
    std::snprintf(reinterpret_cast<char*>(out_block + 116u), 8u, "%07o", 0u);
    std::snprintf(reinterpret_cast<char*>(out_block + 124u), 12u, "%011llo",
                  static_cast<unsigned long long>(size));
    std::snprintf(reinterpret_cast<char*>(out_block + 136u), 12u, "%011llo", 0ull);
    std::memset(out_block + 148u, ' ', 8u);
    out_block[156u] = '0'; // REGTYPE
    std::memcpy(out_block + 257u, "ustar\0", 6u);
    out_block[263u] = '0';
    out_block[264u] = '0';

    uint32_t sum = 0;
    for (size_t i = 0; i < kTarBlockSize; ++i) {
        sum += static_cast<uint32_t>(out_block[i]);
    }
    char chk[8]{};
    std::snprintf(chk, sizeof(chk), "%06o", static_cast<unsigned>(sum));
    std::memcpy(out_block + 148u, chk, 6u);
    out_block[154u] = '\0';
    out_block[155u] = ' ';
    return true;
}

void encode_le_u64(uint64_t val, uint8_t out[8]) noexcept {
    for (size_t i = 0; i < 8u; ++i) {
        out[i] = static_cast<uint8_t>((val >> (i * 8u)) & 0xffu);
    }
}

void encode_le_u32(uint32_t val, uint8_t out[4]) noexcept {
    for (size_t i = 0; i < 4u; ++i) {
        out[i] = static_cast<uint8_t>((val >> (i * 8u)) & 0xffu);
    }
}

uint64_t decode_le_u64(const uint8_t in[8]) noexcept {
    uint64_t val = 0;
    for (size_t i = 0; i < 8u; ++i) {
        val |= static_cast<uint64_t>(in[i]) << (i * 8u);
    }
    return val;
}

uint32_t decode_le_u32(const uint8_t in[4]) noexcept {
    uint32_t val = 0;
    for (size_t i = 0; i < 4u; ++i) {
        val |= static_cast<uint32_t>(in[i]) << (i * 8u);
    }
    return val;
}

double haversine_m(double lat1, double lon1, double lat2, double lon2) noexcept {
    const double dlat = (lat2 - lat1) * (kPi / 180.0);
    const double dlon = (lon2 - lon1) * (kPi / 180.0);
    const double rlat1 = lat1 * (kPi / 180.0);
    const double rlat2 = lat2 * (kPi / 180.0);
    const double sin_dlat = std::sin(dlat * 0.5);
    const double sin_dlon = std::sin(dlon * 0.5);
    const double a = sin_dlat * sin_dlat + std::cos(rlat1) * std::cos(rlat2) * sin_dlon * sin_dlon;
    const double clamped = std::min(1.0, std::max(0.0, a));
    const double c = 2.0 * std::atan2(std::sqrt(clamped), std::sqrt(1.0 - clamped));
    return kEarthRadiusM * c;
}

std::string encode_polyline6(const std::vector<tv_route_coord_t>& points) {
    std::string out;
    out.reserve(points.size() * 8u);
    int64_t last_lat = 0;
    int64_t last_lon = 0;
    for (const auto& pt : points) {
        const auto cur_lat = static_cast<int64_t>(std::llround(pt.lat * 1e6));
        const auto cur_lon = static_cast<int64_t>(std::llround(pt.lon * 1e6));
        encode_signed_polyline_value(cur_lat - last_lat, out);
        encode_signed_polyline_value(cur_lon - last_lon, out);
        last_lat = cur_lat;
        last_lon = cur_lon;
    }
    return out;
}

} // namespace traverse::route::detail

extern "C" {

TV_ROUTE_API uint32_t tv_route_abi_version(void) {
    return TV_ROUTE_CORE_ABI_VERSION;
}

TV_ROUTE_API tv_route_status_t tv_route_buffer_alloc(size_t len, tv_route_buffer_t* out_buf) {
    if (out_buf == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    out_buf->data = nullptr;
    out_buf->len = 0u;

    if (!traverse::route::detail::validate_route_buffer_len(len)) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }

    auto* raw = static_cast<uint8_t*>(std::calloc(len, sizeof(uint8_t)));
    if (raw == nullptr) {
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    }

    out_buf->data = raw;
    out_buf->len = len;
    return TV_ROUTE_OK;
}

TV_ROUTE_API void tv_route_buffer_free(tv_route_buffer_t* buf) {
    if (buf == nullptr) {
        return;
    }
    if (buf->data != nullptr) {
        std::free(buf->data);
        buf->data = nullptr;
    }
    buf->len = 0u;
}

TV_ROUTE_API tv_route_status_t tv_route_tile_id_for_lat_lon(
    double lat,
    double lon,
    uint8_t level,
    uint32_t* out_tile_index,
    uint32_t* out_packed_graph_id
) {
    if (out_tile_index == nullptr && out_packed_graph_id == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    traverse::route::detail::CanonicalTileKey key{};
    if (!traverse::route::detail::tile_for_lat_lon(lat, lon, level, key)) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    if (out_tile_index != nullptr) {
        *out_tile_index = key.tile_index;
    }
    if (out_packed_graph_id != nullptr) {
        *out_packed_graph_id = key.packed_graph_id();
    }
    return TV_ROUTE_OK;
}

} // extern "C"
