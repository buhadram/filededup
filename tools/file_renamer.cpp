#include "json.hpp"
#include "json_interface.hpp"
#include "config.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#include "operation_journal.hpp"
#endif
#include "filename_date.hpp"
#include "geo_timezone.hpp"
#include "hashing.hpp"
#include "logger.hpp"
#include "progress_writer.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

enum class DateSource {
    Embedded,
    FilesystemCreated,
    FilesystemModified,
};

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Rename-prefix construction from a capture-date string.
//
// Accepted forms include "2026:12:27 20:38:01", "2026-12-27T20:38:01",
// optional fractional seconds, and an optional trailing UTC offset
// ("+07:00", "-0530", "+7", or "Z"). The output prefix is always
// zero-padded 24-hour "YYYY-MM-DD_HH-MM-SS", plus a timezone suffix when
// an offset was detected: "_P<hours>" for positive offsets ("_P7" for
// +7, "_P5-30" for +05:30) and "_N<hours>..." for negative ones.
// Calendar date, clock time, and timezone offset are fully validated
// (real month lengths including leap years, hour 0-23, minute/second
// 0-59, offset within -12..+14 with minutes < 60); invalid values are
// rejected so no invalid date/time/timezone is ever written to a name.
bool normalize_date_string(std::string raw, std::string& out) {
    const auto read_int = [&](std::size_t& pos, int& value) {
        if (pos >= raw.size() || raw[pos] < '0' || raw[pos] > '9') return false;
        value = 0;
        while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
            value = value * 10 + (raw[pos] - '0');
            if (value > 100000) return false;
            ++pos;
        }
        return true;
    };
    const auto skip_sep = [&](std::size_t& pos) {
        while (pos < raw.size() &&
               (raw[pos] == ':' || raw[pos] == '-' || raw[pos] == '/' ||
                raw[pos] == ' ' || raw[pos] == 'T' || raw[pos] == 't' ||
                raw[pos] == '_')) {
            ++pos;
        }
    };

    std::size_t pos = 0;
    while (pos < raw.size() && raw[pos] == ' ') ++pos;  // leading spaces only
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    int* fields[] = {&year, &month, &day, &hour, &minute, &second};
    for (int f = 0; f < 6; ++f) {
        if (f > 0) skip_sep(pos);
        if (!read_int(pos, *fields[f])) return false;
    }
    // Optional fractional seconds (validated as digits, not emitted here;
    // filename-derived fractions are handled by the caller).
    if (pos < raw.size() && (raw[pos] == '.' || raw[pos] == ',')) {
        ++pos;
        if (pos >= raw.size() || raw[pos] < '0' || raw[pos] > '9') return false;
        while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') ++pos;
    }
    // Optional timezone: only spaces may precede the sign/Z here, so a
    // '-' sign is not consumed as a date/time separator above.
    while (pos < raw.size() && raw[pos] == ' ') ++pos;

    bool has_tz = false;
    char tz_sign = 'P';
    int tz_hour = 0, tz_minute = 0;
    if (pos < raw.size()) {
        if (raw[pos] == 'Z' || raw[pos] == 'z') {
            has_tz = true;  // UTC: +00:00 -> _P0
            ++pos;
        } else if (raw[pos] == '+' || raw[pos] == '-') {
            tz_sign = raw[pos] == '+' ? 'P' : 'N';
            ++pos;
            int th = 0, tm = 0;
            if (!read_int(pos, th)) return false;
            if (pos < raw.size() && raw[pos] == ':') {
                ++pos;
                if (!read_int(pos, tm)) return false;
            } else if (th > 99) {
                // HHMM form without a colon (th already holds all digits).
                tm = th % 100;
                th /= 100;
            }
            tz_hour = th;
            tz_minute = tm;
            has_tz = true;
        } else {
            return false;  // trailing garbage: not a usable timestamp
        }
    }
    skip_sep(pos);
    if (pos != raw.size()) return false;

    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    if (year < 1 || year > 9999) return false;
    if (month < 1 || month > 12) return false;
    const int max_day = kDays[month - 1] + (month == 2 && leap ? 1 : 0);
    if (day < 1 || day > max_day) return false;
    if (hour > 23 || minute > 59 || second > 59) return false;
    if (has_tz) {
        if (tz_hour > 14 || tz_minute > 59) return false;
        if (tz_hour == 14 && tz_minute != 0) return false;
        // Negative offsets are bounded below by UTC-12:00 (e.g. -12:30 and
        // -13:00 are not real timezone offsets and must be rejected).
        if (tz_sign == 'N' &&
            (tz_hour > 12 || (tz_hour == 12 && tz_minute != 0))) {
            return false;
        }
        if (tz_hour == 0 && tz_minute == 0) tz_sign = 'P';  // canonicalize -00:00
    }

    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d_%02d-%02d-%02d",
                  year, month, day, hour, minute, second);
    out = buf;
    if (has_tz) {
        if (tz_minute == 0) {
            out += "_";
            out += tz_sign;
            out += std::to_string(tz_hour);
        } else {
            out += "_";
            out += tz_sign;
            out += std::to_string(tz_hour);
            out += '-';
            if (tz_minute < 10) out += '0';
            out += std::to_string(tz_minute);
        }
    }
    return true;
}

bool format_ns_date(int64_t ns, std::string& out) {
    if (ns <= 0) return false;
    const std::time_t sec = static_cast<std::time_t>(ns / 1000000000LL);
    std::tm tm{};
    gmtime_r(&sec, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tm);
    out = buf;
    return true;
}

bool parse_embedded_date_json(const json& m, std::string& out) {
    if (!m.is_object()) return false;
    // Try each candidate in order and take the first usable date: a
    // zero-sentinel or otherwise unparseable value (e.g. a
    // "0000:00:00 00:00:00" DateTimeOriginal) must not shadow a valid
    // fallback tag such as CreateDate further down the list.
    const auto try_candidates = [&out](const json& obj, std::initializer_list<const char*> keys) {
        for (const auto* k : keys) {
            if (obj.contains(k) && obj[k].is_string() &&
                normalize_date_string(obj[k].get<std::string>(), out)) {
                return true;
            }
        }
        return false;
    };
    if (m.contains("metadata") && m["metadata"].is_object() &&
        try_candidates(m["metadata"], {"date_time_original", "create_date",
                                       "media_create_date", "creation_date",
                                       "creation_time", "recorded_date"})) {
        return true;
    }
    if (m.contains("exif") && m["exif"].is_object() &&
        try_candidates(m["exif"], {"DateTimeOriginal", "CreateDate", "MediaCreateDate",
                                   "CreationDate"})) {
        return true;
    }
    return false;
}

