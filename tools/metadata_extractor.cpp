#include "config.hpp"
#include "geo_timezone.hpp"
#include "hashing.hpp"
#include "json.hpp"
#include "json_interface.hpp"
#include "logger.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <unistd.h>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

struct TempFileGuard {
    fs::path path;
    ~TempFileGuard() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
};

struct ExtractionInput {
    uint64_t lmdb_file_id = 0;
    std::string json_file_id;
    std::string path;
    std::string category;
    std::optional<std::string> existing_sha256_hex;
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
    std::optional<filededup::CatalogFileRecord> lmdb_record;
#endif
};

struct ExtractionOutput {
    std::string category;
    bool hash_ok = false;
    std::string sha256_hex;
    std::string hash_error;
    json exif = nullptr;
    json ffprobe = nullptr;
    json meta_json = json::object();
    std::string raw_source = "none";
};

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool parse_positive_size(const std::string& val, std::size_t& out) {
    try {
        std::size_t idx = 0;
        const long long parsed = std::stoll(val, &idx);
        if (idx != val.size() || parsed < 1) return false;
        out = static_cast<std::size_t>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool parse_nonneg_size(const std::string& val, std::size_t& out) {
    try {
        std::size_t idx = 0;
        const long long parsed = std::stoll(val, &idx);
        if (idx != val.size() || parsed < 0) return false;
        out = static_cast<std::size_t>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool is_valid_lower_sha256(const std::string& hex) {
    if (hex.size() != 64) return false;
    for (char ch : hex) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    }
    return true;
}

json get_field(const json& o, const std::vector<std::string>& keys) {
    if (!o.is_object()) return nullptr;
    for (const auto& k : keys) {
        if (o.contains(k) && !o[k].is_null()) return o[k];
    }
    return nullptr;
}

// True when a capture-date JSON value is usable: a non-empty string that is
// not a zero sentinel such as "0000:00:00 00:00:00" (written by
// ffmpeg/ExifTool for "no date"). Mirrors file_renamer's
// is_missing_capture_date so both tools agree on what counts as a date.
bool is_usable_date_value(const json& v) {
    if (!v.is_string()) return false;
    const std::string s = v.get<std::string>();
    if (s.empty()) return false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            if (c != '0') return true;  // any non-zero digit: a real date
        } else if (c != ':' && c != '-' && c != ' ' && c != 'T' && c != 'Z' && c != '.' &&
                   c != '+' && c != '/' && c != ',' && c != 't' && c != 'z') {
            return true;  // real content, not a zero sentinel
        }
    }
    return false;  // all-zero digits (with date separators): no usable date
}

// Returns the first capture-date tag whose value is usable. Unlike
// get_field, zero-sentinel values (e.g. DateTimeOriginal="0000:00:00
// 00:00:00") do not shadow later fallback tags such as CreateDate.
json get_first_usable_date_field(const json& o, const std::vector<std::string>& keys) {
    if (!o.is_object()) return nullptr;
    for (const auto& k : keys) {
        if (o.contains(k) && !o[k].is_null() && is_usable_date_value(o[k])) return o[k];
    }
    return nullptr;
}

// True when a datetime string already carries a UTC offset suffix
// ("+07:00", "-0530", "+7") or a trailing Z designator.
bool has_tz_suffix(const std::string& s) {
    if (s.empty()) return false;
    if (s.back() == 'Z' || s.back() == 'z') return true;
    for (std::size_t i = s.size(); i-- > 10;) {
        if (s[i] == '+' || s[i] == '-') {
            const std::string rest = s.substr(i + 1);
            return !rest.empty() && rest.size() <= 5 &&
                   rest.find_first_not_of("0123456789:") == std::string::npos;
        }
    }
    return false;
}

// Extracts Y/M/D h:m:s components from a capture-datetime string and
// validates them as a real calendar date/time (leap years included).
bool parse_capture_components(const std::string& s, int out6[6]) {
    std::size_t pos = 0;
    for (int f = 0; f < 6; ++f) {
        while (pos < s.size() && !(s[pos] >= '0' && s[pos] <= '9')) ++pos;
        if (pos >= s.size()) return false;
        int v = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            v = v * 10 + (s[pos++] - '0');
            if (v > 100000) return false;
        }
        out6[f] = v;
    }
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (out6[0] % 4 == 0 && out6[0] % 100 != 0) || (out6[0] % 400 == 0);
    if (out6[0] < 1 || out6[0] > 9999 || out6[1] < 1 || out6[1] > 12) return false;
    const int max_day = kDays[out6[1] - 1] + (out6[1] == 2 && leap ? 1 : 0);
    if (out6[2] < 1 || out6[2] > max_day) return false;
    return out6[3] <= 23 && out6[4] <= 59 && out6[5] <= 59;
}

