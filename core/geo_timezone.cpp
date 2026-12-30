#include "geo_timezone.hpp"

#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>

namespace filededup {

namespace {

bool read_double_strict(const std::string& text, std::size_t& pos, double& value) {
    if (pos >= text.size()) return false;
    const char* begin = text.c_str() + pos;
    char* end = nullptr;
    value = std::strtod(begin, &end);
    if (end == begin) return false;
    pos += static_cast<std::size_t>(end - begin);
    return std::isfinite(value);
}

std::string lower_copy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains_ci(const std::string& haystack, const std::string& needle) {
    return lower_copy(haystack).find(lower_copy(needle)) != std::string::npos;
}

// --- TZif parsing ---------------------------------------------------------

struct TtInfo {
    int64_t gmtoff = 0;
    bool isdst = false;
};

struct TzifData {
    std::vector<int64_t> transitions;
    std::vector<int> type_indexes;
    std::vector<TtInfo> types;
};

uint32_t read_be32(const unsigned char*& p, const unsigned char* end) {
    if (end - p < 4) return 0;
    const uint32_t v = (static_cast<uint32_t>(p[0]) << 24) |
                       (static_cast<uint32_t>(p[1]) << 16) |
                       (static_cast<uint32_t>(p[2]) << 8) | p[3];
    p += 4;
    return v;
}

int32_t read_be32s(const unsigned char*& p, const unsigned char* end) {
    return static_cast<int32_t>(read_be32(p, end));
}

int64_t read_be64(const unsigned char*& p, const unsigned char* end) {
    if (end - p < 8) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    p += 8;
    return static_cast<int64_t>(v);
}

// Reads one TZif header at p (advancing past it); returns version byte.
int read_tzif_header(const unsigned char*& p, const unsigned char* end,
                     uint32_t counts[6]) {
    if (end - p < 44) return -1;
    if (std::memcmp(p, "TZif", 4) != 0) return -1;
    const int version = p[4];
    p += 20;  // magic + version + reserved
    for (int i = 0; i < 6; ++i) counts[i] = read_be32(p, end);
    return version;
}

const unsigned char* skip_block(const unsigned char* p, const unsigned char* end,
                                const uint32_t counts[6], bool v2) {
    const std::size_t tsize = v2 ? 8 : 4;
    const std::size_t need = counts[3] * tsize + counts[3] + counts[4] * 6 +
                             counts[5] + counts[2] * (tsize + 4) + counts[1] + counts[0];
    if (static_cast<std::size_t>(end - p) < need) return end;
    return p + need;
}

std::optional<TzifData> parse_tzif(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::nullopt;
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(ifs)),
                                     std::istreambuf_iterator<char>());
    if (bytes.size() < 44) return std::nullopt;
    const unsigned char* p = bytes.data();
    const unsigned char* end = p + bytes.size();
    uint32_t counts[6] = {};
    const int version = read_tzif_header(p, end, counts);
    if (version < 0) return std::nullopt;
    if (version > 0) {
        p = skip_block(p, end, counts, false);
        if (read_tzif_header(p, end, counts) < 0) return std::nullopt;
    }
    TzifData data;
    data.transitions.reserve(counts[3]);
    for (uint32_t i = 0; i < counts[3]; ++i) data.transitions.push_back(read_be64(p, end));
    data.type_indexes.reserve(counts[3]);
    for (uint32_t i = 0; i < counts[3] && p < end; ++i) data.type_indexes.push_back(*p++);
    data.types.reserve(counts[4]);
    for (uint32_t i = 0; i < counts[4]; ++i) {
        TtInfo t;
        t.gmtoff = read_be32s(p, end);
        if (p >= end) return std::nullopt;
        t.isdst = *p++ != 0;
        if (p >= end) return std::nullopt;
        ++p;  // abbreviation index (unused)
        data.types.push_back(t);
    }
    if (data.types.empty()) return std::nullopt;
    return data;
}