std::string build_new_name(const std::string& dateprefix,
                           const std::string& origname,
                           bool lowercase) {
    std::string newname = dateprefix + "_" + origname;
    if (lowercase) {
        for (char& c : newname) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return newname;
}

std::string unique_dest(const fs::path& dir, const std::string& desired,
                        const fs::path& current_src = {}) {
    fs::path target = dir / desired;
    std::error_code ec;
    if (!fs::exists(target, ec)) return target.string();
    if (!current_src.empty() && fs::equivalent(target, current_src, ec) && !ec) {
        return target.string();
    }
    const std::string stem = fs::path(desired).stem().string();
    const std::string ext = fs::path(desired).extension().string();
    int i = 1;
    while (true) {
        target = dir / (stem + "_" + std::to_string(i++) + ext);
        if (!fs::exists(target, ec)) return target.string();
    }
}

// ---- Filename-derived rename construction ----

bool is_stem_separator(char c) {
    return c == '_' || c == '-' || c == '.' || c == ' ';
}

std::string trim_stem_separators(const std::string& s) {
    std::size_t first = 0;
    while (first < s.size() && is_stem_separator(s[first])) ++first;
    std::size_t last = s.size();
    while (last > first && is_stem_separator(s[last - 1])) --last;
    return s.substr(first, last - first);
}

// Rename prefix for a date plus an optional 2-digit fraction, e.g.
// "2026-12-27_20-38-01" or "2026-12-27_20-38-01-00". A timezone suffix
// ("_P7"/"_N5-30", appended by normalize_date_string) stays last:
// "2026-12-27_20-38-01-00_P7".
std::string date_part_with_fraction(const std::string& dateprefix, const std::string& fraction) {
    if (fraction.empty()) return dateprefix;
    constexpr std::size_t kBaseLen = 19;  // YYYY-MM-DD_HH-MM-SS
    if (dateprefix.size() > kBaseLen && dateprefix[kBaseLen] == '_' &&
        (dateprefix[kBaseLen + 1] == 'P' || dateprefix[kBaseLen + 1] == 'N')) {
        return dateprefix.substr(0, kBaseLen) + "-" + fraction.substr(0, 2) +
               dateprefix.substr(kBaseLen);
    }
    return dateprefix + "-" + fraction.substr(0, 2);
}

// Builds the renamed stem for an effective date:
// - Stem contains a full timestamp token (year+month+day+hour+min+sec): the
//   formatted date goes first, followed by the remaining non-timestamp parts
//   in their original order.
//   ABC_20261227_203801000_iOS -> 2026-12-27_20-38-01-00_ABC_iOS
// - Otherwise (including stems with only partial numbers like 4-digit camera
//   sequence numbers): the date is prepended to the whole stem.
//   IMG_2024_ISO -> 2025-11-30_12-30-00_IMG_2024_ISO
//
// Every output of build_renamed_stem is a fixed point of build_renamed_stem
// for the same (dateprefix, fraction), so callers detect idempotent no-ops by
// comparing the resulting filename (after optional --lowercase) to origname.
std::string build_renamed_stem(const std::string& stem,
                               const std::string& dateprefix,
                               const std::string& fraction) {
    const std::string date_part = date_part_with_fraction(dateprefix, fraction);
    if (auto tok = filededup::find_filename_date_token(stem)) {
        const std::string before = trim_stem_separators(stem.substr(0, tok->start));
        const std::string after = trim_stem_separators(stem.substr(tok->start + tok->length));
        std::string out = date_part;
        if (!before.empty()) out += "_" + before;
        if (!after.empty()) out += "_" + after;
        return out;
    }
    const std::string clean = trim_stem_separators(stem);
    return clean.empty() ? date_part : date_part + "_" + clean;
}

// ---- Filename-derived capture date backfill (opt-in) ----

std::string lowercase_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool is_writable_image_extension(const std::string& ext) {
    static const std::vector<std::string> kExts = {".jpg", ".jpeg", ".tif", ".tiff",
                                                   ".png", ".webp", ".heic", ".heif"};
    const std::string e = lowercase_ascii(ext);
    for (const auto& x : kExts) {
        if (e == x) return true;
    }
    return false;
}

bool is_writable_video_extension(const std::string& ext) {
    static const std::vector<std::string> kExts = {".mp4", ".mov", ".m4v", ".3gp"};
    const std::string e = lowercase_ascii(ext);
    for (const auto& x : kExts) {
        if (e == x) return true;
    }
    return false;
}

bool is_writable_media_path(const fs::path& path, bool& is_video) {
    const std::string ext = path.extension().string();
    if (is_writable_video_extension(ext)) {
        is_video = true;
        return true;
    }
    is_video = false;
    return is_writable_image_extension(ext);
}

// Extensions excluded from renaming are data-driven, not compiled in:
// the suggestions document may carry an "exclude_extensions" list
// (e.g. archive formats). file_renamer loads the list once at startup
// and echoes it back into every suggestions manifest it writes, so it
// persists across runs via the --suggestions file itself.
bool is_excluded_extension(const fs::path& path,
                           const std::vector<std::string>& exclude_exts) {
    const std::string e = lowercase_ascii(path.extension().string());
    for (const auto& x : exclude_exts) {
        if (e == x) return true;
    }
    return false;
}

std::string normalize_exclude_extension(std::string ext) {
    ext = lowercase_ascii(std::move(ext));
    if (ext.rfind("*.", 0) == 0) ext.erase(0, 1);
    if (!ext.empty() && ext.front() != '.') ext.insert(ext.begin(), '.');
    return ext;
}

// Loads "exclude_extensions" from the first candidate that defines it:
// the --suggestions file itself (a previous run's output), then the
// installed examples template, then ./examples/rename_suggestions.json
// (repository layout). Candidates without the field are skipped, so a
// suggestions file written by an older version falls through to the
// template. Returns an empty list when no candidate defines the field;
// on malformed input, sets *error_out and returns an empty list.
std::vector<std::string> load_rename_exclude_extensions(const char* argv0,
                                                        const std::string& suggestions_path,
                                                        std::string* error_out) {
    std::vector<fs::path> candidates;
    candidates.emplace_back(suggestions_path);
#ifdef FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR
    constexpr std::string_view relative = FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR;
#else
    constexpr std::string_view relative;
#endif
#ifdef FILEDEDUP_DEFAULT_DATADIR
    constexpr std::string_view baked = FILEDEDUP_DEFAULT_DATADIR;
#else
    constexpr std::string_view baked;
#endif
    for (auto& c : filededup::installed_config_candidates(
             argv0, relative, baked, "examples/rename_suggestions.json")) {
        candidates.push_back(std::move(c));
    }
    candidates.emplace_back("examples/rename_suggestions.json");

    const auto fail = [&](const std::string& message) {
        if (error_out != nullptr) *error_out = message;
        return std::vector<std::string>{};
    };
    std::error_code ec;
    for (const auto& candidate : candidates) {
        if (!fs::is_regular_file(candidate, ec)) continue;
        std::ifstream ifs(candidate);
        if (!ifs) continue;
        json doc;
        try {
            ifs >> doc;
        } catch (const json::exception& e) {
            return fail("Cannot parse rename suggestions/exclusions file '" +
                        candidate.string() + "': " + e.what());
        }
        if (!doc.is_object() || !doc.contains("exclude_extensions")) continue;
        const json& arr = doc["exclude_extensions"];
        if (!arr.is_array()) {
            return fail("'" + candidate.string() +
                        "': \"exclude_extensions\" must be an array of strings");
        }
        std::vector<std::string> result;
        for (const auto& item : arr) {
            if (!item.is_string()) {
                return fail("'" + candidate.string() +
                            "': \"exclude_extensions\" must be an array of strings");
            }
            std::string ext = normalize_exclude_extension(item.get<std::string>());
            if (ext.size() < 2) {
                return fail("'" + candidate.string() +
                            "': invalid exclude_extensions entry '" +
                            item.get<std::string>() + "'");
            }
            bool seen = false;
            for (const auto& existing : result) {
                if (existing == ext) seen = true;
            }
            if (!seen) result.push_back(ext);
        }
        return result;
    }
    return {};
}

// ExifTool JSON output is a single-element array when run on one file.
json exiftool_json_single(const std::vector<std::string>& args, bool& ok) {
    ok = false;
    const auto proc = filededup::run_process_binary(args);
    if (proc.exit_code != 0 || proc.stdout_data.empty()) return nullptr;
    try {
        const std::string text(reinterpret_cast<const char*>(proc.stdout_data.data()),
                               proc.stdout_data.size());
        json arr = json::parse(text);
        if (arr.is_array() && !arr.empty() && arr[0].is_object()) {
            ok = true;
            return arr[0];
        }
    } catch (const std::exception&) {
        // Fall through with ok == false.
    }
    return nullptr;
}

// True when a capture-date string is empty or a zero sentinel such as
// "0000:00:00 00:00:00" (written by ffmpeg/ExifTool for "no date").
bool is_missing_capture_date(const std::string& s) {
    if (s.empty()) return true;
    bool saw_digit = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            saw_digit = true;
            if (c != '0') return false;
        } else if (c != ':' && c != '-' && c != ' ' && c != 'T' && c != 'Z' && c != '.') {
            return false;  // real content, not a zero sentinel
        }
    }
    return saw_digit;
}

enum class EmbeddedDateState {
    Absent = 0,       // inspected successfully; no capture-date tag present
    Present = 1,      // at least one non-zero capture-date tag is present
    Unavailable = 2,  // exiftool could not inspect the file; absence unproven
};

struct EmbeddedCaptureDates {
    EmbeddedDateState state = EmbeddedDateState::Unavailable;
    std::vector<std::string> values;  // present capture-date tag values
    std::string error;
};

// Inspects the capture-date tags embedded in a file on disk.
EmbeddedCaptureDates inspect_embedded_capture_dates(const fs::path& path) {
    EmbeddedCaptureDates result;
    bool ok = false;
    const json rec = exiftool_json_single(
        {"exiftool", "-j", "-n", "-DateTimeOriginal", "-OffsetTimeOriginal",
         "-CreateDate", "-MediaCreateDate", "-CreationDate", path.string()},
        ok);
    if (!ok) {
        result.state = EmbeddedDateState::Unavailable;
        result.error = "exiftool could not inspect '" + path.string() + "'";
        return result;
    }
    for (const auto* k : {"DateTimeOriginal", "CreateDate", "MediaCreateDate", "CreationDate"}) {
        if (rec.contains(k) && rec[k].is_string() &&
            !is_missing_capture_date(rec[k].get<std::string>())) {
            std::string value = rec[k].get<std::string>();
            // Carry a detected UTC offset with the datetime it belongs to
            // so normalize_date_string can emit the _P/_N rename suffix.
            if (std::string(k) == "DateTimeOriginal" &&
                rec.contains("OffsetTimeOriginal") &&
                rec["OffsetTimeOriginal"].is_string()) {
                const std::string off = rec["OffsetTimeOriginal"].get<std::string>();
                const bool already =
                    !value.empty() && (value.back() == 'Z' || value.back() == 'z');
                if (!already && off.size() >= 2 && (off[0] == '+' || off[0] == '-')) {
                    value += off;
                }
            }
            result.values.push_back(std::move(value));
        }
    }
    result.state = result.values.empty() ? EmbeddedDateState::Absent
                                         : EmbeddedDateState::Present;
    return result;
}

// True when every present embedded capture date equals the expected value
// (prefix compare, mirroring the post-write verification in
// write_capture_date_embedded). Any differing tag blocks adoption/writing.
bool embedded_dates_match_expected(const std::vector<std::string>& values,
                                   const std::string& exif_str) {
    if (values.empty()) return false;
    for (const auto& v : values) {
        if (v.compare(0, exif_str.size(), exif_str) != 0) return false;
    }
    return true;
}

// The first embedded capture-date value that is a usable date. A present
// tag whose value cannot be normalized (zero sentinel, invalid calendar
// fields, date-only, ...) must not shadow a later usable tag when the
// on-disk date becomes the effective rename date.
std::optional<std::string> first_usable_embedded_date(
    const std::vector<std::string>& values) {
    for (const auto& v : values) {
        std::string prefix;
        if (normalize_date_string(v, prefix)) return v;
    }
    return std::nullopt;
}

