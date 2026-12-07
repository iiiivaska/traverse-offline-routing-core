#include "route_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace traverse::route::detail {

namespace {

constexpr size_t kMaxJsonDepth = 32u;

struct JsonValue;
using JsonArray = std::vector<JsonValue>;
using JsonObject = std::map<std::string, JsonValue, std::less<>>;

struct JsonValue {
    std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject> data = nullptr;

    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<JsonObject>(data); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<JsonArray>(data); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool is_number() const noexcept { return std::holds_alternative<double>(data); }

    [[nodiscard]] const JsonObject* as_object() const noexcept { return std::get_if<JsonObject>(&data); }
    [[nodiscard]] const JsonArray* as_array() const noexcept { return std::get_if<JsonArray>(&data); }
    [[nodiscard]] const std::string* as_string() const noexcept { return std::get_if<std::string>(&data); }
    [[nodiscard]] const double* as_number() const noexcept { return std::get_if<double>(&data); }

    [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept {
        const auto* obj = as_object();
        if (obj == nullptr) {
            return nullptr;
        }
        auto it = obj->find(key);
        return it == obj->end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view input) noexcept : input_(input) {}

    bool parse(JsonValue& out) {
        skip_ws();
        if (!parse_value(out, 0u)) {
            return false;
        }
        skip_ws();
        return pos_ == input_.size();
    }

private:
    void skip_ws() noexcept {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(JsonValue& out, size_t depth) {
        if (depth > kMaxJsonDepth || pos_ >= input_.size()) {
            return false;
        }
        skip_ws();
        if (pos_ >= input_.size()) {
            return false;
        }
        const char c = input_[pos_];
        if (c == '{') {
            return parse_object(out, depth + 1u);
        }
        if (c == '[') {
            return parse_array(out, depth + 1u);
        }
        if (c == '"') {
            std::string s;
            if (!parse_string(s)) {
                return false;
            }
            out.data = std::move(s);
            return true;
        }
        if (c == 't' && input_.substr(pos_, 4u) == "true") {
            pos_ += 4u;
            out.data = true;
            return true;
        }
        if (c == 'f' && input_.substr(pos_, 5u) == "false") {
            pos_ += 5u;
            out.data = false;
            return true;
        }
        if (c == 'n' && input_.substr(pos_, 4u) == "null") {
            pos_ += 4u;
            out.data = nullptr;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            double num = 0.0;
            if (!parse_number(num)) {
                return false;
            }
            out.data = num;
            return true;
        }
        return false;
    }

    bool parse_object(JsonValue& out, size_t depth) {
        ++pos_; // '{'
        JsonObject obj;
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            out.data = std::move(obj);
            return true;
        }
        while (pos_ < input_.size()) {
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return false;
            }
            std::string key;
            if (!parse_string(key)) {
                return false;
            }
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
                return false;
            }
            ++pos_;
            JsonValue val;
            if (!parse_value(val, depth)) {
                return false;
            }
            obj.insert_or_assign(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= input_.size()) {
                return false;
            }
            if (input_[pos_] == '}') {
                ++pos_;
                out.data = std::move(obj);
                return true;
            }
            if (input_[pos_] != ',') {
                return false;
            }
            ++pos_;
        }
        return false;
    }