int64_t offset_at(const TzifData& tz, int64_t epoch) {
    if (tz.transitions.empty() || tz.type_indexes.empty()) {
        return tz.types.front().gmtoff;
    }
    if (epoch < tz.transitions.front()) {
        for (const auto& t : tz.types) {
            if (!t.isdst) return t.gmtoff;
        }
        return tz.types.front().gmtoff;
    }
    const auto it = std::upper_bound(tz.transitions.begin(), tz.transitions.end(), epoch);
    const std::size_t idx = static_cast<std::size_t>(it - tz.transitions.begin()) - 1;
    const int type_idx = tz.type_indexes[idx];
    if (type_idx < 0 || static_cast<std::size_t>(type_idx) >= tz.types.size()) {
        return tz.types.front().gmtoff;
    }
    return tz.types[static_cast<std::size_t>(type_idx)].gmtoff;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Hinnant's algorithm).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

std::filesystem::path zone_file_path(const std::string& zone) {
    if (zone.empty() || zone.front() == '/' || zone.find("..") != std::string::npos) {
        return {};
    }
    for (char c : zone) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '-' || c == '+';
        if (!ok) return {};
    }
    const char* env = std::getenv("FILEDEDUP_TZDIR");
    const std::filesystem::path base =
        (env != nullptr && *env != '\0') ? std::filesystem::path(env)
                                        : std::filesystem::path("/usr/share/zoneinfo");
    return base / zone;
}

bool point_in_ring(double lon, double lat,
                   const std::vector<std::pair<double, double>>& ring) {
    bool inside = false;
    const std::size_t n = ring.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = ring[i].first, yi = ring[i].second;
        const double xj = ring[j].first, yj = ring[j].second;
        const bool crosses = ((yi > lat) != (yj > lat)) &&
                             (lon < (xj - xi) * (lat - yi) / (yj - yi) + xi);
        if (crosses) inside = !inside;
    }
    return inside;
}

int64_t cell_key(int lat_cell, int lon_cell) {
    return (static_cast<int64_t>(lat_cell + 512) << 32) |
           static_cast<uint32_t>(lon_cell + 512);
}

}  // namespace

std::string format_tz_suffix(const GeoUtcOffset& offset) {
    char buf[24];
    if (offset.minutes == 0) {
        std::snprintf(buf, sizeof(buf), "_%c%d", offset.positive ? 'P' : 'N', offset.hours);
    } else {
        std::snprintf(buf, sizeof(buf), "_%c%d-%02d", offset.positive ? 'P' : 'N',
                      offset.hours, offset.minutes);
    }
    return buf;
}

std::string format_utc_offset(const GeoUtcOffset& offset) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%c%02d:%02d", offset.positive ? '+' : '-',
                  offset.hours, offset.minutes);
    return buf;
}

bool valid_geo_coordinates(double latitude, double longitude) {
    if (!std::isfinite(latitude) || !std::isfinite(longitude)) return false;
    if (latitude == 0.0 && longitude == 0.0) return false;  // Null Island sentinel
    return latitude >= -90.0 && latitude <= 90.0 && longitude >= -180.0 && longitude <= 180.0;
}

std::optional<GeoCoordinates> parse_iso6709(const std::string& text) {
    std::size_t pos = 0;
    const auto sign2 = [&](double& out) {
        if (pos >= text.size() || (text[pos] != '+' && text[pos] != '-')) return false;
        const bool neg = text[pos] == '-';
        ++pos;
        if (!read_double_strict(text, pos, out)) return false;
        // read_double_strict also accepts a sign; the value must be unsigned here.
        if (out < 0) return false;
        if (neg) out = -out;
        return true;
    };
    double lat = 0.0, lon = 0.0;
    if (!sign2(lat) || !sign2(lon)) return std::nullopt;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
        double altitude = 0.0;
        if (!sign2(altitude)) return std::nullopt;
    }
    if (!valid_geo_coordinates(lat, lon)) return std::nullopt;
    return GeoCoordinates{lat, lon};
}

