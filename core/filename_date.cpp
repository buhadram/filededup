#include "filename_date.hpp"

#include <cstdio>
#include <regex>
#include <string>

namespace filededup {

namespace {

bool is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int days_in_month(int year, int month) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    if (month == 2 && is_leap_year(year)) return 29;
    return kDays[month - 1];
}

bool valid_calendar(int year, int month, int day, int hour, int minute, int second) {
    if (year < 1970 || year > 2099) return false;
    if (month < 1 || month > 12) return false;
    if (day < 1 || day > days_in_month(year, month)) return false;
    if (hour < 0 || hour > 23) return false;
    if (minute < 0 || minute > 59) return false;
    if (second < 0 || second > 59) return false;
    return true;
}

// Builds a FilenameDate from a regex match. Capture groups:
// 1=year 2=month 3=day 4=hour 5=minute 6=second (7=optional fraction).
std::optional<FilenameDate> from_match(const std::smatch& m) {
    if (m.size() < 7) return std::nullopt;
    const int year = std::stoi(m[1].str());
    const int month = std::stoi(m[2].str());
    const int day = std::stoi(m[3].str());
    const int hour = std::stoi(m[4].str());
    const int minute = std::stoi(m[5].str());
    const int second = std::stoi(m[6].str());
    if (!valid_calendar(year, month, day, hour, minute, second)) return std::nullopt;
    return FilenameDate{year, month, day, hour, minute, second};
}

const char* kYear = "((?:19|20)[0-9]{2})";
const char* kMonth = "(0[1-9]|1[0-2])";
const char* kDay = "(0[1-9]|[12][0-9]|3[01])";
const char* kHour = "([01][0-9]|2[0-3])";
const char* kMinute = "([0-5][0-9])";
const char* kSecond = "([0-5][0-9])";
const char* kBound = "(?:[^0-9]|$)";

// Tier 1: YYYYMMDD<sep>HHMMSS[.frac]  (e.g. 20261227_203801000)
const std::regex kTier1(std::string("(?:^|[^0-9])") + kYear + kMonth + kDay +
                        "[_T\\- ]" + kHour + kMinute + kSecond + "([0-9]{1,6})?" + kBound);

// Tier 2: YYYY-MM-DD <sep> HH-MM-SS  (e.g. 2026-12-27_20-38-01, Photo 2026-12-27 20.38.01,
//         signal-2026-12-27-20-38-01-123, 2026-12-27_20-38-01-00_ABC_iOS)
const std::regex kTier2(std::string("(?:^|[^0-9])") + kYear + "[-_.]" + kMonth + "[-_.]" +
                        kDay + "[ _T\\-]+" + kHour + "[-_.:]" + kMinute + "[-_.:]" + kSecond +
                        "([.,\\-][0-9]{1,6})?" + kBound);

// Tier 3: unbroken 14-digit YYYYMMDDHHMMSS + optional 1-3 fractional digits
const std::regex kTier3(std::string("(?:^|[^0-9])") + kYear + kMonth + kDay + kHour +
                        kMinute + kSecond + "([0-9]{1,3})?" + kBound);

// Standalone 4-digit year token (1970..2099), digit-bounded.
const std::regex kYearToken(std::string("(?:^|[^0-9])((?:19|20)[0-9]{2})(?:[^0-9]|$)"));

}  // namespace

std::string FilenameDate::to_exif() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d:%02d:%02d %02d:%02d:%02d", year, month, day,
                  hour, minute, second);
    return buf;
}

std::string FilenameDate::to_rename_prefix() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d_%02d-%02d-%02d", year, month, day,
                  hour, minute, second);
    return buf;
}

std::optional<FilenameDate> parse_filename_date(const std::string& stem) {
    auto match = find_filename_date_token(stem);
    if (!match.has_value()) return std::nullopt;
    return match->date;
}

std::optional<FilenameDateMatch> find_filename_date_token(const std::string& stem) {
    std::smatch m;
    const std::regex* tiers[] = {&kTier1, &kTier2, &kTier3};
    for (const auto* tier : tiers) {
        if (std::regex_search(stem, m, *tier)) {
            auto date = from_match(m);
            if (!date.has_value()) return std::nullopt;
            FilenameDateMatch match;
            match.date = *date;
            match.start = static_cast<std::size_t>(m.position(1));
            // Group 0 includes the digit-boundary characters; strip the
            // trailing one so the span covers exactly the timestamp token.
            std::size_t end = static_cast<std::size_t>(m.position(0)) + m.length(0);
            if (end > match.start && end <= stem.size() && end - 1 < stem.size() &&
                !(stem[end - 1] >= '0' && stem[end - 1] <= '9')) {
                --end;
            }
            match.length = end - match.start;
            if (m.size() > 7 && m[7].matched) {
                std::string frac = m[7].str();
                if (!frac.empty() && (frac[0] == '.' || frac[0] == ',' || frac[0] == '-')) {
                    frac.erase(frac.begin());
                }
                match.fraction = std::move(frac);
            }
            return match;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> find_last_year_token(const std::string& stem) {
    std::smatch m;
    std::size_t search_from = 0;
    std::optional<std::size_t> last_end;
    while (std::regex_search(stem.cbegin() + static_cast<std::ptrdiff_t>(search_from),
                             stem.cend(), m, kYearToken)) {
        last_end = search_from + static_cast<std::size_t>(m.position(1)) + m[1].length();
        search_from += static_cast<std::size_t>(m.position(0)) + m[0].length();
        if (search_from >= stem.size()) break;
    }
    return last_end;
}

}  // namespace filededup