std::string json_to_string_opt(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_number_float()) return std::to_string(v.get<double>());
    return "";
}

std::optional<int64_t> parse_int64_json(const json& v) {
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number_unsigned()) return static_cast<int64_t>(v.get<uint64_t>());
    if (v.is_number_float()) return static_cast<int64_t>(v.get<double>());
    if (v.is_string()) {
        try {
            return std::stoll(v.get<std::string>());
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<double> parse_double_json(const json& v) {
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        try {
            return std::stod(v.get<std::string>());
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<double> parse_frame_rate_json(const json& v) {
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        const auto slash = s.find('/');
        try {
            if (slash != std::string::npos) {
                const double num = std::stod(s.substr(0, slash));
                const double den = std::stod(s.substr(slash + 1));
                if (den != 0.0) return num / den;
                return std::nullopt;
            }
            return std::stod(s);
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::unordered_map<std::string, json> run_exiftool_batch(const std::vector<ExtractionInput>& chunk,
                                                         std::size_t batch_index,
                                                         filededup::Logger& logger) {
    std::unordered_map<std::string, json> exif_map;
    if (chunk.empty()) return exif_map;

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    TempFileGuard guard;
    guard.path = fs::temp_directory_path() /
                 ("filededup_exif_" + std::to_string(::getpid()) + "_" +
                  std::to_string(batch_index) + "_" + std::to_string(stamp) + ".args");
    {
        std::ofstream af(guard.path);
        if (!af.is_open()) {
            logger.warn("metadata", "Failed to create temporary ExifTool argfile: " +
                                    guard.path.string());
            return exif_map;
        }
        for (const auto& item : chunk) {
            af << item.path << "\n";
        }
    }

    auto proc = filededup::run_process_binary({"exiftool", "-j", "-n", "-@", guard.path.string()});
    if (proc.stdout_data.empty()) {
        return exif_map;
    }

    try {
        const std::string out_str(reinterpret_cast<const char*>(proc.stdout_data.data()),
                                  proc.stdout_data.size());
        json exif_arr = json::parse(out_str);
        if (exif_arr.is_array()) {
            for (auto& r : exif_arr) {
                if (r.is_object() && r.contains("SourceFile") && r["SourceFile"].is_string()) {
                    // Materialize the key before moving the element: the
                    // chained `exif_map[r[...].get<std::string>()] = std::move(r)`
                    // form lets the move run before the key read on some
                    // compilers, yielding a null SourceFile and a type_error.
                    const std::string key = r["SourceFile"].get<std::string>();
                    exif_map[key] = std::move(r);
                }
            }
        }
    } catch (const std::exception& ex) {
        logger.warn("metadata", std::string("Failed to parse ExifTool JSON output: ") + ex.what());
    }
    return exif_map;
}

std::vector<ExtractionOutput> extract_chunk(const std::vector<ExtractionInput>& chunk,
                                            std::size_t batch_index,
                                            std::size_t threads,
                                            filededup::Logger& logger,
                                            const filededup::GeoTimezoneResolver* geo_resolver) {
    auto exif_map = run_exiftool_batch(chunk, batch_index, logger);
    std::vector<ExtractionOutput> results(chunk.size());

    filededup::parallel_for(chunk.size(), threads, [&](std::size_t idx) {
        const auto& item = chunk[idx];
        ExtractionOutput out;
        out.category = item.category;

        // Mandatory full SHA-256: reuse valid upstream digest or compute via core/hashing.
        if (item.existing_sha256_hex.has_value() &&
            is_valid_lower_sha256(*item.existing_sha256_hex)) {
            out.hash_ok = true;
            out.sha256_hex = *item.existing_sha256_hex;
        } else {
            std::string hash_err;
            auto computed = filededup::sha256_file_full(item.path, &hash_err);
            if (computed.has_value() && is_valid_lower_sha256(*computed)) {
                out.hash_ok = true;
                out.sha256_hex = std::move(*computed);
            } else {
                out.hash_ok = false;
                out.hash_error = hash_err.empty() ? "SHA-256 computation failed" : hash_err;
            }
        }

        bool has_exif = false;
        auto it = exif_map.find(item.path);
        if (it != exif_map.end()) {
            out.exif = it->second;
            has_exif = out.exif.is_object();
        }

        json meta = json::object();
        if (has_exif) {
            auto w = get_field(out.exif, {"ImageWidth", "ExifImageWidth"});
            auto h = get_field(out.exif, {"ImageHeight", "ExifImageHeight"});
            if (!w.is_null()) meta["width"] = w;
            if (!h.is_null()) meta["height"] = h;
            auto dto = get_first_usable_date_field(out.exif, {"DateTimeOriginal", "CreateDate", "MediaCreateDate", "CreationDate"});
            if (!dto.is_null()) {
                std::string dto_str = json_to_string_opt(dto);
                const auto dto_orig = get_field(out.exif, {"DateTimeOriginal"});
                if (!dto_orig.is_null() && dto_orig == dto && dto_str.size() > 10 &&
                    !has_tz_suffix(dto_str)) {
                    const auto off = get_field(out.exif, {"OffsetTimeOriginal"});
                    if (off.is_string()) {
                        const std::string off_str = off.get<std::string>();
                        if (off_str.size() >= 2 &&
                            (off_str[0] == '+' || off_str[0] == '-')) {
                            dto_str += off_str;
                        }
                    }
                }
                meta["date_time_original"] = dto_str;
            }
            auto make = get_field(out.exif, {"Make"});
            if (!make.is_null()) meta["make"] = make;
            auto model = get_field(out.exif, {"Model"});
            if (!model.is_null()) meta["model"] = model;
            auto dur = get_field(out.exif, {"Duration"});
            if (!dur.is_null()) meta["duration"] = dur;
            auto title = get_field(out.exif, {"Title"});
            if (!title.is_null()) meta["title"] = title;
            auto artist = get_field(out.exif, {"Artist"});
            if (!artist.is_null()) meta["artist"] = artist;
            auto album = get_field(out.exif, {"Album"});
            if (!album.is_null()) meta["album"] = album;
            auto author = get_field(out.exif, {"Author", "Creator"});
            if (!author.is_null()) meta["author"] = author;
        }

        bool has_ffprobe = false;
        if (out.category == "video" || out.category == "audio") {
            auto proc = filededup::run_process_binary({
                "ffprobe", "-v", "quiet", "-print_format", "json",
                "-show_format", "-show_streams", item.path
            });
            if (!proc.stdout_data.empty()) {
                try {
                    const std::string ff_str(
                        reinterpret_cast<const char*>(proc.stdout_data.data()),
                        proc.stdout_data.size());
                    json ff = json::parse(ff_str);
                    if (ff.is_object()) {
                        out.ffprobe = std::move(ff);
                        has_ffprobe = true;
                        if (out.ffprobe.contains("format") && out.ffprobe["format"].is_object()) {
                            const auto& fmt = out.ffprobe["format"];
                            if (fmt.contains("duration") && !fmt["duration"].is_null()) {
                                meta["duration_seconds"] = fmt["duration"];
                            }
                            if (fmt.contains("tags") && fmt["tags"].is_object()) {
                                const auto& tags = fmt["tags"];
                                auto t = get_field(tags, {"title", "TITLE"});
                                if (!t.is_null() && !meta.contains("title")) meta["title"] = t;
                                auto a = get_field(tags, {"artist", "ARTIST"});
                                if (!a.is_null() && !meta.contains("artist")) meta["artist"] = a;
                                auto al = get_field(tags, {"album", "ALBUM"});
                                if (!al.is_null() && !meta.contains("album")) meta["album"] = al;
                            }
                        }
                        if (out.ffprobe.contains("streams") && out.ffprobe["streams"].is_array()) {
                            for (const auto& s : out.ffprobe["streams"]) {
                                if (!s.is_object()) continue;
                                const std::string ctype = s.value("codec_type", "");
                                if (ctype == "video") {
                                    if (s.contains("width")) meta["width"] = s["width"];
                                    if (s.contains("height")) meta["height"] = s["height"];
                                    if (s.contains("codec_name")) meta["video_codec"] = s["codec_name"];
                                    if (s.contains("r_frame_rate")) meta["frame_rate"] = s["r_frame_rate"];
                                }
                                if (ctype == "audio") {
                                    if (s.contains("codec_name")) meta["audio_codec"] = s["codec_name"];
                                    if (s.contains("bit_rate")) meta["audio_bitrate"] = s["bit_rate"];
                                    if (s.contains("sample_rate")) meta["sample_rate"] = s["sample_rate"];
                                }
                            }
                        }
                    }
                } catch (...) {
                    // Ignore malformed ffprobe output; leave out.ffprobe as null.
                }
            }
        }

        if (has_exif && has_ffprobe) out.raw_source = "both";
        else if (has_exif) out.raw_source = "exiftool";
        else if (has_ffprobe) out.raw_source = "ffprobe";
        else out.raw_source = "none";

        // Geolocation: record coordinates found anywhere in the extracted
        // metadata; when the capture datetime has no explicit offset,
        // resolve the historical UTC offset offline from the coordinates.
        {
            const auto coords = filededup::find_geo_coordinates(
                out.exif, out.ffprobe.is_null() ? nullptr : &out.ffprobe);
            if (coords.has_value()) {
                meta["gps_latitude"] = coords->latitude;
                meta["gps_longitude"] = coords->longitude;
                std::string dto_str;
                if (meta.contains("date_time_original") &&
                    meta["date_time_original"].is_string()) {
                    dto_str = meta["date_time_original"].get<std::string>();
                }
                if (geo_resolver != nullptr && geo_resolver->loaded() &&
                    !dto_str.empty() && !has_tz_suffix(dto_str)) {
                    int comps[6] = {};
                    if (parse_capture_components(dto_str, comps)) {
                        auto res = geo_resolver->resolve(
                            coords->latitude, coords->longitude, comps[0], comps[1],
                            comps[2], comps[3], comps[4], comps[5],
                            filededup::gps_utc_epoch_from_exif(out.exif));
                        if (res.status == filededup::GeoOffsetStatus::Unique &&
                            res.offset) {
                            meta["date_time_original"] =
                                dto_str + filededup::format_utc_offset(*res.offset);
                            meta["date_timezone_source"] = "geo";
                            if (!res.zone.empty()) meta["gps_timezone"] = res.zone;
                        } else if (res.status ==
                                   filededup::GeoOffsetStatus::Ambiguous) {
                            meta["date_timezone_source"] = "geo_ambiguous";
                        }
                    }
                }
            }
        }

        out.meta_json = std::move(meta);
        results[idx] = std::move(out);
    });

    return results;
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
filededup::CatalogMediaMetadata build_catalog_metadata(uint64_t file_id,
                                                       const ExtractionOutput& out) {
    filededup::CatalogMediaMetadata m;
    m.file_id = file_id;
    m.raw_source = out.raw_source;
    const auto& mj = out.meta_json;

    uint16_t present = 0;
    constexpr uint16_t kTotalFields = 15;

    if (mj.contains("width")) {
        if (auto v = parse_int64_json(mj["width"])) { m.width = static_cast<int32_t>(*v); ++present; }
    }
    if (mj.contains("height")) {
        if (auto v = parse_int64_json(mj["height"])) { m.height = static_cast<int32_t>(*v); ++present; }
    }
    if (mj.contains("duration_seconds")) {
        if (auto v = parse_double_json(mj["duration_seconds"])) {
            m.has_duration = true;
            m.duration_seconds = *v;
            ++present;
        }
    } else if (mj.contains("duration")) {
        if (auto v = parse_double_json(mj["duration"])) {
            m.has_duration = true;
            m.duration_seconds = *v;
            ++present;
        }
    }
    if (mj.contains("frame_rate")) {
        if (auto v = parse_frame_rate_json(mj["frame_rate"])) {
            m.has_frame_rate = true;
            m.frame_rate = *v;
            ++present;
        }
    }
    if (mj.contains("audio_bitrate")) {
        if (auto v = parse_int64_json(mj["audio_bitrate"])) {
            m.audio_bitrate = *v;
            ++present;
        }
    }
    if (mj.contains("sample_rate")) {
        if (auto v = parse_int64_json(mj["sample_rate"])) {
            m.sample_rate = static_cast<int32_t>(*v);
            ++present;
        }
    }
    if (mj.contains("date_time_original")) {
        m.date_time_original = json_to_string_opt(mj["date_time_original"]);
        if (!m.date_time_original.empty()) {
            const bool utc = m.date_time_original.back() == 'Z' ||
                             m.date_time_original.back() == 'z';
            std::string source;
            if (mj.contains("date_timezone_source") &&
                mj["date_timezone_source"].is_string()) {
                source = mj["date_timezone_source"].get<std::string>();
            }
            if (source == "geo") {
                m.date_timezone_status = "geo";
            } else if (source == "geo_ambiguous") {
                m.date_timezone_status = "geo_ambiguous";
            } else {
                m.date_timezone_status = utc ? "utc"
                                             : (has_tz_suffix(m.date_time_original)
                                                    ? "offset"
                                                    : "unknown");
            }
            ++present;
        }
    }
    if (mj.contains("gps_latitude") && mj.contains("gps_longitude")) {
        if (auto la = parse_double_json(mj["gps_latitude"]),
            lo = parse_double_json(mj["gps_longitude"]); la && lo &&
            filededup::valid_geo_coordinates(*la, *lo)) {
            m.has_gps = true;
            m.gps_latitude = *la;
            m.gps_longitude = *lo;
        }
    }
    if (mj.contains("gps_timezone")) {
        m.gps_timezone = json_to_string_opt(mj["gps_timezone"]);
    }
    if (mj.contains("video_codec")) {
        m.video_codec = json_to_string_opt(mj["video_codec"]);
        if (!m.video_codec.empty()) ++present;
    }
    if (mj.contains("audio_codec")) {
        m.audio_codec = json_to_string_opt(mj["audio_codec"]);
        if (!m.audio_codec.empty()) ++present;
    }
    if (mj.contains("make")) {
        m.camera_make = json_to_string_opt(mj["make"]);
        if (!m.camera_make.empty()) ++present;
    }
    if (mj.contains("model")) {
        m.camera_model = json_to_string_opt(mj["model"]);
        if (!m.camera_model.empty()) ++present;
    }
    if (mj.contains("title")) {
        m.title = json_to_string_opt(mj["title"]);
        if (!m.title.empty()) ++present;
    }
    if (mj.contains("artist")) {
        m.artist = json_to_string_opt(mj["artist"]);
        if (!m.artist.empty()) ++present;
    }
    if (mj.contains("album")) {
        m.album = json_to_string_opt(mj["album"]);
        if (!m.album.empty()) ++present;
    }
    if (mj.contains("author")) {
        m.author = json_to_string_opt(mj["author"]);
        if (!m.author.empty()) ++present;
    }

    m.non_null_field_count = present;
    m.total_field_count = kTotalFields;
    return m;
}
#endif

void print_usage() {
    std::cout
        << "Usage: metadata_extractor [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>    Storage backend (default: lmdb)\n"
        << "  --db <path>              Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --input <path>           Input inventory for JSON mode (default: file_inventory.json)\n"
        << "  --output, --out <path>   Output metadata manifest for JSON mode (default: file_metadata.json)\n"
        << "  --batch-size <N>         Files per extraction chunk (default: 500)\n"
        << "  --threads <N>            Worker threads for hashing and ffprobe (default: 1)\n"
        << "  --max-batches <N>        Stop after N batches for resumable runs (0 = unlimited)\n"
        << "  --store-raw-metadata     Persist raw ExifTool/ffprobe JSON in LMDB metadata_raw DBI\n"
        << "  --no-geo-timezone        Do not resolve timezones from GPS/geolocation metadata\n"
        << "  --log-level <level>      Log level: debug|info|warn|error (default: info)\n"
        << "  --log-file <path>        Append logs to file\n"
        << "  -h, --help               Show this help message\n"
        << "\n"
        << "Note: Full SHA-256 hashing is mandatory for every completed metadata record.\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string input = "file_inventory.json";
    std::string out = "file_metadata.json";
    bool input_provided = false;
    std::size_t batch_size = 500;
    std::size_t threads = 1;
    std::size_t max_batches = 0;
    bool store_raw_metadata = false;
    bool no_geo_timezone = false;
    filededup::LogLevel log_level = filededup::LogLevel::Info;
    std::string log_file;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            print_usage();
            return 0;
        } else if (a == "--storage") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --storage\n"; return 2; }
            const std::string val = argv[++i];
            if (val == "lmdb") storage = StorageMode::Lmdb;
            else if (val == "json") storage = StorageMode::Json;
            else {
                std::cerr << "Invalid --storage value: " << val << " (expected lmdb|json)\n";
                return 2;
            }
        } else if (a == "--db") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --db\n"; return 2; }
            db_path = argv[++i];
        } else if (a == "--input") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --input\n"; return 2; }
            input = argv[++i];
            input_provided = true;
        } else if (a == "--output" || a == "--out") {
            if (i + 1 >= argc) { std::cerr << "Missing value for " << a << "\n"; return 2; }
            out = argv[++i];
        } else if (a == "--batch-size") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --batch-size\n"; return 2; }
            if (!parse_positive_size(argv[++i], batch_size)) {
                std::cerr << "Invalid --batch-size value (must be >= 1)\n";
                return 2;
            }
        } else if (a == "--threads") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --threads\n"; return 2; }
            if (!parse_positive_size(argv[++i], threads)) {
                std::cerr << "Invalid --threads value (must be >= 1)\n";
                return 2;
            }
        } else if (a == "--max-batches") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --max-batches\n"; return 2; }
            if (!parse_nonneg_size(argv[++i], max_batches)) {
                std::cerr << "Invalid --max-batches value (must be >= 0)\n";
                return 2;
            }
        } else if (a == "--store-raw-metadata") {
            store_raw_metadata = true;
        } else if (a == "--no-geo-timezone") {
            no_geo_timezone = true;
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
        } else {
            std::cerr << "Unknown argument: " << a << "\n";
            return 2;
        }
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
            logger.warn("metadata",
                        "Timezone boundary dataset not found; geolocation "
                        "timezone resolution disabled");
        }
    }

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
            logger.error("metadata", "Cannot open LMDB catalog '" + db_path + "': " + open_err +
                                     ". Initialize it explicitly with: filededup catalog init --db " +
                                     db_path);
            return 1;
        }

        std::size_t batches_done = 0;
        std::size_t total_done = 0;
        std::size_t total_errors = 0;

        while (max_batches == 0 || batches_done < max_batches) {
            const auto pending_ids = store.find_files_by_meta_state(
                filededup::MetadataState::Pending, batch_size);
            if (pending_ids.empty()) break;

            std::vector<ExtractionInput> chunk;
            chunk.reserve(pending_ids.size());
            for (uint64_t fid : pending_ids) {
                auto rec = store.get_file_by_id(fid);
                if (!rec.has_value()) continue;
                ExtractionInput item;
                item.lmdb_file_id = fid;
                item.path = rec->path;
                item.category = std::string(filededup::classify_path_category(rec->path));
                if (rec->has_full_sha256 && rec->hash_state == filededup::HashState::Full) {
                    item.existing_sha256_hex = filededup::sha256_raw_to_hex(rec->full_sha256);
                }
                item.lmdb_record = *rec;
                chunk.push_back(std::move(item));
            }
            if (chunk.empty()) break;

            auto outputs = extract_chunk(chunk, batches_done, threads, logger,
                                         geo_resolver.get());
            const int64_t ts_ns = now_ns();
            std::string txn_err;
            const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                for (std::size_t idx = 0; idx < chunk.size(); ++idx) {
                    const uint64_t fid = chunk[idx].lmdb_file_id;
                    const auto& res = outputs[idx];
                    if (!res.hash_ok) {
                        if (chunk[idx].lmdb_record.has_value()) {
                            auto rec = *chunk[idx].lmdb_record;
                            rec.hash_state = filededup::HashState::Error;
                            rec.metadata_state = filededup::MetadataState::Error;
                            rec.has_full_sha256 = false;
                            if (batch.upsert_file(rec, &txn_err) == 0) return false;
                        } else if (!batch.set_meta_state(fid, filededup::MetadataState::Error, &txn_err)) {
                            return false;
                        }
                        filededup::CatalogErrorRecord err_rec;
                        err_rec.file_id = fid;
                        err_rec.created_at_ns = ts_ns;
                        err_rec.tool = "metadata_extractor";
                        err_rec.stage = "hash";
                        err_rec.path = chunk[idx].path;
                        err_rec.message = res.hash_error;
                        if (batch.append_error(err_rec, &txn_err) == 0) return false;
                        continue;
                    }

                    auto raw_digest = filededup::sha256_hex_to_raw(res.sha256_hex);
                    if (!raw_digest.has_value()) {
                        txn_err = "Invalid SHA-256 digest during commit";
                        return false;
                    }
                    if (!batch.set_sha256(fid, *raw_digest, &txn_err)) return false;

                    const auto meta_rec = build_catalog_metadata(fid, res);
                    if (!batch.put_metadata(meta_rec, &txn_err)) return false;

                    if (store_raw_metadata && (!res.exif.is_null() || !res.ffprobe.is_null())) {
                        filededup::CatalogRawMetadata raw;
                        raw.file_id = fid;
                        if (!res.exif.is_null()) {
                            const std::string s = res.exif.dump();
                            raw.exif_blob.assign(s.begin(), s.end());
                        }
                        if (!res.ffprobe.is_null()) {
                            const std::string s = res.ffprobe.dump();
                            raw.ffprobe_blob.assign(s.begin(), s.end());
                        }
                        if (!batch.put_raw_metadata(raw, &txn_err)) return false;
                    }

                    if (!batch.set_meta_state(fid, filededup::MetadataState::Done, &txn_err)) {
                        return false;
                    }
                }
                return true;
            }, &txn_err);
            if (!ok) {
                logger.error("metadata", "LMDB commit failed: " + txn_err);
                return 1;
            }

            for (const auto& res : outputs) {
                if (res.hash_ok) ++total_done;
                else ++total_errors;
            }
            ++batches_done;
            logger.info("metadata", "Batch " + std::to_string(batches_done) +
                                    " complete (done=" + std::to_string(total_done) +
                                    ", errors=" + std::to_string(total_errors) + ")");
        }

        std::cout << "Extracted metadata for " << total_done << " files (" << total_errors
                  << " errors) -> " << db_path << "\n";
        return 0;