std::optional<double> parse_coordinate_with_ref(const std::string& text, char ref) {
    double value = 0.0;
    const std::string t = [&] {
        std::string s = text;
        // Strip a trailing hemisphere letter embedded in the value.
        while (!s.empty() && (s.back() == ' ' || s.back() == 'N' || s.back() == 'S' ||
                              s.back() == 'E' || s.back() == 'W' ||
                              s.back() == 'n' || s.back() == 's' ||
                              s.back() == 'e' || s.back() == 'w')) {
            if ((s.back() >= '0' && s.back() <= '9') || s.back() == '.') break;
            // Remove only a single trailing ref letter (plus spaces).
            if (s.back() != ' ') { s.pop_back(); break; }
            s.pop_back();
        }
        return s;
    }();
    // DMS forms: "37 deg 46' 29.40\"" / "37°46'29.4\"N" / decimal "37.7749".
    // Scan numeric tokens out of the text (separators/labels are ignored).
    std::vector<double> parts;
    {
        std::size_t scan = 0;
        while (scan < t.size()) {
            const char c = t[scan];
            const bool starts_number =
                (c >= '0' && c <= '9') ||
                (c == '-' && scan + 1 < t.size() && t[scan + 1] >= '0' && t[scan + 1] <= '9') ||
                (c == '.' && scan + 1 < t.size() && t[scan + 1] >= '0' && t[scan + 1] <= '9');
            if (!starts_number) {
                ++scan;
                continue;
            }
            double v = 0.0;
            if (!read_double_strict(t, scan, v)) break;
            parts.push_back(v);
        }
    }
    if (parts.empty()) return std::nullopt;
    value = parts[0];
    if (parts.size() >= 2) {
        if (parts[1] < 0.0 || parts[1] >= 60.0) return std::nullopt;
        value += parts[1] / 60.0;
    }
    if (parts.size() >= 3) {
        if (parts[2] < 0.0 || parts[2] >= 60.0) return std::nullopt;
        value += parts[2] / 3600.0;
    }
    if (parts.size() > 3) return std::nullopt;
    const char r = static_cast<char>(std::toupper(static_cast<unsigned char>(ref)));
    if (r == 'S' || r == 'W') value = -std::fabs(value);
    if (r == 'N' || r == 'E') value = std::fabs(value);
    return value;
}

namespace {

std::optional<double> json_number(const nlohmann::json& v) {
    if (v.is_number()) return v.get<double>();
    return std::nullopt;
}

std::optional<std::string> json_string(const nlohmann::json& v) {
    if (v.is_string()) return v.get<std::string>();
    return std::nullopt;
}

bool key_has(const std::string& key, const std::string& needle) {
    return contains_ci(key, needle);
}

}  // namespace