    bool parse_array(JsonValue& out, size_t depth) {
        ++pos_; // '['
        JsonArray arr;
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == ']') {
            ++pos_;
            out.data = std::move(arr);
            return true;
        }
        while (pos_ < input_.size()) {
            JsonValue elem;
            if (!parse_value(elem, depth)) {
                return false;
            }
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= input_.size()) {
                return false;
            }
            if (input_[pos_] == ']') {
                ++pos_;
                out.data = std::move(arr);
                return true;
            }
            if (input_[pos_] != ',') {
                return false;
            }
            ++pos_;
        }
        return false;
    }

    static bool parse_hex4(std::string_view hex, uint32_t& out) noexcept {
        if (hex.size() != 4u) {
            return false;
        }
        uint32_t v = 0u;
        for (char c : hex) {
            v <<= 4u;
            if (c >= '0' && c <= '9') {
                v |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = v;
        return true;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7ffu) {
            out.push_back(static_cast<char>(0xc0u | ((cp >> 6u) & 0x1fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
        } else {
            out.push_back(static_cast<char>(0xe0u | ((cp >> 12u) & 0x0fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
        }
    }

    bool parse_string(std::string& out) {
        ++pos_; // '"'
        out.clear();
        while (pos_ < input_.size()) {
            const char c = input_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                return false;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= input_.size()) {
                return false;
            }
            const char esc = input_[pos_++];
            switch (esc) {
                case '"':
                case '\\':
                case '/':
                    out.push_back(esc);
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    if (input_.size() - pos_ < 4u) {
                        return false;
                    }
                    uint32_t cp = 0u;
                    if (!parse_hex4(input_.substr(pos_, 4u), cp)) {
                        return false;
                    }
                    pos_ += 4u;
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool parse_number(double& out) noexcept {
        const size_t start = pos_;
        bool neg = false;
        if (pos_ < input_.size() && input_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
            return false;
        }
        double mantissa = 0.0;
        if (input_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                mantissa = mantissa * 10.0 + static_cast<double>(input_[pos_] - '0');
                ++pos_;
            }
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return false;
            }
            double scale = 0.1;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                mantissa += static_cast<double>(input_[pos_] - '0') * scale;
                scale *= 0.1;
                ++pos_;
            }
        }
        int exp_val = 0;
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            bool exp_neg = false;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                exp_neg = (input_[pos_] == '-');
                ++pos_;
            }
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return false;
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                if (exp_val < 1000) {
                    exp_val = exp_val * 10 + (input_[pos_] - '0');
                }
                ++pos_;
            }
            if (exp_neg) {
                exp_val = -exp_val;
            }
        }
        if (pos_ == start) {
            return false;
        }
        double val = (exp_val == 0) ? mantissa : mantissa * std::pow(10.0, static_cast<double>(exp_val));
        if (neg) {
            val = -val;
        }
        if (!std::isfinite(val)) {
            return false;
        }
        out = val;
        return true;
    }

    std::string_view input_;
    size_t pos_ = 0u;
};

bool decode_signed_polyline_value(std::string_view encoded, size_t& pos, int64_t& out_delta) noexcept {
    uint64_t result = 0u;
    unsigned shift = 0u;
    while (pos < encoded.size()) {
        const int raw = static_cast<unsigned char>(encoded[pos++]) - 63;
        if (raw < 0) {
            return false;
        }
        const uint64_t byte_val = static_cast<uint64_t>(raw);
        if (shift >= 60u) {
            return false;
        }
        result |= (byte_val & 0x1fu) << shift;
        shift += 5u;
        if ((byte_val & 0x20u) == 0u) {
            const int64_t signed_val =
                (result & 1u) != 0u ? -static_cast<int64_t>((result >> 1u) + 1u)
                                    : static_cast<int64_t>(result >> 1u);
            out_delta = signed_val;
            return true;
        }
    }
    return false;
}

double unit_length_to_meters(const JsonValue& container) noexcept {
    if (const auto* u = container.find("units")) {
        if (const auto* s = u->as_string()) {
            if (*s == "miles" || *s == "mi") {
                return 1609.344;
            }
        }
    }
    return 1000.0; // Valhalla defaults to kilometers
}

std::string escape_json_string(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8u);
    for (unsigned char c : input) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20u) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // namespace

std::string build_valhalla_config_json(std::string_view tiles_tar_path) {
    const std::string escaped_tar = escape_json_string(tiles_tar_path);
    std::string cfg;
    cfg.reserve(2600u);
    cfg += "{";
    cfg += "\"additional_data\":{\"elevation\":\"\"},";
    cfg += "\"mjolnir\":{";
    cfg += "\"tile_extract\":\"" + escaped_tar + "\",";
    cfg += "\"tile_dir\":\"\",";
    cfg += "\"traffic_extract\":\"\",";
    cfg += "\"admin\":\"\",";
    cfg += "\"timezone\":\"\",";
    cfg += "\"landmarks\":\"\",";
    cfg += "\"use_lru_mem_cache\":false,";
    cfg += "\"lru_mem_cache_hard_control\":false,";
    cfg += "\"max_cache_size\":67108864,";
    cfg += "\"logging\":{\"type\":\"\"}";
    cfg += "},";
    cfg += "\"loki\":{";
    cfg += "\"actions\":[\"locate\",\"route\",\"trace_attributes\"],";
    cfg += "\"use_connectivity\":true,";
    cfg += "\"logging\":{\"type\":\"\"},";
    cfg += "\"service_defaults\":{";
    cfg += "\"minimum_reachability\":50,";
    cfg += "\"radius\":0,";
    cfg += "\"search_cutoff\":500,";
    cfg += "\"node_snap_tolerance\":5,";
    cfg += "\"street_side_tolerance\":5,";
    cfg += "\"street_side_max_distance\":1000,";
    cfg += "\"heading_tolerance\":60,";
    cfg += "\"mvt_min_zoom_road_class\":[7,7,8,11,11,12,13,14],";
    cfg += "\"mvt_cache_dir\":\"\",";
    cfg += "\"mvt_cache_min_zoom\":11,";
    cfg += "\"mvt_max_age\":\"1800\"";
    cfg += "}";
    cfg += "},";
    cfg += "\"thor\":{";
    cfg += "\"logging\":{\"type\":\"\"},";
    cfg += "\"source_to_target_algorithm\":\"select_optimal\",";
    cfg += "\"clear_reserved_memory\":false,";
    cfg += "\"extended_search\":false,";
    cfg += "\"max_reserved_labels_count_astar\":2000000,";
    cfg += "\"max_reserved_labels_count_bidir_astar\":1000000,";
    cfg += "\"max_reserved_labels_count_dijkstras\":4000000,";
    cfg += "\"max_reserved_labels_count_bidir_dijkstras\":2000000,";
    cfg += "\"costmatrix\":{\"allow_second_pass\":false}";
    cfg += "},";
    cfg += "\"odin\":{";
    cfg += "\"logging\":{\"type\":\"\"},";
    cfg += "\"markup_formatter\":{\"markup_enabled\":false}";
    cfg += "},";
    cfg += "\"meili\":{";
    cfg += "\"mode\":\"bicycle\",";
    cfg += "\"customizable\":[\"mode\",\"search_radius\",\"turn_penalty_factor\","
           "\"gps_accuracy\",\"interpolation_distance\",\"sigma_z\",\"beta\","
           "\"max_route_distance_factor\",\"max_route_time_factor\"],";
    cfg += "\"verbose\":false,";
    cfg += "\"default\":{";
    cfg += "\"sigma_z\":4.07,";
    cfg += "\"gps_accuracy\":5.0,";
    cfg += "\"beta\":3,";
    cfg += "\"max_route_distance_factor\":5,";
    cfg += "\"max_route_time_factor\":5,";
    cfg += "\"max_search_radius\":500,";
    cfg += "\"breakage_distance\":2000,";
    cfg += "\"interpolation_distance\":10,";
    cfg += "\"search_radius\":50,";
    cfg += "\"geometry\":false,";
    cfg += "\"route\":true,";
    cfg += "\"turn_penalty_factor\":0";
    cfg += "},";
    cfg += "\"bicycle\":{\"turn_penalty_factor\":140}";
    cfg += "},";
    cfg += "\"service_limits\":{";
    cfg += "\"auto\":{\"max_distance\":5000000,\"max_locations\":20,"
           "\"max_matrix_distance\":400000,\"max_matrix_location_pairs\":2500},";
    cfg += "\"bicycle\":{\"max_distance\":500000,\"max_locations\":50,"
           "\"max_matrix_distance\":200000,\"max_matrix_location_pairs\":2500},";
    cfg += "\"pedestrian\":{\"max_distance\":250000,\"max_locations\":50,"
           "\"max_matrix_distance\":200000,\"max_matrix_location_pairs\":2500,"
           "\"min_multimodal_walking_distance\":1,\"max_multimodal_walking_distance\":10000,"
           "\"min_transit_walking_distance\":1,\"max_transit_walking_distance\":10000},";
    cfg += "\"isochrone\":{\"max_contours\":4,\"max_time_contour\":120,"
           "\"max_distance\":25000,\"max_locations\":1,\"max_distance_contour\":200},";
    cfg += "\"trace\":{\"max_distance\":200000,\"max_gps_accuracy\":100,"
           "\"max_search_radius\":500,\"max_shape\":16000,"
           "\"max_alternates\":3,\"max_alternates_shape\":100},";
    cfg += "\"centroid\":{\"max_distance\":200000,\"max_locations\":5},";
    cfg += "\"skadi\":{\"max_shape\":750000,\"min_resample\":10},";
    cfg += "\"status\":{\"allow_verbose\":false},";
    cfg += "\"max_alternates\":2,";
    cfg += "\"max_exclude_locations\":50,";
    cfg += "\"max_exclude_polygons_length\":10000,";
    cfg += "\"max_exclude_polygons_vertices\":100,";
    cfg += "\"max_radius\":500,";
    cfg += "\"max_reachability\":100,";
    cfg += "\"max_timedep_distance\":500000,";
    cfg += "\"max_timedep_distance_matrix\":0,";
    cfg += "\"max_distance_disable_hierarchy_culling\":0,";
    cfg += "\"allow_hard_exclusions\":false";
    cfg += "}";
    cfg += "}";
    return cfg;
}

std::string build_valhalla_locate_request_json(double lat, double lon, double cutoff_m) {
    const auto cutoff_u = static_cast<unsigned int>(std::max<long>(1L, std::lround(cutoff_m)));
    char req_buf[256]{};
    std::snprintf(
        req_buf,
        sizeof(req_buf),
        "{\"locations\":[{\"lat\":%.6f,\"lon\":%.6f,\"search_cutoff\":%u}],"
        "\"costing\":\"bicycle\",\"costing_options\":{\"bicycle\":{\"steps_factor\":50.0}}}",
        lat,
        lon,
        cutoff_u);
    return std::string(req_buf);
}

std::string build_valhalla_route_request_json(
    const std::vector<tv_route_coord_t>& waypoints,
    double cutoff_m,
    double steps_factor
) {
    const auto cutoff_u = static_cast<unsigned int>(std::max<long>(1L, std::lround(cutoff_m)));
    std::string req_json = "{\"locations\":[";
    for (size_t i = 0; i < waypoints.size(); ++i) {
        if (i > 0u) {
            req_json += ",";
        }
        char loc_buf[128]{};
        std::snprintf(
            loc_buf,
            sizeof(loc_buf),
            "{\"lat\":%.6f,\"lon\":%.6f,\"search_cutoff\":%u}",
            waypoints[i].lat,
            waypoints[i].lon,
            cutoff_u);
        req_json += loc_buf;
    }
    char tail_buf[128]{};
    std::snprintf(
        tail_buf,
        sizeof(tail_buf),
        "],\"costing\":\"bicycle\",\"units\":\"kilometers\","
        "\"costing_options\":{\"bicycle\":{\"steps_factor\":%.2f}}}",
        steps_factor);
    req_json += tail_buf;
    return req_json;
}

std::string build_valhalla_trace_request_json(
    const std::vector<tv_route_coord_t>& shape,
    double cutoff_m
) {
    std::string req_json = "{\"shape\":[";
    for (size_t i = 0; i < shape.size(); ++i) {
        if (i > 0u) {
            req_json += ",";
        }
        char coord_buf[96]{};
        std::snprintf(coord_buf, sizeof(coord_buf), "{\"lat\":%.6f,\"lon\":%.6f}",
                      shape[i].lat, shape[i].lon);
        req_json += coord_buf;
    }
    char tail_buf[192]{};
    std::snprintf(
        tail_buf,
        sizeof(tail_buf),
        "],\"costing\":\"bicycle\",\"shape_match\":\"map_snap\",\"units\":\"kilometers\","
        "\"trace_options\":{\"search_radius\":%.1f},"
        "\"costing_options\":{\"bicycle\":{\"steps_factor\":50.0}}}",
        cutoff_m);
    req_json += tail_buf;
    return req_json;
}

bool decode_polyline6(std::string_view encoded, std::vector<tv_route_coord_t>& out_points) {
    out_points.clear();
    if (encoded.empty()) {
        return false;
    }
    size_t pos = 0u;
    int64_t lat = 0;
    int64_t lon = 0;
    while (pos < encoded.size()) {
        int64_t dlat = 0;
        int64_t dlon = 0;
        if (!decode_signed_polyline_value(encoded, pos, dlat) ||
            !decode_signed_polyline_value(encoded, pos, dlon)) {
            out_points.clear();
            return false;
        }
        lat += dlat;
        lon += dlon;
        const double lat_deg = static_cast<double>(lat) * 1e-6;
        const double lon_deg = static_cast<double>(lon) * 1e-6;
        if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg) ||
            lat_deg < -90.0 || lat_deg > 90.0 || lon_deg < -180.0 || lon_deg > 180.0) {
            out_points.clear();
            return false;
        }
        out_points.push_back(tv_route_coord_t{lat_deg, lon_deg});
    }
    return !out_points.empty();
}

