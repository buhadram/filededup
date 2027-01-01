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

// POSIX TZ rule from a TZif v2+ footer (e.g. "EST5EDT,M3.2.0,M11.1.0"),
// which governs dates after the last explicit transition. Offsets are
// stored as gmtoff seconds (east of UTC), inverting POSIX sign convention.
struct PosixRule {
    enum class Kind { JulianNoLeap, JulianZeroBased, MonthWeekDow };
    Kind kind = Kind::MonthWeekDow;
    int month = 1;        // MonthWeekDow
    int week = 1;         // MonthWeekDow: 1-5 (5 = last)
    int dow = 0;          // MonthWeekDow: 0 = Sunday
    int day_of_year = 0;  // Julian kinds
    int64_t time_sec = 7200;  // wall-clock transition time (default 02:00)
};

struct PosixTz {
    int64_t std_gmtoff = 0;
    bool has_dst = false;
    int64_t dst_gmtoff = 0;
    bool has_rules = false;
    PosixRule start;
    PosixRule end;
};

std::optional<int64_t> posix_offset_at(const PosixTz& tz, int64_t epoch);

bool posix_parse_int(const std::string& s, std::size_t& pos, int& out) {
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
    long v = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        v = v * 10 + (s[pos++] - '0');
        if (v > 100000) return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool posix_parse_name(const std::string& s, std::size_t& pos) {
    if (pos >= s.size()) return false;
    if (s[pos] == '<') {
        const std::size_t close = s.find('>', pos + 1);
        if (close == std::string::npos || close == pos + 1) return false;
        pos = close + 1;
        return true;
    }
    const std::size_t begin = pos;
    while (pos < s.size() && std::isalpha(static_cast<unsigned char>(s[pos]))) ++pos;
    return pos > begin;
}

// Parses [+-]hh[:mm[:ss]] into signed seconds (POSIX sign convention:
// positive is west of Greenwich, i.e. the negation of gmtoff).
bool posix_parse_hms(const std::string& s, std::size_t& pos, int64_t& seconds) {
    int64_t sign = 1;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
        sign = s[pos] == '-' ? -1 : 1;
        ++pos;
    }
    int h = 0, m = 0, sec = 0;
    if (!posix_parse_int(s, pos, h)) return false;
    if (pos < s.size() && s[pos] == ':') {
        ++pos;
        if (!posix_parse_int(s, pos, m) || m > 59) return false;
        if (pos < s.size() && s[pos] == ':') {
            ++pos;
            if (!posix_parse_int(s, pos, sec) || sec > 59) return false;
        }
    }
    seconds = sign * (static_cast<int64_t>(h) * 3600 + m * 60 + sec);
    return true;
}

bool posix_parse_rule(const std::string& s, std::size_t& pos, PosixRule& rule) {
    rule = PosixRule{};
    if (pos >= s.size()) return false;
    if (s[pos] == 'M') {
        ++pos;
        int month = 0, week = 0, dow = 0;
        if (!posix_parse_int(s, pos, month)) return false;
        if (pos >= s.size() || s[pos] != '.') return false;
        ++pos;
        if (!posix_parse_int(s, pos, week)) return false;
        if (pos >= s.size() || s[pos] != '.') return false;
        ++pos;
        if (!posix_parse_int(s, pos, dow)) return false;
        if (month < 1 || month > 12 || week < 1 || week > 5 || dow > 6) return false;
        rule.kind = PosixRule::Kind::MonthWeekDow;
        rule.month = month;
        rule.week = week;
        rule.dow = dow;
    } else if (s[pos] == 'J') {
        ++pos;
        int n = 0;
        if (!posix_parse_int(s, pos, n) || n < 1 || n > 365) return false;
        rule.kind = PosixRule::Kind::JulianNoLeap;
        rule.day_of_year = n;
    } else if (s[pos] >= '0' && s[pos] <= '9') {
        int n = 0;
        if (!posix_parse_int(s, pos, n) || n > 365) return false;
        rule.kind = PosixRule::Kind::JulianZeroBased;
        rule.day_of_year = n;
    } else {
        return false;
    }
    if (pos < s.size() && s[pos] == '/') {
        ++pos;
        int64_t t = 0;
        if (!posix_parse_hms(s, pos, t) || t < -200 * 3600 || t > 200 * 3600) return false;
        rule.time_sec = t;
    }
    return true;
}