std::optional<GeoCoordinates> find_geo_coordinates(const nlohmann::json& exif,
                                                   const nlohmann::json* ffprobe) {
    const auto try_pair = [&](double lat, double lon) -> std::optional<GeoCoordinates> {
        if (valid_geo_coordinates(lat, lon)) return GeoCoordinates{lat, lon};
        return std::nullopt;
    };

    if (exif.is_object()) {
        // 1) Numeric GPSLatitude/GPSLongitude (signed degrees, exiftool -n).
        if (exif.contains("GPSLatitude") && exif.contains("GPSLongitude")) {
            if (auto lat = json_number(exif["GPSLatitude"]),
                lon = json_number(exif["GPSLongitude"]); lat && lon) {
                if (auto c = try_pair(*lat, *lon)) return c;
            }
        }
        // 2) DMS strings + hemisphere refs.
        if (exif.contains("GPSLatitude") && exif.contains("GPSLongitude")) {
            auto lat_s = json_string(exif["GPSLatitude"]);
            auto lon_s = json_string(exif["GPSLongitude"]);
            char lat_ref = 'N', lon_ref = 'E';
            if (exif.contains("GPSLatitudeRef") && exif["GPSLatitudeRef"].is_string() &&
                !exif["GPSLatitudeRef"].get<std::string>().empty()) {
                lat_ref = exif["GPSLatitudeRef"].get<std::string>().front();
            }
            if (exif.contains("GPSLongitudeRef") && exif["GPSLongitudeRef"].is_string() &&
                !exif["GPSLongitudeRef"].get<std::string>().empty()) {
                lon_ref = exif["GPSLongitudeRef"].get<std::string>().front();
            }
            if (lat_s && lon_s) {
                auto lat = parse_coordinate_with_ref(*lat_s, lat_ref);
                auto lon = parse_coordinate_with_ref(*lon_s, lon_ref);
                if (lat && lon) {
                    if (auto c = try_pair(*lat, *lon)) return c;
                }
            }
        }
        // 3) Composite GPSPosition and other string fields with ISO 6709
        //    syntax or "lat, lon" pairs anywhere in the record.
        for (const auto& [key, value] : exif.items()) {
            auto s = json_string(value);
            if (!s) continue;
            if (key_has(key, "GPSPosition") || key_has(key, "GPSCoordinates") ||
                key_has(key, "ISO6709")) {
                if (auto c = parse_iso6709(*s)) return c;
                std::istringstream iss(*s);
                std::string a, b;
                if (std::getline(iss, a, ',') && std::getline(iss, b)) {
                    auto lat = parse_coordinate_with_ref(a, 'N');
                    auto lon = parse_coordinate_with_ref(b, 'E');
                    if (lat && lon) {
                        if (auto c = try_pair(*lat, *lon)) return c;
                    }
                }
            }
        }
    }

    if (ffprobe != nullptr && ffprobe->is_object()) {
        // Container location tags live under format.tags / stream tags.
        std::vector<const nlohmann::json*> tag_sets;
        if (ffprobe->contains("format") && (*ffprobe)["format"].is_object() &&
            (*ffprobe)["format"].contains("tags")) {
            tag_sets.push_back(&(*ffprobe)["format"]["tags"]);
        }
        if (ffprobe->contains("streams") && (*ffprobe)["streams"].is_array()) {
            for (const auto& st : (*ffprobe)["streams"]) {
                if (st.is_object() && st.contains("tags")) tag_sets.push_back(&st["tags"]);
            }
        }
        for (const auto* tags : tag_sets) {
            if (!tags->is_object()) continue;
            for (const auto& [key, value] : tags->items()) {
                auto s = json_string(value);
                if (!s) continue;
                if (key_has(key, "GPS") || key_has(key, "location") ||
                    key_has(key, "ISO6709")) {
                    if (auto c = parse_iso6709(*s)) return c;
                }
            }
        }
    }

    // 4) Generic fallback: any remaining string field holding ISO 6709.
    if (exif.is_object()) {
        for (const auto& [key, value] : exif.items()) {
            auto s = json_string(value);
            if (s && (key_has(key, "GPS") || key_has(key, "location") ||
                      key_has(key, "coordinate") || key_has(key, "position"))) {
                if (auto c = parse_iso6709(*s)) return c;
            }
        }
    }
    return std::nullopt;
}