tv_route_status_t parse_valhalla_route_json(
    std::string_view json,
    const std::vector<tv_route_coord_t>& req_waypoints,
    tv_route_response_t* out_resp
) {
    if (out_resp == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    std::memset(out_resp, 0, sizeof(*out_resp));

    JsonValue root;
    JsonParser parser(json);
    if (!parser.parse(root)) {
        return TV_ROUTE_ERR_INTERNAL;
    }

    const JsonValue* trip = root.find("trip");
    if (trip == nullptr || !trip->is_object()) {
        return TV_ROUTE_ERR_NO_PATH;
    }
    const JsonValue* summary = trip->find("summary");
    const JsonValue* legs_val = trip->find("legs");
    if (summary == nullptr || !summary->is_object() || legs_val == nullptr || !legs_val->is_array()) {
        return TV_ROUTE_ERR_NO_PATH;
    }
    const auto* legs = legs_val->as_array();
    if (legs == nullptr || legs->empty()) {
        return TV_ROUTE_ERR_NO_PATH;
    }

    const double* len_num = summary->find("length") != nullptr ? summary->find("length")->as_number() : nullptr;
    const double* time_num = summary->find("time") != nullptr ? summary->find("time")->as_number() : nullptr;
    if (len_num == nullptr || time_num == nullptr || *len_num < 0.0 || *time_num < 0.0) {
        return TV_ROUTE_ERR_INTERNAL;
    }

    std::vector<tv_route_coord_t> merged_geom;
    std::string single_leg_poly;
    double max_snap_m = 0.0;
    for (size_t i = 0; i < legs->size(); ++i) {
        const JsonValue* shape_val = (*legs)[i].find("shape");
        const std::string* shape_str = shape_val != nullptr ? shape_val->as_string() : nullptr;
        if (shape_str == nullptr || shape_str->empty()) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        if (legs->size() == 1u) {
            single_leg_poly = *shape_str;
        }
        std::vector<tv_route_coord_t> leg_pts;
        if (!decode_polyline6(*shape_str, leg_pts)) {
            return TV_ROUTE_ERR_INTERNAL;
        }
        if (i < req_waypoints.size()) {
            max_snap_m = std::max(
                max_snap_m,
                haversine_m(req_waypoints[i].lat, req_waypoints[i].lon,
                            leg_pts.front().lat, leg_pts.front().lon));
        }
        if (i + 1u < req_waypoints.size()) {
            max_snap_m = std::max(
                max_snap_m,
                haversine_m(req_waypoints[i + 1u].lat, req_waypoints[i + 1u].lon,
                            leg_pts.back().lat, leg_pts.back().lon));
        }
        for (size_t j = 0; j < leg_pts.size(); ++j) {
            if (!merged_geom.empty() && j == 0u &&
                haversine_m(merged_geom.back().lat, merged_geom.back().lon, leg_pts[0].lat, leg_pts[0].lon) < 0.1) {
                continue;
            }
            merged_geom.push_back(leg_pts[j]);
        }
    }
    if (merged_geom.empty()) {
        return TV_ROUTE_ERR_NO_PATH;
    }

    std::unordered_set<uint32_t> touched_tiles;
    for (const auto& pt : merged_geom) {
        CanonicalTileKey k{};
        if (tile_for_lat_lon(pt.lat, pt.lon, 2u, k)) {
            touched_tiles.insert(k.packed_graph_id());
        }
    }

    const std::string final_poly =
        (legs->size() == 1u && !single_leg_poly.empty()) ? single_leg_poly : encode_polyline6(merged_geom);

    auto* pts_copy =
        static_cast<tv_route_coord_t*>(std::calloc(merged_geom.size(), sizeof(tv_route_coord_t)));
    auto* poly_copy = static_cast<char*>(std::calloc(final_poly.size() + 1u, sizeof(char)));
    if (pts_copy == nullptr || poly_copy == nullptr) {
        std::free(pts_copy);
        std::free(poly_copy);
        return TV_ROUTE_ERR_OUT_OF_MEMORY;
    }
    std::memcpy(pts_copy, merged_geom.data(), merged_geom.size() * sizeof(tv_route_coord_t));
    std::memcpy(poly_copy, final_poly.c_str(), final_poly.size() + 1u);

    const double scale = unit_length_to_meters(*trip);
    out_resp->distance_m = (*len_num) * scale;
    out_resp->duration_s = *time_num;
    out_resp->max_snap_distance_m = max_snap_m;
    out_resp->tiles_traversed = static_cast<uint32_t>(touched_tiles.size());
    out_resp->point_count = static_cast<uint32_t>(merged_geom.size());
    out_resp->geometry_points = pts_copy;
    out_resp->polyline6 = poly_copy;
    return TV_ROUTE_OK;
}

tv_route_status_t parse_valhalla_locate_json(
    std::string_view json,
    double query_lat,
    double query_lon,
    double cutoff_m,
    uint32_t (*tile_size_lookup)(uint32_t packed_tile_id, void* ctx),
    void* lookup_ctx,
    tv_route_locate_result_t* out_loc
) {
    if (out_loc == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    std::memset(out_loc, 0, sizeof(*out_loc));

    JsonValue root;
    JsonParser parser(json);
    if (!parser.parse(root) || !root.is_array()) {
        return TV_ROUTE_ERR_INTERNAL;
    }
    const auto* arr = root.as_array();
    if (arr == nullptr || arr->empty()) {
        return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
    }
    const JsonValue* edges_val = (*arr)[0].find("edges");
    const auto* edges = edges_val != nullptr ? edges_val->as_array() : nullptr;
    if (edges == nullptr || edges->empty()) {
        return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
    }

    bool found = false;
    double best_dist = std::numeric_limits<double>::infinity();
    tv_route_locate_result_t best{};

    for (const auto& edge : *edges) {
        const JsonValue* lat_v = edge.find("correlated_lat");
        const JsonValue* lon_v = edge.find("correlated_lon");
        const double* slat = lat_v != nullptr ? lat_v->as_number() : nullptr;
        const double* slon = lon_v != nullptr ? lon_v->as_number() : nullptr;
        if (slat == nullptr || slon == nullptr) {
            continue;
        }
        const double d = haversine_m(query_lat, query_lon, *slat, *slon);
        if (d > cutoff_m) {
            continue;
        }

        CanonicalTileKey key{};
        bool has_key = false;
        if (const JsonValue* eid = edge.find("edge_id")) {
            const double* lvl_n = eid->find("level") != nullptr ? eid->find("level")->as_number() : nullptr;
            const double* tid_n = eid->find("tile_id") != nullptr ? eid->find("tile_id")->as_number() : nullptr;
            if (lvl_n != nullptr && tid_n != nullptr && *lvl_n >= 0.0 && *lvl_n <= 2.0 && *tid_n >= 0.0) {
                CanonicalTileKey cand{static_cast<uint8_t>(*lvl_n), static_cast<uint32_t>(*tid_n)};
                if (is_valid_tile_key(cand)) {
                    key = cand;
                    has_key = true;
                }
            }
        }
        if (!has_key && !tile_for_lat_lon(*slat, *slon, 2u, key)) {
            continue;
        }

        if (d < best_dist) {
            best_dist = d;
            best.snapped = tv_route_coord_t{*slat, *slon};
            best.snap_distance_m = d;
            best.packed_tile_id = key.packed_graph_id();
            best.tile_level = key.level;
            best.tile_index = key.tile_index;
            best.tile_byte_size =
                (tile_size_lookup != nullptr) ? tile_size_lookup(best.packed_tile_id, lookup_ctx) : 0u;
            found = true;
        }
    }

    if (!found) {
        return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
    }
    *out_loc = best;
    return TV_ROUTE_OK;
}

tv_route_status_t parse_valhalla_trace_json(
    std::string_view json,
    tv_route_trace_result_t* out_res
) {
    if (out_res == nullptr) {
        return TV_ROUTE_ERR_INVALID_ARG;
    }
    std::memset(out_res, 0, sizeof(*out_res));

    JsonValue root;
    JsonParser parser(json);
    if (!parser.parse(root) || !root.is_object()) {
        return TV_ROUTE_ERR_INTERNAL;
    }

    std::vector<tv_route_coord_t> matched_pts;
    if (const JsonValue* mp_val = root.find("matched_points")) {
        if (const auto* mp_arr = mp_val->as_array()) {
            for (const auto& item : *mp_arr) {
                const JsonValue* type_v = item.find("type");
                if (type_v != nullptr && type_v->as_string() != nullptr &&
                    *type_v->as_string() == "unmatched") {
                    return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
                }
                const double* lat_n = item.find("lat") != nullptr ? item.find("lat")->as_number() : nullptr;
                const double* lon_n = item.find("lon") != nullptr ? item.find("lon")->as_number() : nullptr;
                if (lat_n != nullptr && lon_n != nullptr) {
                    matched_pts.push_back(tv_route_coord_t{*lat_n, *lon_n});
                }
            }
        }
    }
    if (matched_pts.empty()) {
        if (const JsonValue* shape_v = root.find("shape")) {
            if (const auto* shape_s = shape_v->as_string()) {
                (void)decode_polyline6(*shape_s, matched_pts);
            }
        }
    }
    if (matched_pts.empty()) {
        return TV_ROUTE_ERR_NO_SUITABLE_EDGES;
    }

    std::set<uint32_t> distinct_tiles;
    for (const auto& pt : matched_pts) {
        CanonicalTileKey key{};
        if (tile_for_lat_lon(pt.lat, pt.lon, 2u, key)) {
            distinct_tiles.insert(key.packed_graph_id());
        }
    }

    double matched_dist_m = 0.0;
    bool has_edge_len = false;
    if (const JsonValue* edges_v = root.find("edges")) {
        if (const auto* edges = edges_v->as_array()) {
            const double scale = unit_length_to_meters(root);
            for (const auto& edge : *edges) {
                const double* len_n =
                    edge.find("length") != nullptr ? edge.find("length")->as_number() : nullptr;
                if (len_n != nullptr && *len_n >= 0.0) {
                    matched_dist_m += (*len_n) * scale;
                    has_edge_len = true;
                }
            }
        }
    }
    if (!has_edge_len) {
        for (size_t i = 0; i + 1u < matched_pts.size(); ++i) {
            matched_dist_m += haversine_m(matched_pts[i].lat, matched_pts[i].lon,
                                          matched_pts[i + 1u].lat, matched_pts[i + 1u].lon);
        }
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

    out_res->matched_distance_m = matched_dist_m;
    out_res->matched_point_count = static_cast<uint32_t>(matched_pts.size());
    out_res->tiles_touched = static_cast<uint32_t>(distinct_tiles.size());
    out_res->tile_ids = ids_copy;
    return TV_ROUTE_OK;
}

} // namespace traverse::route::detail