#endif
    }

    // JSON mode (--storage json)
    if (!input_provided) {
        std::cout << "No --input provided; using default input file: " << input << "\n";
    }
    json inv;
    std::string read_err;
    if (!filededup::read_json_manifest(input, inv, &read_err)) {
        std::cerr << read_err << "\n";
        return 1;
    }
    if (!inv.is_object() || !inv.contains("files") || !inv["files"].is_array()) {
        std::cerr << "Invalid inventory manifest: missing 'files' array\n";
        return 1;
    }

    json files_out = json::array();
    json errors_out = json::array();
    const auto& inv_files = inv["files"];
    std::size_t batch_idx = 0;
    for (std::size_t offset = 0; offset < inv_files.size(); offset += batch_size) {
        const std::size_t end_idx = std::min(offset + batch_size, inv_files.size());
        std::vector<ExtractionInput> chunk;
        chunk.reserve(end_idx - offset);
        for (std::size_t idx = offset; idx < end_idx; ++idx) {
            const auto& f = inv_files[idx];
            ExtractionInput item;
            item.json_file_id = f.value("file_id", "");
            item.path = f.value("path", "");
            item.category = std::string(filededup::classify_path_category(item.path));
            if (f.contains("sha256") && f["sha256"].is_string()) {
                const std::string h = f["sha256"].get<std::string>();
                if (is_valid_lower_sha256(h)) {
                    item.existing_sha256_hex = h;
                }
            }
            chunk.push_back(std::move(item));
        }

        auto outputs = extract_chunk(chunk, batch_idx++, threads, logger,
                                     geo_resolver.get());
        for (std::size_t idx = 0; idx < chunk.size(); ++idx) {
            const auto& item = chunk[idx];
            const auto& res = outputs[idx];
            json rec;
            rec["file_id"] = item.json_file_id;
            rec["path"] = item.path;
            rec["category"] = res.category;
            rec["exif"] = res.exif;
            if (!res.ffprobe.is_null()) {
                rec["ffprobe"] = res.ffprobe;
            }
            rec["metadata"] = res.meta_json;
            if (res.hash_ok) {
                rec["sha256"] = res.sha256_hex;
                rec["metadata_status"] = "done";
            } else {
                rec["sha256"] = nullptr;
                rec["metadata_status"] = "error";
                rec["error"] = res.hash_error;
                errors_out.push_back({
                    {"file_id", item.json_file_id},
                    {"path", item.path},
                    {"stage", "hash"},
                    {"message", res.hash_error}
                });
            }
            files_out.push_back(std::move(rec));
        }
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "metadata_extractor";
    manifest["files"] = std::move(files_out);
    manifest["errors"] = std::move(errors_out);

    std::string write_err;
    if (!filededup::write_json_manifest(out, manifest, &write_err)) {
        std::cerr << write_err << "\n";
        return 1;
    }
    std::cout << "Extracted metadata for " << manifest["files"].size() << " files -> " << out << "\n";
    return 0;
}