bool GeoTimezoneResolver::load(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::vector<Zone> zones;
    std::string line;
    if (!std::getline(ifs, line) || line != "FILEDEDUP-TZDATA 1") return false;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::istringstream iss(line);
        std::string tag;
        iss >> tag;
        if (tag == "ZONE") {
            Zone z;
            iss >> z.id >> z.min_lat >> z.min_lon >> z.max_lat >> z.max_lon;
            if (z.id.empty() || !iss) return false;
            zones.push_back(std::move(z));
        } else if (tag == "RING") {
            if (zones.empty()) return false;
            std::string kind;
            iss >> kind;
            Ring ring;
            ring.hole = kind == "HOLE";
            std::string tok;
            while (iss >> tok) {
                const auto comma = tok.find(',');
                if (comma == std::string::npos) return false;
                try {
                    const double lon = std::stod(tok.substr(0, comma));
                    const double lat = std::stod(tok.substr(comma + 1));
                    ring.points.emplace_back(lon, lat);
                } catch (...) {
                    return false;
                }
            }
            if (ring.points.size() < 3) return false;
            zones.back().rings.push_back(std::move(ring));
        } else {
            return false;
        }
    }
    for (const auto& z : zones) {
        if (z.rings.empty()) return false;
    }
    if (zones.empty()) return false;

    zones_ = std::move(zones);
    grid_.clear();
    for (std::size_t zi = 0; zi < zones_.size(); ++zi) {
        const auto& z = zones_[zi];
        const int lat0 = static_cast<int>(std::floor(z.min_lat / 2.0));
        const int lat1 = static_cast<int>(std::floor(z.max_lat / 2.0));
        const int lon0 = static_cast<int>(std::floor(z.min_lon / 2.0));
        const int lon1 = static_cast<int>(std::floor(z.max_lon / 2.0));
        for (int la = lat0; la <= lat1; ++la) {
            for (int lo = lon0; lo <= lon1; ++lo) {
                grid_[cell_key(la, lo)].push_back(zi);
            }
        }
    }
    return true;
}

std::vector<std::string> GeoTimezoneResolver::zones_at(double latitude,
                                                      double longitude) const {
    std::vector<std::string> result;
    if (zones_.empty() || !valid_geo_coordinates(latitude, longitude)) return result;

    const auto contains_point = [&](const Zone& z) {
        if (latitude < z.min_lat || latitude > z.max_lat || longitude < z.min_lon ||
            longitude > z.max_lon) {
            return false;
        }
        bool in_outer = false;
        for (const auto& ring : z.rings) {
            const bool inside = point_in_ring(longitude, latitude, ring.points);
            if (!ring.hole) {
                in_outer = inside;
            } else if (inside) {
                return false;  // inside a hole (enclave of another zone)
            }
        }
        return in_outer;
    };

    const int clat = static_cast<int>(std::floor(latitude / 2.0));
    const int clon = static_cast<int>(std::floor(longitude / 2.0));
    std::set<std::size_t> candidates;
    if (auto it = grid_.find(cell_key(clat, clon)); it != grid_.end()) {
        candidates.insert(it->second.begin(), it->second.end());
    }
    for (const std::size_t zi : candidates) {
        if (contains_point(zones_[zi])) result.push_back(zones_[zi].id);
    }
    if (!result.empty()) return result;

    // Coastal jitter: nearest polygon by bounding-box distance within a
    // small bounded buffer (covers shoreline GPS error falling just
    // outside land polygons).
    constexpr double kBufferDeg = 0.5;
    double best_dist = kBufferDeg;
    std::string best_zone;
    {
        const int la0 = static_cast<int>(std::floor((latitude - kBufferDeg) / 2.0));
        const int la1 = static_cast<int>(std::floor((latitude + kBufferDeg) / 2.0));
        const int lo0 = static_cast<int>(std::floor((longitude - kBufferDeg) / 2.0));
        const int lo1 = static_cast<int>(std::floor((longitude + kBufferDeg) / 2.0));
        std::set<std::size_t> nearby;
        for (int la = la0; la <= la1; ++la) {
            for (int lo = lo0; lo <= lo1; ++lo) {
                if (auto it = grid_.find(cell_key(la, lo)); it != grid_.end()) {
                    nearby.insert(it->second.begin(), it->second.end());
                }
            }
        }
        for (const std::size_t zi : nearby) {
            const Zone& z = zones_[zi];
            const double dlat = latitude < z.min_lat ? z.min_lat - latitude
                              : latitude > z.max_lat ? latitude - z.max_lat
                                                     : 0.0;
            const double dlon = longitude < z.min_lon ? z.min_lon - longitude
                              : longitude > z.max_lon ? longitude - z.max_lon
                                                      : 0.0;
            const double dist = std::sqrt(dlat * dlat + dlon * dlon);
            if (dist <= best_dist) {
                best_dist = dist;
                best_zone = z.id;
            }
        }
    }
    if (!best_zone.empty()) {
        result.push_back(best_zone);
        return result;
    }

    // Open ocean: enclosing Etc/GMT±N zone (POSIX sign inverted), clamped.
    int ocean = static_cast<int>(std::lround(longitude / 15.0));
    ocean = std::max(-12, std::min(12, ocean));
    const std::string ocean_id = "Etc/GMT" + std::string(ocean > 0 ? "-" : ocean < 0 ? "+" : "") +
                                 (ocean == 0 ? std::string("0") : std::to_string(std::abs(ocean)));
    for (const auto& z : zones_) {
        if (z.id == ocean_id) {
            result.push_back(ocean_id);
            return result;
        }
    }
    return result;
}