std::optional<PosixTz> parse_posix_tz(const std::string& s) {
    if (s.empty()) return std::nullopt;
    PosixTz tz;
    std::size_t pos = 0;
    if (!posix_parse_name(s, pos)) return std::nullopt;
    int64_t std_off = 0;
    if (!posix_parse_hms(s, pos, std_off) || std_off < -24 * 3600 || std_off > 24 * 3600) {
        return std::nullopt;
    }
    tz.std_gmtoff = -std_off;
    if (pos == s.size()) return tz;  // fixed-offset zone, no DST
    if (!posix_parse_name(s, pos)) return std::nullopt;
    tz.has_dst = true;
    if (pos < s.size() && s[pos] != ',') {
        int64_t dst_off = 0;
        if (!posix_parse_hms(s, pos, dst_off) || dst_off < -24 * 3600 || dst_off > 24 * 3600) {
            return std::nullopt;
        }
        tz.dst_gmtoff = -dst_off;
    } else {
        tz.dst_gmtoff = tz.std_gmtoff + 3600;  // POSIX default: one hour ahead
    }
    if (pos == s.size()) return tz;  // DST name without rules: caller falls back
    if (s[pos] != ',') return std::nullopt;
    ++pos;
    if (!posix_parse_rule(s, pos, tz.start)) return std::nullopt;
    if (pos >= s.size() || s[pos] != ',') return std::nullopt;
    ++pos;
    if (!posix_parse_rule(s, pos, tz.end)) return std::nullopt;
    if (pos != s.size()) return std::nullopt;
    tz.has_rules = true;
    return tz;
}

struct TzifData {
    std::vector<int64_t> transitions;
    std::vector<int> type_indexes;
    std::vector<TtInfo> types;
    std::optional<PosixTz> posix_tz;  // footer rules for after the last transition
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
    if (version > 0) {
        // Skip abbreviation chars, leap-second records, and the std/ut
        // indicator bytes to reach the POSIX TZ footer ("\n<tz>\n") that
        // governs dates after the last explicit transition.
        const unsigned char* q = p;
        const std::size_t skip = static_cast<std::size_t>(counts[5]) +
                                 static_cast<std::size_t>(counts[2]) * 12 +
                                 static_cast<std::size_t>(counts[1]) +
                                 static_cast<std::size_t>(counts[0]);
        if (static_cast<std::size_t>(end - q) >= skip) {
            q += skip;
            if (q < end && *q == '\n') {
                ++q;
                const unsigned char* const footer_begin = q;
                while (q < end && *q != '\n') ++q;
                if (q > footer_begin) {
                    data.posix_tz = parse_posix_tz(std::string(
                        reinterpret_cast<const char*>(footer_begin),
                        reinterpret_cast<const char*>(q)));
                }
            }
        }
    }
    if (data.types.empty()) return std::nullopt;
    return data;
}

int64_t offset_at(const TzifData& tz, int64_t epoch) {
    // Past the last explicit transition, TZif v2+ files carry recurring
    // rules in the POSIX footer; applying them keeps future DST dates on
    // the correct offset instead of reusing the final transition type.
    if (tz.posix_tz && tz.posix_tz->has_dst && tz.posix_tz->has_rules &&
        !tz.transitions.empty() && epoch > tz.transitions.back()) {
        if (auto off = posix_offset_at(*tz.posix_tz, epoch)) return *off;
    }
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

bool is_leap_year_for_posix(int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

int days_in_month_for_posix(int64_t y, unsigned m) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return kDays[m - 1] + (m == 2 && is_leap_year_for_posix(y) ? 1 : 0);
}

struct CivilDate {
    int64_t year = 0;
    unsigned month = 1;
    unsigned day = 1;
};

// Inverse of days_from_civil (Hinnant's algorithm).
CivilDate civil_from_days(int64_t z) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    return CivilDate{y, m, d};
}

unsigned weekday_sunday0(int64_t days) {
    int64_t w = (days + 4) % 7;  // 1970-01-01 was a Thursday
    if (w < 0) w += 7;
    return static_cast<unsigned>(w);
}

// Naive wall-clock epoch (seconds) of a rule in the given year.
int64_t posix_rule_wall_epoch(int64_t year, const PosixRule& rule) {
    int64_t days = 0;
    switch (rule.kind) {
        case PosixRule::Kind::MonthWeekDow: {
            const int64_t first = days_from_civil(year, static_cast<unsigned>(rule.month), 1);
            int day = 1 + static_cast<int>((static_cast<unsigned>(rule.dow) + 7 -
                                            weekday_sunday0(first)) %
                                           7) +
                      (rule.week - 1) * 7;
            if (day > days_in_month_for_posix(year, static_cast<unsigned>(rule.month))) {
                day -= 7;  // week 5 = last occurrence of the weekday
            }
            days = days_from_civil(year, static_cast<unsigned>(rule.month),
                                   static_cast<unsigned>(day));
            break;
        }
        case PosixRule::Kind::JulianNoLeap:
            // Jn never counts Feb 29: in leap years, Jn for n >= 60 falls
            // one day later than the zero-based count.
            days = days_from_civil(year, 1, 1) + (rule.day_of_year - 1) +
                   (is_leap_year_for_posix(year) && rule.day_of_year >= 60 ? 1 : 0);
            break;
        case PosixRule::Kind::JulianZeroBased:
            days = days_from_civil(year, 1, 1) + rule.day_of_year;
            break;
    }
    return days * 86400 + rule.time_sec;
}