// Sibling pre-replace backups left by write_capture_date_embedded for
// `src` (".<stem>.filededup_backup.<pid>.<counter><ext>" in src's
// directory). They are recoverable copies of the original bytes and must
// be retained while a backfill intent is still pending, but once the
// catalog/manifest update has committed they are no longer needed.
std::vector<fs::path> stale_backfill_backups(const fs::path& src) {
    std::vector<fs::path> result;
    const fs::path parent = src.parent_path().empty() ? fs::path(".") : src.parent_path();
    const std::string prefix = "." + src.stem().string() + ".filededup_backup.";
    const std::string suffix = src.extension().string();
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(parent, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        if (!suffix.empty() &&
            (name.size() < suffix.size() ||
             name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)) {
            continue;
        }
        std::error_code fec;
        if (entry.is_regular_file(fec) && !fec) result.push_back(entry.path());
    }
    return result;
}

void remove_stale_backfill_backups(const fs::path& src) {
    for (const auto& backup : stale_backfill_backups(src)) {
        std::error_code ec;
        fs::remove(backup, ec);
    }
}

struct BackfillOutcome {
    bool ok = false;
    // True once the original file has been atomically replaced, even when a
    // later step (e.g. stat) failed; callers must not treat the catalog as
    // up to date in that case.
    bool file_replaced = false;
    // Sibling hard-link backup of the original file (same inode as the
    // pre-replace original), created just before the atomic replace. The
    // caller owns it: delete it only after the catalog/manifest update has
    // committed; retain it when the file was replaced but not committed so
    // the original bytes remain recoverable alongside the pending intent.
    fs::path backup_path;
    std::string error;
    uint64_t size_bytes = 0;
    int64_t mtime_ns = 0;
    int64_t ctime_ns = 0;
    bool has_dev_inode = false;
    uint64_t device_id = 0;
    uint64_t inode = 0;
    uint32_t permissions = 0;
    std::string sha256_hex;
};

// Writes the capture date into the file's embedded metadata via ExifTool using
// a sibling temp copy + verification + atomic replace; the original file is
// left untouched on any failure. On success the outcome carries the updated
// identity (stat + full SHA-256 computed from the temp copy before replace).
BackfillOutcome write_capture_date_embedded(const fs::path& src,
                                            const std::string& exif_str,
                                            bool is_video) {
    BackfillOutcome out;
    static std::atomic<unsigned> counter{0};
    const fs::path parent = src.parent_path().empty() ? fs::path(".") : src.parent_path();
    const std::string stem = src.stem().string();
    const std::string ext = src.extension().string();
    fs::path tmp;
    bool found = false;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        // Preserve the extension at the end so ExifTool recognizes the format.
        tmp = parent / ("." + stem + ".filededup_meta." + std::to_string(::getpid()) + "." +
                        std::to_string(counter.fetch_add(1)) + ext);
        std::error_code ec;
        if (!fs::exists(tmp, ec) && !ec) {
            found = true;
            break;
        }
    }
    if (!found) {
        out.error = "could not allocate a unique temporary sibling for '" + src.string() + "'";
        return out;
    }

    std::vector<std::string> args = {"exiftool", "-o", tmp.string(),
                                     "-DateTimeOriginal=" + exif_str};
    if (is_video) {
        args.push_back("-CreateDate=" + exif_str);
        args.push_back("-MediaCreateDate=" + exif_str);
        args.push_back("-TrackCreateDate=" + exif_str);
    } else {
        args.push_back("-CreateDate=" + exif_str);
    }
    args.push_back(src.string());

    const auto proc = filededup::run_process_binary(args);
    std::error_code ec;
    const bool tmp_ok = proc.exit_code == 0 && fs::exists(tmp, ec) && !ec &&
                        fs::file_size(tmp, ec) > 0 && !ec;
    if (!tmp_ok) {
        fs::remove(tmp, ec);
        out.error = "exiftool failed writing '" + src.string() + "'" +
                    (proc.exit_code != 0 ? " (exit " + std::to_string(proc.exit_code) + ")" : "");
        return out;
    }

    // Read back the written date from the temp copy.
    bool chk_ok = false;
    const json chk = exiftool_json_single(
        {"exiftool", "-j", "-n", "-DateTimeOriginal", "-CreateDate", tmp.string()}, chk_ok);
    bool verified = false;
    if (chk_ok) {
        for (const auto* k : {"DateTimeOriginal", "CreateDate"}) {
            if (chk.contains(k) && chk[k].is_string() &&
                chk[k].get<std::string>().compare(0, exif_str.size(), exif_str) == 0) {
                verified = true;
                break;
            }
        }
    }
    if (!verified) {
        fs::remove(tmp, ec);
        out.error = "post-write verification failed for '" + src.string() + "'";
        return out;
    }

    // Hash the temp copy (identical to the final file content).
    std::string hash_err;
    auto hex = filededup::sha256_file_full(tmp, &hash_err);
    if (!hex.has_value()) {
        fs::remove(tmp, ec);
        out.error = "failed to hash written copy of '" + src.string() + "': " + hash_err;
        return out;
    }

    // Preserve the original file's permissions on the replacement.
    {
        std::error_code pec;
        const auto perms = fs::status(src, pec).permissions();
        if (!pec) {
            std::error_code sec;
            fs::permissions(tmp, perms, fs::perm_options::replace, sec);
        }
    }

    // Capture the temp copy's stat before the rename as a fallback: rename
    // preserves the inode, so these values describe the replaced file too.
    struct stat tmp_st{};
    const bool have_tmp_stat = ::stat(tmp.c_str(), &tmp_st) == 0;

    // Keep a recoverable backup of the original until the caller commits the
    // catalog update: a hard link to the original inode (no copy cost, and
    // the atomic rename below cannot leave `src` missing). Falls back to a
    // copy where hard links are unavailable. If neither works, abort before
    // touching the original.
    fs::path backup;
    bool backup_found = false;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        backup = parent / ("." + stem + ".filededup_backup." + std::to_string(::getpid()) + "." +
                           std::to_string(counter.fetch_add(1)) + ext);
        std::error_code bec;
        if (!fs::exists(backup, bec) && !bec) {
            backup_found = true;
            break;
        }
    }
    if (!backup_found) {
        fs::remove(tmp, ec);
        out.error = "could not allocate a unique backup sibling for '" + src.string() + "'";
        return out;
    }
    {
        std::error_code bec;
        fs::create_hard_link(src, backup, bec);
        if (bec) {
            fs::copy_file(src, backup, fs::copy_options::none, bec);
            if (bec) {
                std::error_code rmec;
                fs::remove(backup, rmec);
                fs::remove(tmp, rmec);
                out.error = "failed to create backup of '" + src.string() + "': " + bec.message();
                return out;
            }
        }
    }

    // Atomic replace on the same filesystem.
    fs::rename(tmp, src, ec);
    if (ec) {
        std::error_code rmec;
        fs::remove(tmp, rmec);
        fs::remove(backup, rmec);
        out.error = "atomic replace failed for '" + src.string() + "': " + ec.message();
        return out;
    }
    out.file_replaced = true;
    out.backup_path = backup;
    out.sha256_hex = *hex;

    struct stat st{};
    if (::stat(src.c_str(), &st) != 0) {
        if (!have_tmp_stat) {
            out.error = "stat after replace failed for '" + src.string() + "'";
            return out;  // File is replaced; caller leaves the intent pending.
        }
        st = tmp_st;
    }
    out.ok = true;
    out.size_bytes = static_cast<uint64_t>(st.st_size);
    out.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    out.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
    out.has_dev_inode = true;
    out.device_id = static_cast<uint64_t>(st.st_dev);
    out.inode = static_cast<uint64_t>(st.st_ino);
    out.permissions = static_cast<uint32_t>(st.st_mode & 07777);
    out.sha256_hex = std::move(*hex);
    return out;
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
// Atomically updates the catalog after a backfill write (or when adopting a
// date already present on disk): refreshes the file identity (size/stat and
// full SHA-256 from `outcome`, or recomputed from disk when `outcome` is
// null), sets date_time_original, and either completes the durable intent
// operation `intent_op_id` or appends a Completed audit operation when
// `intent_op_id` is 0. On success `updated_out` (if given) receives the new
// file record so callers can fall through to renaming with the new identity.
bool commit_backfill_to_catalog(filededup::CatalogStore& store,
                                const filededup::CatalogFileRecord& rec,
                                const std::optional<filededup::CatalogMediaMetadata>& meta_rec,
                                const std::string& exif_str, uint64_t intent_op_id,
                                const BackfillOutcome* outcome,
                                filededup::CatalogFileRecord* updated_out,
                                std::string* error_out) {
    filededup::CatalogFileRecord updated = rec;
    std::string sha_hex;
    if (outcome != nullptr) {
        updated.size_bytes = outcome->size_bytes;
        updated.mtime_ns = outcome->mtime_ns;
        updated.ctime_ns = outcome->ctime_ns;
        updated.permissions = outcome->permissions;
        updated.has_dev_inode = outcome->has_dev_inode;
        updated.device_id = outcome->device_id;
        updated.inode = outcome->inode;
        sha_hex = outcome->sha256_hex;
    } else {
        struct stat st{};
        if (::stat(rec.path.c_str(), &st) != 0) {
            if (error_out) *error_out = "stat failed for '" + rec.path + "'";
            return false;
        }
        updated.size_bytes = static_cast<uint64_t>(st.st_size);
        updated.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
        updated.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
        updated.has_dev_inode = true;
        updated.device_id = static_cast<uint64_t>(st.st_dev);
        updated.inode = static_cast<uint64_t>(st.st_ino);
        updated.permissions = static_cast<uint32_t>(st.st_mode & 07777);
        std::string hash_err;
        auto hex = filededup::sha256_file_full(rec.path, &hash_err);
        if (!hex.has_value()) {
            if (error_out) *error_out = "failed to hash '" + rec.path + "': " + hash_err;
            return false;
        }
        sha_hex = *hex;
    }
    auto digest = filededup::sha256_hex_to_raw(sha_hex);
    if (!digest.has_value()) {
        if (error_out) *error_out = "invalid computed SHA-256";
        return false;
    }
    updated.has_full_sha256 = true;
    updated.full_sha256 = *digest;
    updated.hash_state = filededup::HashState::Full;
    if (updated.has_partial_sha256) {
        std::string perr;
        auto partial = filededup::sha256_file_partial(
            fs::path(rec.path), updated.size_bytes, 65536, &perr);
        bool partial_ok = false;
        if (partial.has_value()) {
            auto pd = filededup::sha256_hex_to_raw(*partial);
            if (pd.has_value()) {
                updated.partial_sha256 = *pd;
                partial_ok = true;
            }
        }
        if (!partial_ok) {
            // Never keep a partial digest computed from pre-backfill bytes.
            updated.has_partial_sha256 = false;
            updated.partial_sha256 = filededup::Sha256Digest{};
        }
    }

    filededup::CatalogMediaMetadata new_meta =
        meta_rec.has_value() ? *meta_rec : filededup::CatalogMediaMetadata{};
    new_meta.file_id = rec.file_id;
    const bool date_was_missing = is_missing_capture_date(new_meta.date_time_original);
    new_meta.date_time_original = exif_str;
    new_meta.date_timezone_status = "unknown";
    if (new_meta.raw_source.empty() || new_meta.raw_source == "none") {
        new_meta.raw_source = "exiftool";
    }
    if (new_meta.total_field_count == 0) new_meta.total_field_count = 15;
    if (date_was_missing &&
        new_meta.non_null_field_count < new_meta.total_field_count) {
        ++new_meta.non_null_field_count;
    }

    std::string txn_err;
    const bool txn_ok = store.with_write_txn(
        [&](filededup::CatalogStore::WriteBatch& batch) {
            std::string err;
            if (batch.upsert_file(updated, &err) == 0) {
                txn_err = err;
                return false;
            }
            if (!batch.put_metadata(new_meta, &err)) {
                txn_err = err;
                return false;
            }
            if (intent_op_id != 0) {
                if (!batch.update_operation_status(
                        intent_op_id, filededup::CatalogOperationStatus::Completed,
                        "date_from_filename:" + exif_str, &err)) {
                    txn_err = err;
                    return false;
                }
            } else {
                filededup::CatalogOperation op;
                op.file_id = rec.file_id;
                op.created_at_ns = now_ns();
                op.workflow = "metadata_backfill";
                op.status = filededup::CatalogOperationStatus::Completed;
                op.old_path = rec.path;
                op.new_path = rec.path;
                op.expected_size_bytes = updated.size_bytes;
                op.has_expected_sha256 = true;
                op.expected_sha256 = updated.full_sha256;
                op.reason = "date_from_filename:" + exif_str;
                if (batch.append_operation(op, &err) == 0) {
                    txn_err = err;
                    return false;
                }
            }
            return true;
        },
        &txn_err);
    if (!txn_ok) {
        if (error_out) *error_out = txn_err;
        return false;
    }
    if (updated_out) *updated_out = updated;
    return true;
}