GeoZoneOffsetResult GeoTimezoneResolver::offset_at_local(
    const std::string& zone, int year, int month, int day, int hour, int minute,
    int second, std::optional<int64_t> gps_utc_epoch) const {
    GeoZoneOffsetResult result;
    const std::filesystem::path path = zone_file_path(zone);
    if (path.empty()) return result;
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, std::optional<TzifData>> cache;
    std::optional<TzifData> tz;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(zone);
        if (it == cache.end()) {
            it = cache.emplace(zone, parse_tzif(path)).first;
        }
        tz = it->second;
    }
    if (!tz) return result;

    const int64_t wall_epoch = days_from_civil(year, static_cast<unsigned>(month),
                                               static_cast<unsigned>(day)) *
                                   86400 +
                               hour * 3600 + minute * 60 + second;
    std::set<int64_t> distinct;
    for (const auto& t : tz->types) distinct.insert(t.gmtoff);
    std::set<int64_t> candidates;
    for (const int64_t off : distinct) {
        if (offset_at(*tz, wall_epoch - off) == off) candidates.insert(off);
    }
    if (candidates.empty()) {
        result.status = GeoOffsetStatus::Nonexistent;
        return result;
    }
    if (candidates.size() == 1) {
        result.status = GeoOffsetStatus::Unique;
        result.zone = zone;
        const int64_t off = *candidates.begin();
        result.offset = GeoUtcOffset{off >= 0, static_cast<int>(std::abs(off) / 3600),
                                     static_cast<int>((std::abs(off) % 3600) / 60)};
        return result;
    }
    // DST fall-back overlap: disambiguate against a UTC GPS timestamp.
    if (gps_utc_epoch.has_value()) {
        std::set<int64_t> matching;
        for (const int64_t off : candidates) {
            if (std::llabs((wall_epoch - off) - *gps_utc_epoch) <= 120) {
                matching.insert(off);
            }
        }
        if (matching.size() == 1) {
            const int64_t off = *matching.begin();
            result.status = GeoOffsetStatus::Unique;
            result.zone = zone;
            result.offset = GeoUtcOffset{off >= 0,
                                         static_cast<int>(std::abs(off) / 3600),
                                         static_cast<int>((std::abs(off) % 3600) / 60)};
            return result;
        }
    }
    result.status = GeoOffsetStatus::Ambiguous;
    return result;
}

GeoZoneOffsetResult GeoTimezoneResolver::resolve(
    double latitude, double longitude, int year, int month, int day, int hour,
    int minute, int second, std::optional<int64_t> gps_utc_epoch) const {
    GeoZoneOffsetResult result;
    const std::vector<std::string> zones = zones_at(latitude, longitude);
    if (zones.empty()) return result;
    std::set<int64_t> offsets;
    for (const auto& zone : zones) {
        auto r = offset_at_local(zone, year, month, day, hour, minute, second,
                                 gps_utc_epoch);
        if (r.status != GeoOffsetStatus::Unique || !r.offset) {
            result.status = r.status == GeoOffsetStatus::Unknown
                                ? GeoOffsetStatus::Unknown
                                : GeoOffsetStatus::Ambiguous;
            return result;
        }
        offsets.insert(r.offset->total_seconds());
    }
    if (offsets.size() != 1) {
        result.status = GeoOffsetStatus::Ambiguous;
        return result;
    }
    const int64_t total = *offsets.begin();
    result.status = GeoOffsetStatus::Unique;
    result.zone = zones.front();
    result.offset = GeoUtcOffset{total >= 0, static_cast<int>(std::abs(total) / 3600),
                                 static_cast<int>((std::abs(total) % 3600) / 60)};
    return result;
}

