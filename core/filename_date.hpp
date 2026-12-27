#pragma once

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

}  // namespace filededup