// Marks a metadata_backfill intent and records an error in one transaction.
bool mark_backfill_operation(filededup::CatalogStore& store, uint64_t op_id,
                             uint64_t file_id, filededup::CatalogOperationStatus status,
                             const std::string& message, const std::string& path) {
    std::string err;
    return store.with_write_txn(
        [&](filededup::CatalogStore::WriteBatch& batch) {
            std::string e;
            if (!batch.update_operation_status(op_id, status, message, &e)) return false;
            filededup::CatalogErrorRecord er;
            er.file_id = file_id;
            er.created_at_ns = now_ns();
            er.tool = "file_renamer";
            er.stage = "metadata_backfill";
            er.path = path;
            er.message = message;
            return batch.append_error(er, &e) != 0;
        },
        &err);
}

struct BackfillReconcileSummary {
    std::size_t completed = 0;
    std::size_t failed = 0;
    std::size_t needs_review = 0;
};

// Recovers durable metadata_backfill intents left pending by an interrupted
// earlier run. A file that already carries the intent's date on disk is
// adopted into the catalog; a file still matching the intent's identity was
// never written and the intent is marked Failed; anything else needs review.
// Intents whose outcome cannot yet be determined (exiftool unavailable or a
// failed catalog update) are left pending for the next run.
BackfillReconcileSummary reconcile_metadata_backfill_intents(filededup::CatalogStore& store) {
    BackfillReconcileSummary summary;
    const std::string prefix = "date_from_filename:";
    for (const auto& op : store.get_operations_requiring_recovery()) {
        if (op.workflow != "metadata_backfill") continue;
        const std::string expected =
            op.reason.rfind(prefix, 0) == 0 ? op.reason.substr(prefix.size()) : "";
        auto frec = store.get_file_by_id(op.file_id);
        if (!frec.has_value() || expected.empty()) {
            mark_backfill_operation(store, op.op_id, op.file_id,
                                    filededup::CatalogOperationStatus::NeedsReview,
                                    "recovered: cannot reconcile metadata_backfill intent",
                                    op.old_path);
            ++summary.needs_review;
            continue;
        }
        const auto embedded = inspect_embedded_capture_dates(fs::path(frec->path));
        if (embedded.state == EmbeddedDateState::Present &&
            embedded_dates_match_expected(embedded.values, expected)) {
            std::string commit_err;
            if (commit_backfill_to_catalog(store, *frec, store.get_metadata(op.file_id),
                                           expected, op.op_id, nullptr, nullptr, &commit_err)) {
                // Catalog committed: any pre-replace backup retained by the
                // interrupted run is no longer needed.
                remove_stale_backfill_backups(fs::path(frec->path));
                ++summary.completed;
            } else {
                ++summary.needs_review;  // left pending; next run retries
            }
        } else if (embedded.state == EmbeddedDateState::Unavailable) {
            ++summary.needs_review;  // left pending; next run retries
        } else if (embedded.state == EmbeddedDateState::Present) {
            mark_backfill_operation(store, op.op_id, op.file_id,
                                    filededup::CatalogOperationStatus::NeedsReview,
                                    "recovered: embedded capture date does not match "
                                    "metadata_backfill intent",
                                    frec->path);
            ++summary.needs_review;
        } else {
            std::string id_err;
            if (filededup::verify_file_identity(fs::path(frec->path), op.expected_size_bytes,
                                                op.has_expected_sha256, op.expected_sha256,
                                                &id_err)) {
                if (mark_backfill_operation(store, op.op_id, op.file_id,
                                            filededup::CatalogOperationStatus::Failed,
                                            "recovered: interrupted before metadata write; "
                                            "file unchanged",
                                            frec->path)) {
                    // File is unchanged, so a retained pre-replace backup
                    // (from a crash before the rename) is just a duplicate.
                    remove_stale_backfill_backups(fs::path(frec->path));
                }
                ++summary.failed;
            } else {
                mark_backfill_operation(store, op.op_id, op.file_id,
                                        filededup::CatalogOperationStatus::NeedsReview,
                                        "recovered: file changed since metadata_backfill "
                                        "intent and no embedded capture date found: " + id_err,
                                        frec->path);
                ++summary.needs_review;
            }
        }
    }
    return summary;
}
#endif  // FILEDEDUP_HAVE_CATALOG_STORE