std::optional<int64_t> gps_utc_epoch_from_exif(const nlohmann::json& exif) {
    if (!exif.is_object()) return std::nullopt;
    const auto parse_parts = [](const std::string& text, int out[6]) {
        std::size_t pos = 0;
        for (int f = 0; f < 6; ++f) {
            while (pos < text.size() && !(text[pos] >= '0' && text[pos] <= '9')) ++pos;
            if (pos >= text.size()) return false;
            int v = 0;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                v = v * 10 + (text[pos++] - '0');
            }
            out[f] = v;
        }
        return true;
    };
    const auto str_field = [&](const char* key) -> std::optional<std::string> {
        if (exif.contains(key) && exif[key].is_string()) {
            return exif[key].get<std::string>();
        }
        return std::nullopt;
    };
    int parts[6] = {};
    if (auto dt = str_field("GPSDateTime"); dt && parse_parts(*dt, parts)) {
        // fall through with parts filled
    } else if (auto ds = str_field("GPSDateStamp"); ds) {
        int date3[3] = {};
        // Reuse the scanner over the date string for its first 3 fields.
        std::size_t pos = 0;
        for (int f = 0; f < 3; ++f) {
            while (pos < ds->size() && !((*ds)[pos] >= '0' && (*ds)[pos] <= '9')) ++pos;
            if (pos >= ds->size()) return std::nullopt;
            int v = 0;
            while (pos < ds->size() && (*ds)[pos] >= '0' && (*ds)[pos] <= '9') {
                v = v * 10 + ((*ds)[pos++] - '0');
            }
            date3[f] = v;
        }
        auto ts = str_field("GPSTimeStamp");
        if (!ts) return std::nullopt;
        int time3[3] = {};
        pos = 0;
        for (int f = 0; f < 3; ++f) {
            while (pos < ts->size() && !((*ts)[pos] >= '0' && (*ts)[pos] <= '9')) ++pos;
            if (pos >= ts->size()) return std::nullopt;
            int v = 0;
            while (pos < ts->size() && (*ts)[pos] >= '0' && (*ts)[pos] <= '9') {
                v = v * 10 + ((*ts)[pos++] - '0');
            }
            time3[f] = v;
        }
        parts[0] = date3[0]; parts[1] = date3[1]; parts[2] = date3[2];
        parts[3] = time3[0]; parts[4] = time3[1]; parts[5] = time3[2];
    } else {
        return std::nullopt;
    }
    const int64_t days = days_from_civil(parts[0], static_cast<unsigned>(parts[1]),
                                         static_cast<unsigned>(parts[2]));
    return days * 86400 + parts[3] * 3600 + parts[4] * 60 + parts[5];
}

std::shared_ptr<GeoTimezoneResolver> load_default_geo_timezone_resolver(
    const char* argv0, std::string_view relative_to_bindir, std::string_view baked_datadir) {
    std::vector<std::filesystem::path> candidates;
    if (const char* env = std::getenv("FILEDEDUP_TZDATA_FILE");
        env != nullptr && *env != '\0') {
        candidates.emplace_back(env);
    }
    for (auto& c : installed_config_candidates(argv0, relative_to_bindir, baked_datadir,
                                               "tzdata/tzdata.txt")) {
        candidates.push_back(std::move(c));
    }
    for (const auto& path : candidates) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) continue;
        auto resolver = std::make_shared<GeoTimezoneResolver>();
        if (resolver->load(path)) return resolver;
    }
    return nullptr;
}

}  // namespace filededup
