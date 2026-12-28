#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace filededup {

struct FilenameDate {
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

    // Canonical embedded-metadata form, e.g. "2026:12:27 20:38:01".
    std::string to_exif() const;
    // Rename-prefix form, e.g. "2026-12-27_20-38-01".
    std::string to_rename_prefix() const;
};

// A timestamp located inside a filename stem.
struct FilenameDateMatch {
    FilenameDate date;
    std::size_t start = 0;   // byte offset of the token in the stem
    std::size_t length = 0;  // token length in bytes
    std::string fraction;    // fractional-second digits, empty when none
};

// Parses a capture timestamp embedded in a filename stem (no directory
// components, arbitrary prefix/suffix). Returns nullopt when no valid,
// calendar-checked timestamp is found.
//
// Recognized tiers, tried in order:
//   1. YYYYMMDD<sep>HHMMSS[.frac] with sep in {_, T, -, space}, frac 1-6 digits
//   2. YYYY-MM-DD <sep> HH-MM-SS (date parts delimited by -, _, .; time parts
//      by -, _, ., :; date/time separated by _, T, -, or space)
//   3. Unbroken 14-digit YYYYMMDDHHMMSS with optional 1-3 fractional digits
//
// Matches are bounded by non-digit characters (or the stem ends) so long
// numeric IDs and hashes cannot false-match. Years are restricted to
// 1970..2099 and full days-in-month/leap-year validation is applied.
std::optional<FilenameDate> parse_filename_date(const std::string& stem);

// Like parse_filename_date, but also reports the token's byte range and
// fractional-second digits inside the stem.
std::optional<FilenameDateMatch> find_filename_date_token(const std::string& stem);

// Returns the end offset (one past the last digit) of the last standalone
// 4-digit year token (1970..2099, digit-bounded, not part of a longer
// number) in the stem, or nullopt when none is present.
std::optional<std::size_t> find_last_year_token(const std::string& stem);

}  // namespace filededup