void print_usage() {
    std::cout
        << "Usage: file_renamer [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>          Storage backend (default: lmdb)\n"
        << "  --db <path>                    Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --input <path>                 Inventory manifest for JSON mode\n"
        << "  --metadata <path>              Metadata manifest for JSON mode\n"
        << "  --output <path>                Rename operations manifest for JSON mode\n"
        << "  --suggestions <path>           Missing-date suggestions JSON (default: rename_suggestions.json)\n"
        << "  --date-source <src>            embedded|filesystem-created|filesystem-modified (default: embedded)\n"
        << "  --lowercase                    Lowercase full renamed filename including extension\n"
        << "  --dry-run                      Record planned renames without mutating files\n"
        << "  --fill-date-from-filename      For image/video files with no capture date, infer it from\n"
        << "                                 the filename timestamp and write it into the file's\n"
        << "                                 embedded metadata (ExifTool) and the catalog\n"
        << "  --no-rename                    Do not rename files; with --fill-date-from-filename, only\n"
        << "                                 backfill missing capture dates\n"
        << "  --progress-file <path>         Atomically write live rename progress JSON for monitoring\n"
        << "  --log-level <level>            Log level: debug|info|warn|error (default: info)\n"
        << "  --log-file <path>              Append logs to file\n"
        << "  --no-geo-timezone              Do not resolve timezones from GPS/geolocation metadata\n"
        << "  -h, --help                     Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv = "file_inventory.json";
    std::string meta = "file_metadata.json";
    std::string out = "rename_operations.json";
    std::string suggestions_path = "rename_suggestions.json";
    DateSource date_source = DateSource::Embedded;
    std::string date_source_name = "embedded";
    bool lowercase = false;
    bool dryrun = false;
    bool fill_date_from_filename = false;
    bool no_rename = false;
    std::string progress_path;
    bool no_geo_timezone = false;
    filededup::LogLevel log_level = filededup::LogLevel::Info;
    std::string log_file;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            print_usage();
            return 0;
        } else if (a == "--storage" && i + 1 < argc) {
            const std::string val = argv[++i];
            if (val == "lmdb") storage = StorageMode::Lmdb;
            else if (val == "json") storage = StorageMode::Json;
            else {
                std::cerr << "Invalid --storage value: " << val << " (expected lmdb|json)\n";
                return 2;
            }
        } else if (a == "--db" && i + 1 < argc) {
            db_path = argv[++i];
        } else if (a == "--input" && i + 1 < argc) {
            inv = argv[++i];
        } else if (a == "--metadata" && i + 1 < argc) {
            meta = argv[++i];
        } else if (a == "--output" && i + 1 < argc) {
            out = argv[++i];
        } else if (a == "--suggestions" && i + 1 < argc) {
            suggestions_path = argv[++i];
        } else if (a == "--date-source" && i + 1 < argc) {
            const std::string val = argv[++i];
            date_source_name = val;
            if (val == "embedded") date_source = DateSource::Embedded;
            else if (val == "filesystem-created") date_source = DateSource::FilesystemCreated;
            else if (val == "filesystem-modified") date_source = DateSource::FilesystemModified;
            else {
                std::cerr << "Invalid --date-source value: " << val
                          << " (expected embedded|filesystem-created|filesystem-modified)\n";
                return 2;
            }
        } else if (a == "--lowercase") {
            lowercase = true;
        } else if (a == "--dry-run") {
            dryrun = true;
        } else if (a == "--fill-date-from-filename") {
            fill_date_from_filename = true;
        } else if (a == "--no-rename") {
            no_rename = true;
        } else if (a == "--progress-file") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --progress-file\n"; return 2; }
            progress_path = argv[++i];
        } else if (a == "--log-level") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --log-level\n"; return 2; }
            auto parsed = filededup::parse_log_level(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --log-level value (expected debug|info|warn|error)\n";
                return 2;
            }
            log_level = *parsed;
        } else if (a == "--log-file") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --log-file\n"; return 2; }
            log_file = argv[++i];
        } else if (a == "--no-geo-timezone") {
            no_geo_timezone = true;
        } else {
            std::cerr << "Unknown or incomplete argument: " << a << "\n";
            return 2;
        }
    }

    if (no_rename && !fill_date_from_filename) {
        std::cerr << "--no-rename requires --fill-date-from-filename (a rename-only tool with "
                     "renaming disabled would do nothing)\n";
        return 2;
    }

    filededup::Logger logger;
    logger.set_level(log_level);
    if (!log_file.empty()) {
        std::string log_err;
        if (!logger.set_file(log_file, &log_err)) {
            std::cerr << log_err << "\n";
            return 2;
        }
    }
    filededup::ProgressWriter progress(progress_path, "file_renamer",
                                       filededup::generate_workflow_id(), logger);

    std::shared_ptr<filededup::GeoTimezoneResolver> geo_resolver;
    if (!no_geo_timezone) {
#ifdef FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR
        constexpr std::string_view geo_relative = FILEDEDUP_DATADIR_RELATIVE_TO_BINDIR;
#else
        constexpr std::string_view geo_relative;
#endif
#ifdef FILEDEDUP_DEFAULT_DATADIR
        constexpr std::string_view geo_baked = FILEDEDUP_DEFAULT_DATADIR;
#else
        constexpr std::string_view geo_baked;
#endif
        geo_resolver = filededup::load_default_geo_timezone_resolver(
            argc > 0 ? argv[0] : nullptr, geo_relative, geo_baked);
        if (!geo_resolver) {
            logger.warn("renamer",
                        "Timezone boundary dataset not found; geolocation "
                        "timezone resolution disabled");
        }
    }

    std::string exclude_err;
    const std::vector<std::string> rename_exclude_extensions =
        load_rename_exclude_extensions(argc > 0 ? argv[0] : nullptr, suggestions_path,
                                       &exclude_err);
    if (!exclude_err.empty()) {
        std::cerr << exclude_err << "\n";
        return 2;
    }

    // Appends a geolocation-derived "_P<tz>"/"_N<tz>" suffix to a
    // normalized 19-char date prefix when it has no explicit offset yet.
    const auto append_geo_suffix =
        [&](std::string& dateprefix,
            const std::optional<filededup::GeoCoordinates>& coords) {
            if (!geo_resolver || !coords || dateprefix.size() != 19) return;
            const auto num = [&](std::size_t pos, std::size_t len) {
                return std::stoi(dateprefix.substr(pos, len));
            };
            auto res = geo_resolver->resolve(
                coords->latitude, coords->longitude, num(0, 4), num(5, 2), num(8, 2),
                num(11, 2), num(14, 2), num(17, 2));
            if (res.status == filededup::GeoOffsetStatus::Unique && res.offset) {
                dateprefix += filededup::format_tz_suffix(*res.offset);
            }
        };
    const auto progress_update = [&](std::size_t done, std::size_t total,
                                     const std::string& status,
                                     const std::string& current,
                                     std::size_t errors, bool force) {
        progress.update({
            {"status", status},
            {"counter_label", "Files Processed"},
            {"items_done", done},
            {"items_total", total == 0 && done == 0 ? json(nullptr) : json(total)},
            {"current_label", "Current File"},
            {"current_item", current},
            {"errors", errors},
        }, force);
    };

    if (storage == StorageMode::Lmdb) {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
        std::cerr << "LMDB catalog support is unavailable: rebuild with LMDB installed, "
                  << "or pass --storage json.\n";
        return 2;
#else
        filededup::CatalogStore store;
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
        std::string open_err;
        if (!store.open(db_path, cat_cfg, &open_err)) {
            std::cerr << "Cannot open LMDB catalog '" << db_path << "': " << open_err
                      << ". Initialize it explicitly with: filededup catalog init --db "
                      << db_path << "\n";
            return 1;
        }

        if (fill_date_from_filename && !dryrun) {
            auto ver = filededup::run_process_binary({"exiftool", "-ver"});
            if (ver.exit_code != 0 || ver.stdout_data.empty()) {
                std::cerr << "--fill-date-from-filename requires exiftool on PATH; it was not "
                             "found or failed to run\n";
                return 1;
            }
        }

        if (!dryrun) {
            const auto rec_sum = filededup::reconcile_pending_operations(store, "rename");
            if (rec_sum.completed || rec_sum.needs_review || rec_sum.failed) {
                std::cout << "Reconciled pending rename operations: completed="
                          << rec_sum.completed << ", needs_review=" << rec_sum.needs_review
                          << ", failed=" << rec_sum.failed << "\n";
            }
            const auto bf_sum = reconcile_metadata_backfill_intents(store);
            if (bf_sum.completed || bf_sum.needs_review || bf_sum.failed) {
                std::cout << "Reconciled pending metadata_backfill operations: completed="
                          << bf_sum.completed << ", needs_review=" << bf_sum.needs_review
                          << ", failed=" << bf_sum.failed << "\n";
            }
        }

        std::vector<filededup::CatalogFileRecord> files;
        store.for_each_file([&](const filededup::CatalogFileRecord& rec) {
            files.push_back(rec);
            return true;
        });
        logger.info("renamer", "Starting rename: storage=lmdb files=" +
                                   std::to_string(files.size()) +
                                   " date_source=" + date_source_name +
                                   " dry_run=" + (dryrun ? "true" : "false") +
                                   " lowercase=" + (lowercase ? "true" : "false") +
                                   " fill_date_from_filename=" +
                                   (fill_date_from_filename ? "true" : "false"));
        progress_update(0, files.size(), "renaming", "", 0, true);

        json suggestions = json::array();
        std::size_t renamed = 0, planned = 0, skipped = 0, failed = 0, needs_review = 0;
        std::size_t backfilled = 0, backfill_planned = 0, backfill_skipped = 0, backfill_failed = 0;
        std::size_t processed = 0;

        for (const auto& orig : files) {
            ++processed;
            progress_update(processed, files.size(), "renaming", orig.path,
                            failed + needs_review + backfill_failed, false);
            filededup::CatalogFileRecord rec = orig;
            // Capture date read from the file's embedded tags during Phase A;
            // Phase B uses it as the effective rename date when the catalog
            // has no date (the file's real tag beats the filename timestamp).
            std::optional<std::string> ondisk_date;
            // Set when Phase A replaced the file (or adopted an earlier
            // replacement) but the catalog update did not commit: `rec` is
            // stale, so Phase B must not attempt a rename this run; startup
            // reconciliation adopts the pending intent on the next run.
            bool backfill_uncommitted = false;
            // ---- Phase A: optional capture-date backfill from the filename ----
            if (fill_date_from_filename &&
                (rec.category == filededup::FileCategory::Image ||
                 rec.category == filededup::FileCategory::Video)) {
                bool is_video = false;
                const bool writable = is_writable_media_path(fs::path(rec.path), is_video);
                const std::string stem = fs::path(rec.path).stem().string();
                const auto fname_date = filededup::parse_filename_date(stem);

                std::optional<filededup::CatalogMediaMetadata> meta_rec = store.get_metadata(rec.file_id);
                const bool catalog_date_empty =
                    !meta_rec.has_value() ||
                    is_missing_capture_date(meta_rec->date_time_original);

                if (!catalog_date_empty) {
                    ++backfill_skipped;
                } else {
                    // Read any capture date already embedded on disk (read-only;
                    // also in dry-run so the rename preview is accurate). It is
                    // never overwritten by a filename backfill, and Phase B uses
                    // it as the effective rename date when the catalog has none.
                    const auto embedded =
                        inspect_embedded_capture_dates(fs::path(rec.path));
                    if (embedded.state == EmbeddedDateState::Present) {
                        ondisk_date = first_usable_embedded_date(embedded.values);
                    }
                    const std::string exif_str =
                        fname_date.has_value() ? fname_date->to_exif() : std::string{};
                    if (!fname_date.has_value() || !writable) {
                        ++backfill_skipped;
                    } else if (dryrun) {
                        if (embedded.state == EmbeddedDateState::Present) {
                            ++backfill_skipped;  // real embedded date; Phase B uses it
                        } else {
                            filededup::CatalogOperation plan_op;
                            plan_op.file_id = rec.file_id;
                            plan_op.created_at_ns = now_ns();
                            plan_op.workflow = "metadata_backfill";
                            plan_op.status = filededup::CatalogOperationStatus::Planned;
                            plan_op.old_path = rec.path;
                            plan_op.new_path = rec.path;
                            plan_op.reason = "planned:date_from_filename:" + fname_date->to_exif();
                            store.append_operation(plan_op);
                            ++backfill_planned;
                        }
                    } else if (embedded.state == EmbeddedDateState::Present &&
                               embedded_dates_match_expected(embedded.values, exif_str)) {
                        // The expected date is already on disk: adopt it into
                        // the catalog. This repairs a stale catalog left by an
                        // interrupted earlier backfill (file replaced, catalog
                        // not yet updated) and is a no-op refresh otherwise.
                        filededup::CatalogFileRecord adopted;
                        std::string adopt_err;
                        if (commit_backfill_to_catalog(store, rec, meta_rec, exif_str, 0,
                                                       nullptr, &adopted, &adopt_err)) {
                            ++backfilled;
                            // Catalog committed: a pre-replace backup retained
                            // by an interrupted earlier run is no longer needed.
                            remove_stale_backfill_backups(fs::path(rec.path));
                            rec = adopted;
                        } else {
                            ++backfill_failed;
                            filededup::CatalogErrorRecord er;
                            er.file_id = rec.file_id;
                            er.created_at_ns = now_ns();
                            er.tool = "file_renamer";
                            er.stage = "metadata_backfill";
                            er.path = rec.path;
                            er.message = "catalog update failed: " + adopt_err;
                            store.append_error(er);
                            backfill_uncommitted = true;
                        }
                    } else if (embedded.state != EmbeddedDateState::Absent) {
                        // A different date is already embedded (never overwrite;
                        // Phase B renames by ondisk_date), or exiftool could not
                        // prove absence.
                        ++backfill_skipped;
                    } else {
                        std::string ident_err;
                        if (!filededup::verify_file_identity(rec.path, rec.size_bytes,
                                                             rec.has_full_sha256, rec.full_sha256,
                                                             &ident_err)) {
                            ++backfill_failed;
                            filededup::CatalogErrorRecord er;
                            er.file_id = rec.file_id;
                            er.created_at_ns = now_ns();
                            er.tool = "file_renamer";
                            er.stage = "metadata_backfill";
                            er.path = rec.path;
                            er.message = "File changed on disk since catalog: " + ident_err;
                            store.append_error(er);
                        } else {
                            // Persist a durable intent before mutating the file,
                            // mirroring journaled moves: if the process stops
                            // between the atomic replace and the catalog update,
                            // startup reconciliation adopts the on-disk date
                            // instead of leaving the catalog permanently stale.
                            uint64_t intent_op_id = 0;
                            bool intent_ok = true;
                            std::string intent_err;
                            {
                                filededup::Sha256Digest pre_sha{};
                                if (rec.has_full_sha256) {
                                    pre_sha = rec.full_sha256;
                                } else {
                                    auto hex = filededup::sha256_file_full(rec.path, &intent_err);
                                    auto dig = hex.has_value()
                                                   ? filededup::sha256_hex_to_raw(*hex)
                                                   : std::nullopt;
                                    if (dig.has_value()) {
                                        pre_sha = *dig;
                                    } else {
                                        intent_ok = false;
                                    }
                                }
                                if (intent_ok) {
                                    filededup::CatalogOperation intent;
                                    intent.file_id = rec.file_id;
                                    intent.created_at_ns = now_ns();
                                    intent.workflow = "metadata_backfill";
                                    intent.status = filededup::CatalogOperationStatus::Intent;
                                    intent.old_path = rec.path;
                                    intent.new_path = rec.path;
                                    intent.expected_size_bytes = rec.size_bytes;
                                    intent.has_expected_sha256 = true;
                                    intent.expected_sha256 = pre_sha;
                                    intent.reason = "date_from_filename:" + exif_str;
                                    auto oid = store.append_operation(intent, &intent_err);
                                    if (oid.has_value()) {
                                        intent_op_id = *oid;
                                    } else {
                                        intent_ok = false;
                                    }
                                }
                            }
                            BackfillOutcome result;
                            if (intent_ok) {
                                result = write_capture_date_embedded(rec.path, exif_str, is_video);
                            } else {
                                result.error =
                                    "Failed to record durable backfill intent: " + intent_err;
                            }
                            if (!result.ok) {
                                ++backfill_failed;
                                filededup::CatalogErrorRecord er;
                                er.file_id = rec.file_id;
                                er.created_at_ns = now_ns();
                                er.tool = "file_renamer";
                                er.stage = "metadata_backfill";
                                er.path = rec.path;
                                er.message = result.error;
                                store.append_error(er);
                                if (intent_op_id != 0 && !result.file_replaced) {
                                    // File untouched: close the intent. When the
                                    // file was replaced, leave the intent pending
                                    // (and the backup in place) so startup
                                    // reconciliation can adopt it.
                                    mark_backfill_operation(
                                        store, intent_op_id, rec.file_id,
                                        filededup::CatalogOperationStatus::Failed,
                                        result.error, rec.path);
                                }
                                if (result.file_replaced) backfill_uncommitted = true;
                            } else {
                                filededup::CatalogFileRecord updated = rec;
                                updated.size_bytes = result.size_bytes;
                                updated.mtime_ns = result.mtime_ns;
                                updated.ctime_ns = result.ctime_ns;
                                updated.permissions = result.permissions;
                                updated.has_dev_inode = result.has_dev_inode;
                                updated.device_id = result.device_id;
                                updated.inode = result.inode;
                                auto digest = filededup::sha256_hex_to_raw(result.sha256_hex);
                                if (!digest.has_value()) {
                                    ++backfill_failed;
                                    filededup::CatalogErrorRecord er;
                                    er.file_id = rec.file_id;
                                    er.created_at_ns = now_ns();
                                    er.tool = "file_renamer";
                                    er.stage = "metadata_backfill";
                                    er.path = rec.path;
                                    er.message = "invalid computed SHA-256";
                                    store.append_error(er);
                                    // Intent stays pending and the backup is
                                    // retained for next-run reconciliation.
                                    backfill_uncommitted = true;
                                } else {
                                    updated.has_full_sha256 = true;
                                    updated.full_sha256 = *digest;
                                    updated.hash_state = filededup::HashState::Full;
                                    if (updated.has_partial_sha256) {
                                        std::string perr;
                                        auto partial = filededup::sha256_file_partial(
                                            fs::path(rec.path), updated.size_bytes, 65536, &perr);
                                        if (partial.has_value()) {
                                            auto pd = filededup::sha256_hex_to_raw(*partial);
                                            if (pd.has_value()) updated.partial_sha256 = *pd;
                                        }
                                    }

                                    filededup::CatalogMediaMetadata new_meta =
                                        meta_rec.has_value() ? *meta_rec
                                                             : filededup::CatalogMediaMetadata{};
                                    new_meta.file_id = rec.file_id;
                                    const bool date_was_empty = new_meta.date_time_original.empty();
                                    new_meta.date_time_original = exif_str;
                                    new_meta.date_timezone_status = "unknown";
                                    if (new_meta.raw_source.empty() || new_meta.raw_source == "none") {
                                        new_meta.raw_source = "exiftool";
                                    }
                                    if (new_meta.total_field_count == 0) new_meta.total_field_count = 15;
                                    if (date_was_empty &&
                                        new_meta.non_null_field_count < new_meta.total_field_count) {
                                        ++new_meta.non_null_field_count;
                                    }

                                    std::string txn_err;
                                    const bool txn_ok = store.with_write_txn(
                                        [&](filededup::CatalogStore::WriteBatch& batch) {
                                            std::string err;
                                            if (batch.upsert_file(updated, &err) == 0) {
                                                txn_err = err;
                                                return false;
                                            }
                                            if (!batch.put_metadata(new_meta, &err)) {
                                                txn_err = err;
                                                return false;
                                            }
                                            if (!batch.update_operation_status(
                                                    intent_op_id,
                                                    filededup::CatalogOperationStatus::Completed,
                                                    "date_from_filename:" + exif_str, &err)) {
                                                txn_err = err;
                                                return false;
                                            }
                                            return true;
                                        },
                                        &txn_err);
                                    if (txn_ok) {
                                        ++backfilled;
                                        // Catalog committed: the pre-replace
                                        // backup is no longer needed.
                                        if (!result.backup_path.empty()) {
                                            std::error_code bec;
                                            fs::remove(result.backup_path, bec);
                                        }
                                        // Fall through to Phase B using the updated identity
                                        // so the journaled move verifies the new size/hash.
                                        rec = updated;
                                    } else {
                                    ++backfill_failed;
                                    filededup::CatalogErrorRecord er;
                                    er.file_id = rec.file_id;
                                    er.created_at_ns = now_ns();
                                    er.tool = "file_renamer";
                                    er.stage = "metadata_backfill";
                                    er.path = rec.path;
                                    er.message = "catalog update failed: " + txn_err;
                                    store.append_error(er);
                                    // The transaction rolled back, so the durable
                                    // intent is still pending (backup retained)
                                    // and startup reconciliation will adopt the
                                    // on-disk date.
                                    backfill_uncommitted = true;
                                }
                            }
                        }
                    }
                }
            }
            }

            if (no_rename) continue;
            if (backfill_uncommitted) continue;  // replaced but uncommitted; next run reconciles
            if (is_excluded_extension(fs::path(rec.path), rename_exclude_extensions)) {
                ++skipped;
                continue;
            }

            // ---- Phase B: rename by date ----
            const std::string origname = fs::path(rec.path).filename().string();
            const std::string stem = fs::path(rec.path).stem().string();
            std::string dateprefix;
            std::string fraction;
            bool has_date = false;
            if (date_source == DateSource::Embedded) {
                if (auto meta_rec = store.get_metadata(rec.file_id)) {
                    has_date = normalize_date_string(meta_rec->date_time_original, dateprefix);
                    if (has_date && meta_rec->has_gps) {
                        append_geo_suffix(dateprefix,
                                          filededup::GeoCoordinates{meta_rec->gps_latitude,
                                                                    meta_rec->gps_longitude});
                    }
                }
                if (!has_date && ondisk_date.has_value()) {
                    // No catalog date: the file's own embedded capture date is
                    // authoritative and beats the filename timestamp fallback.
                    has_date = normalize_date_string(*ondisk_date, dateprefix);
                }
                if (auto fm = filededup::find_filename_date_token(stem)) {
                    if (!has_date) {
                        // Fallback: derive the date from a timestamp token in the
                        // filename itself (metadata is still only written with
                        // --fill-date-from-filename).
                        dateprefix = fm->date.to_rename_prefix();
                        fraction = fm->fraction;
                        has_date = true;
                    } else if (fm->date.to_rename_prefix() == dateprefix.substr(0, 19)) {
                        // Metadata matches the filename's timestamp (e.g. just
                        // backfilled or re-running on an already-renamed file);
                        // preserve its fractional seconds in the renamed stem.
                        fraction = fm->fraction;
                    }
                }
            } else if (date_source == DateSource::FilesystemCreated) {
                has_date = format_ns_date(rec.ctime_ns, dateprefix);
            } else {
                has_date = format_ns_date(rec.mtime_ns, dateprefix);
            }

            if (!has_date) {
                std::string cand_date;
                std::string cand_source = "none";
                if (format_ns_date(rec.ctime_ns, cand_date)) {
                    cand_source = "filesystem-created";
                } else if (format_ns_date(rec.mtime_ns, cand_date)) {
                    cand_source = "filesystem-modified";
                }
                suggestions.push_back({
                    {"file_id", rec.file_id},
                    {"path", rec.path},
                    {"reason", "No valid date from selected source: " + date_source_name},
                    {"candidate_name", cand_date.empty() ? json(nullptr)
                                                         : json(build_new_name(cand_date, origname, lowercase))},
                    {"candidate_date_source", cand_source},
                    {"suggestion_only", true}
                });
                filededup::CatalogOperation skip_op;
                skip_op.file_id = rec.file_id;
                skip_op.workflow = "rename";
                skip_op.status = filededup::CatalogOperationStatus::Planned;
                skip_op.old_path = rec.path;
                skip_op.new_path = rec.path;
                skip_op.reason = "skipped:no_usable_date";
                store.append_operation(skip_op);
                ++skipped;
                continue;
            }

            const std::string newstem = build_renamed_stem(stem, dateprefix, fraction);
            std::string newname = newstem + fs::path(origname).extension().string();
            if (lowercase) {
                for (char& c : newname) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
            }
            if (newname == origname) {
                // Already in the target format; renaming again would be a no-op.
                ++skipped;
                continue;
            }
            const std::string dst =
                unique_dest(fs::path(rec.path).parent_path(), newname, fs::path(rec.path));
            const std::string reason = date_source_name + (lowercase ? ";lowercase" : "");
            const auto outcome = filededup::execute_journaled_move(
                store, rec, dst, "rename", reason, dryrun);
            switch (outcome) {
                case filededup::JournalMoveOutcome::Planned: ++planned; break;
                case filededup::JournalMoveOutcome::Completed: ++renamed; break;
                case filededup::JournalMoveOutcome::Failed: ++failed; break;
                case filededup::JournalMoveOutcome::NeedsReview: ++needs_review; break;
            }
            logger.debug("renamer",
                         std::string(outcome == filededup::JournalMoveOutcome::Planned
                                         ? "planned rename: "
                                     : outcome == filededup::JournalMoveOutcome::Completed
                                         ? "renamed: "
                                     : outcome == filededup::JournalMoveOutcome::Failed
                                         ? "rename failed: "
                                         : "rename needs review: ") +
                             rec.path + " -> " + dst);
        }

        if (!suggestions.empty()) {
            json smanifest = {
                {"schema_version", "1.0"},
                {"tool", "file_renamer"},
                {"date_source", date_source_name},
                {"exclude_extensions", rename_exclude_extensions},
                {"suggestions", std::move(suggestions)}
            };
            std::string write_err;
            if (!filededup::write_json_manifest(suggestions_path, smanifest, &write_err)) {
                logger.warn("renamer", "Failed writing suggestions file: " + write_err);
                std::cerr << "Warning: failed writing suggestions file: " << write_err << "\n";
            }
        }

        const std::size_t total_errors = failed + needs_review + backfill_failed;
        progress_update(files.size(), files.size(),
                        total_errors == 0 ? "completed" : "completed_with_errors",
                        "Rename complete", total_errors, true);
        logger.info("renamer",
                    "Rename complete: files=" + std::to_string(files.size()) +
                        " renamed=" + std::to_string(renamed) +
                        " planned=" + std::to_string(planned) +
                        " skipped=" + std::to_string(skipped) +
                        " needs_review=" + std::to_string(needs_review) +
                        " failed=" + std::to_string(failed) +
                        " backfilled=" + std::to_string(backfilled));
        std::cout << "Rename operations: " << files.size()
                  << " (date_source=" << date_source_name
                  << ", lowercase=" << lowercase
                  << ", dry_run=" << dryrun
                  << ", renamed=" << renamed
                  << ", planned=" << planned
                  << ", skipped=" << skipped
                  << ", needs_review=" << needs_review
                  << ", failed=" << failed;
        if (fill_date_from_filename) {
            std::cout << ", backfilled=" << backfilled
                      << ", backfill_planned=" << backfill_planned
                      << ", backfill_skipped=" << backfill_skipped
                      << ", backfill_failed=" << backfill_failed;
        }
        std::cout << ") -> " << db_path << "\n";
        return 0;
#endif
    }

    // JSON mode (--storage json)
    std::ifstream ifs(inv);
    json ij;
    if (ifs) ifs >> ij;
    std::ifstream mfs(meta);
    json mj;
    if (mfs) mfs >> mj;

    std::map<std::string, json> id2meta;
    if (mj.is_object() && mj.contains("files")) {
        for (auto& f : mj["files"]) id2meta[f["file_id"].get<std::string>()] = f;
    }

    if (fill_date_from_filename && !dryrun) {
        auto ver = filededup::run_process_binary({"exiftool", "-ver"});
        if (ver.exit_code != 0 || ver.stdout_data.empty()) {
            std::cerr << "--fill-date-from-filename requires exiftool on PATH; it was not "
                         "found or failed to run\n";
            return 1;
        }
    }

    json ops = json::array();
    json suggestions = json::array();
    // Pre-replace backups retained until the operations manifest is written.
    std::vector<fs::path> retained_backups;
    std::size_t backfilled = 0, backfill_planned = 0, backfill_skipped = 0, backfill_failed = 0;
    const std::size_t json_total =
        (ij.contains("files") && ij["files"].is_array()) ? ij["files"].size() : 0;
    std::size_t json_processed = 0;
    std::size_t rename_failed = 0;
    logger.info("renamer", "Starting rename: storage=json files=" +
                               std::to_string(json_total) +
                               " date_source=" + date_source_name +
                               " dry_run=" + (dryrun ? "true" : "false"));
    progress_update(0, json_total, "renaming", "", 0, true);
    if (ij.contains("files")) {
        for (auto& f : ij["files"]) {
            ++json_processed;
            progress_update(json_processed, json_total, "renaming",
                            f.value("path", ""), backfill_failed + rename_failed, false);
            std::string fid = f["file_id"].get<std::string>();
            std::string path = f["path"].get<std::string>();
            json m = id2meta.count(fid) ? id2meta[fid] : json(nullptr);
            const fs::path p(path);
            // Embedded capture date read during Phase A; Phase B's effective
            // rename date when the JSON metadata has none.
            std::optional<std::string> ondisk_date;

            // ---- Phase A: optional capture-date backfill from the filename ----
            if (fill_date_from_filename) {
                bool is_video = false;
                const bool writable = is_writable_media_path(p, is_video);
                const std::string stem = p.stem().string();
                const auto fname_date = filededup::parse_filename_date(stem);
                std::string cur_meta_date;
                if (m.is_object() && m.contains("metadata") && m["metadata"].is_object() &&
                    m["metadata"].contains("date_time_original") &&
                    m["metadata"]["date_time_original"].is_string()) {
                    cur_meta_date = m["metadata"]["date_time_original"].get<std::string>();
                }
                const bool meta_date_empty = is_missing_capture_date(cur_meta_date);
                if (!meta_date_empty) {
                    ++backfill_skipped;
                } else {
                    // Read any capture date already embedded on disk (read-only;
                    // also in dry-run so the rename preview is accurate). It is
                    // never overwritten by a filename backfill, and Phase B uses
                    // it as the effective rename date when the metadata has none.
                    const auto embedded = inspect_embedded_capture_dates(p);
                    if (embedded.state == EmbeddedDateState::Present) {
                        ondisk_date = first_usable_embedded_date(embedded.values);
                    }
                    const std::string exif_str =
                        fname_date.has_value() ? fname_date->to_exif() : std::string{};
                    if (!fname_date.has_value() || !writable) {
                        ++backfill_skipped;
                    } else if (dryrun) {
                        if (embedded.state == EmbeddedDateState::Present) {
                            ++backfill_skipped;  // real embedded date; Phase B uses it
                        } else {
                            ops.push_back({
                                {"file_id", fid},
                                {"status", "planned"},
                                {"old_path", path},
                                {"new_path", path},
                                {"inferred_date", fname_date->to_exif()},
                                {"metadata_backfill", true}
                            });
                            ++backfill_planned;
                            if (no_rename) continue;
                        }
                    } else if (embedded.state == EmbeddedDateState::Present &&
                        embedded_dates_match_expected(embedded.values, exif_str)) {
                        // The expected date is already on disk (e.g. an earlier
                        // run replaced the file but stopped before writing the
                        // manifest): adopt it instead of skipping forever.
                        std::string hash_err;
                        auto hex = filededup::sha256_file_full(p, &hash_err);
                        ++backfilled;
                        ops.push_back({
                            {"file_id", fid},
                            {"status", "backfilled"},
                            {"old_path", path},
                            {"new_path", path},
                            {"inferred_date", exif_str},
                            {"sha256", hex.has_value() ? *hex : ""},
                            {"recovered", true}
                        });
                        if (!m.is_object()) m = json::object();
                        if (!m.contains("metadata") || !m["metadata"].is_object()) {
                            m["metadata"] = json::object();
                        }
                        m["metadata"]["date_time_original"] = exif_str;
                        id2meta[fid] = m;
                        // A backup retained by an interrupted earlier run is
                        // removed once the operations manifest below commits.
                        for (const auto& stale : stale_backfill_backups(p)) {
                            retained_backups.push_back(stale);
                        }
                        if (no_rename) continue;
                    } else if (embedded.state != EmbeddedDateState::Absent) {
                        ++backfill_skipped;
                    } else {
                        BackfillOutcome result = write_capture_date_embedded(p, exif_str, is_video);
                        if (!result.backup_path.empty()) {
                            retained_backups.push_back(result.backup_path);
                        }
                        if (!result.ok) {
                            ++backfill_failed;
                            ops.push_back({
                                {"file_id", fid},
                                {"status", "failed"},
                                {"old_path", path},
                                {"new_path", path},
                                {"reason", result.error}
                            });
                            continue;
                        }
                        ++backfilled;
                        ops.push_back({
                            {"file_id", fid},
                            {"status", "backfilled"},
                            {"old_path", path},
                            {"new_path", path},
                            {"inferred_date", exif_str},
                            {"sha256", result.sha256_hex}
                        });
                        if (!m.is_object()) m = json::object();
                        if (!m.contains("metadata") || !m["metadata"].is_object()) {
                            m["metadata"] = json::object();
                        }
                        m["metadata"]["date_time_original"] = exif_str;
                        id2meta[fid] = m;
                        if (no_rename) continue;
                    }
                }
            }

            if (no_rename) continue;
            if (is_excluded_extension(p, rename_exclude_extensions)) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "skipped"},
                    {"reason", "Excluded extension: not renamed"}
                });
                continue;
            }

            // ---- Phase B: rename by date ----
            const std::string origname = p.filename().string();
            const std::string stem = p.stem().string();
            std::string dateprefix;
            std::string fraction;
            bool has_date = false;
            if (date_source == DateSource::Embedded) {
                has_date = parse_embedded_date_json(m, dateprefix);
                if (!has_date && ondisk_date.has_value()) {
                    // No metadata date: the file's own embedded capture date
                    // is authoritative over the filename timestamp fallback.
                    has_date = normalize_date_string(*ondisk_date, dateprefix);
                }
                if (auto fm = filededup::find_filename_date_token(stem)) {
                    if (!has_date) {
                        dateprefix = fm->date.to_rename_prefix();
                        fraction = fm->fraction;
                        has_date = true;
                    } else if (fm->date.to_rename_prefix() == dateprefix.substr(0, 19)) {
                        fraction = fm->fraction;
                    }
                }
                if (has_date) {
                    std::optional<filededup::GeoCoordinates> coords;
                    const json* meta_obj = &m;
                    if (m.is_object() && m.contains("metadata") && m["metadata"].is_object()) {
                        meta_obj = &m["metadata"];
                    }
                    if (meta_obj->is_object() && meta_obj->contains("gps_latitude") &&
                        meta_obj->contains("gps_longitude") &&
                        (*meta_obj)["gps_latitude"].is_number() &&
                        (*meta_obj)["gps_longitude"].is_number()) {
                        coords = filededup::GeoCoordinates{
                            (*meta_obj)["gps_latitude"].get<double>(),
                            (*meta_obj)["gps_longitude"].get<double>()};
                    } else if (m.is_object() && m.contains("exif")) {
                        coords = filededup::find_geo_coordinates(m["exif"]);
                    }
                    append_geo_suffix(dateprefix, coords);
                }
            } else if (date_source == DateSource::FilesystemCreated &&
                       f.contains("filesystem") && f["filesystem"].contains("created_time") &&
                       f["filesystem"]["created_time"].is_object()) {
                has_date = normalize_date_string(
                    f["filesystem"]["created_time"].value("value", ""), dateprefix);
            } else if (date_source == DateSource::FilesystemModified &&
                       f.contains("filesystem") && f["filesystem"].contains("modified_time") &&
                       f["filesystem"]["modified_time"].is_object()) {
                has_date = normalize_date_string(
                    f["filesystem"]["modified_time"].value("value", ""), dateprefix);
            }

            if (!has_date) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "skipped"},
                    {"reason", "No valid date from selected source: " + date_source_name}
                });
                suggestions.push_back({
                    {"file_id", fid},
                    {"path", path},
                    {"reason", "No valid date from selected source: " + date_source_name},
                    {"suggestion_only", true}
                });
                continue;
            }
            const std::string newstem = build_renamed_stem(stem, dateprefix, fraction);
            std::string newname = newstem + p.extension().string();
            if (lowercase) {
                for (char& c : newname) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
            }
            if (newname == origname) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "skipped"},
                    {"reason", "Already in the target date-prefixed format"}
                });
                continue;
            }
            const std::string dst = unique_dest(p.parent_path(), newname, p);
            if (dryrun) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "planned"},
                    {"old_path", path},
                    {"new_path", dst},
                    {"metadata_source", date_source_name}
                });
                continue;
            }
            std::error_code ec;
            fs::rename(path, dst, ec);
            json o;
            o["file_id"] = fid;
            o["status"] = ec ? "failed" : "renamed";
            o["old_path"] = path;
            o["new_path"] = dst;
            o["metadata_source"] = date_source_name;
            if (ec) {
                ++rename_failed;
                o["reason"] = ec.message();
            }
            ops.push_back(o);
        }
    }

    if (!suggestions.empty()) {
        json smanifest = {
            {"schema_version", "1.0"},
            {"tool", "file_renamer"},
            {"date_source", date_source_name},
            {"exclude_extensions", rename_exclude_extensions},
            {"suggestions", std::move(suggestions)}
        };
        filededup::write_json_manifest(suggestions_path, smanifest);
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "file_renamer";
    manifest["date_source"] = date_source_name;
    manifest["lowercase"] = lowercase;
    manifest["dry_run"] = dryrun;
    manifest["fill_date_from_filename"] = fill_date_from_filename;
    manifest["no_rename"] = no_rename;
    manifest["backfilled"] = backfilled;
    manifest["backfill_planned"] = backfill_planned;
    manifest["backfill_skipped"] = backfill_skipped;
    manifest["backfill_failed"] = backfill_failed;
    manifest["operations"] = ops;
    std::ofstream ofs(out);
    ofs << manifest.dump(2) << "\n";
    ofs.flush();
    if (ofs.good()) {
        // Manifest committed: pre-replace backups are no longer needed. On
        // failure they are retained so the original bytes stay recoverable
        // (the next run also adopts the on-disk date from the file itself).
        for (const auto& backup : retained_backups) {
            std::error_code bec;
            fs::remove(backup, bec);
        }
    }
    const std::size_t total_errors = backfill_failed + rename_failed;
    progress_update(json_processed, json_total,
                    total_errors == 0 ? "completed" : "completed_with_errors",
                    "Rename complete", total_errors, true);
    logger.info("renamer", "Rename complete: operations=" +
                               std::to_string(ops.size()) +
                               " rename_failed=" + std::to_string(rename_failed) +
                               " backfilled=" + std::to_string(backfilled) +
                               " backfill_failed=" + std::to_string(backfill_failed));
    std::cout << "Rename operations: " << ops.size() << " (lowercase=" << lowercase;
    if (fill_date_from_filename) {
        std::cout << ", backfilled=" << backfilled
                  << ", backfill_planned=" << backfill_planned
                  << ", backfill_skipped=" << backfill_skipped
                  << ", backfill_failed=" << backfill_failed;
    }
    std::cout << ") -> " << out << "\n";
    return 0;
}