std::optional<int64_t> posix_offset_at(const PosixTz& tz, int64_t epoch) {
    if (!tz.has_dst) return tz.std_gmtoff;
    if (!tz.has_rules) return std::nullopt;
    const int64_t epoch_days =
        epoch >= 0 ? epoch / 86400 : -((-epoch + 86399) / 86400);
    const int64_t year = civil_from_days(epoch_days).year;
    struct Event {
        int64_t utc = 0;
        int64_t offset_after = 0;
        bool is_start = false;
    };
    std::vector<Event> events;
    events.reserve(6);
    // Adjacent years cover southern-hemisphere zones whose DST season
    // spans the year boundary (start month after end month).
    for (int64_t y = year - 1; y <= year + 1; ++y) {
        events.push_back(Event{posix_rule_wall_epoch(y, tz.start) - tz.std_gmtoff,
                               tz.dst_gmtoff, true});
        events.push_back(Event{posix_rule_wall_epoch(y, tz.end) - tz.dst_gmtoff,
                               tz.std_gmtoff, false});
    }
    std::sort(events.begin(), events.end(),
              [](const Event& a, const Event& b) { return a.utc < b.utc; });
    std::optional<int64_t> result;
    for (const Event& e : events) {
        if (e.utc > epoch) break;
        result = e.offset_after;
    }
    if (result) return result;
    const Event& first = events.front();
    return first.is_start ? tz.std_gmtoff : tz.dst_gmtoff;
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

// First alphabetic character (uppercased) of a hemisphere-ref string such
// as GPSLatitudeRef ("S") / GPSLongitudeRef ("W"); nullopt when absent.
std::optional<char> json_ref_char(const nlohmann::json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key)) return std::nullopt;
    auto s = json_string(obj.at(key));
    if (!s) return std::nullopt;
    for (char c : *s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalpha(uc)) return static_cast<char>(std::toupper(uc));
    }
    return std::nullopt;
}

// EXIF GPS coordinates are unsigned magnitudes; GPSLatitudeRef (N/S) and
// GPSLongitudeRef (E/W) carry the hemisphere. Apply the ref to a numeric
// value (S/W -> negative). With no ref, keep any sign already present.
double apply_hemisphere_ref(double value, std::optional<char> ref) {
    if (!ref) return value;
    if (*ref == 'S' || *ref == 'W') return -std::fabs(value);
    if (*ref == 'N' || *ref == 'E') return std::fabs(value);
    return value;
}

}  // namespace

std::optional<GeoCoordinates> find_geo_coordinates(const nlohmann::json& exif,
                                                   const nlohmann::json* ffprobe) {
    const auto try_pair = [&](double lat, double lon) -> std::optional<GeoCoordinates> {
        if (valid_geo_coordinates(lat, lon)) return GeoCoordinates{lat, lon};
        return std::nullopt;
    };

    if (exif.is_object()) {
        const auto lat_ref = json_ref_char(exif, "GPSLatitudeRef");
        const auto lon_ref = json_ref_char(exif, "GPSLongitudeRef");
        // 1) Numeric GPSLatitude/GPSLongitude (degrees, exiftool -n). The
        //    values are unsigned magnitudes with the hemisphere in the
        //    separate refs above, so apply them (S/W -> negative) instead
        //    of returning the magnitude as a northern/eastern coordinate.
        if (exif.contains("GPSLatitude") && exif.contains("GPSLongitude")) {
            if (auto lat = json_number(exif["GPSLatitude"]),
                lon = json_number(exif["GPSLongitude"]); lat && lon) {
                if (auto c = try_pair(apply_hemisphere_ref(*lat, lat_ref),
                                      apply_hemisphere_ref(*lon, lon_ref))) {
                    return c;
                }
            }
        }
        // 2) DMS strings + hemisphere refs.
        if (exif.contains("GPSLatitude") && exif.contains("GPSLongitude")) {
            auto lat_s = json_string(exif["GPSLatitude"]);
            auto lon_s = json_string(exif["GPSLongitude"]);
            if (lat_s && lon_s) {
                auto lat = parse_coordinate_with_ref(*lat_s, lat_ref.value_or('N'));
                auto lon = parse_coordinate_with_ref(*lon_s, lon_ref.value_or('E'));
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
