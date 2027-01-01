#include "catalog_interchange.hpp"

#include <nlohmann/json.hpp>
#include "json_interface.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <ctime>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace filededup {
namespace {

// Records are committed in transactions of this many records, bounding both memory and
// transaction size during import.
constexpr std::size_t kImportBatchRecords = 1000;

constexpr std::size_t kSectionCount = 8;

// Section order is part of the document format. The index also selects the PendingRecord
// alternative, so the two must stay aligned.
constexpr std::array<const char* const, kSectionCount> kSectionNames = {
    "files",
    "metadata",
    "raw_metadata",
    "fingerprints",
    "duplicate_groups",
    "recommendations",
    "operations",
    "errors",
};
constexpr std::span<const char* const> kSectionSpan(kSectionNames);

// --- Errors ---

// Thrown while decoding one record or header field. Always caught at a boundary that turns it
// into a human-readable message naming the offending record and field.
struct CodecError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(const std::string& message) { throw CodecError(message); }

bool set_message(std::string* out, std::string message) {
    if (out) *out = std::move(message);
    return false;
}

// --- Canonical scalar text ---
// 64-bit integers are decimal strings so values above 2^53 survive JSON consumers that parse
// numbers as doubles. Only the canonical spelling is accepted (no sign, no leading zeros).

std::string u64_text(uint64_t v) { return std::to_string(v); }
std::string i64_text(int64_t v) { return std::to_string(v); }

bool parse_u64_text(std::string_view s, uint64_t& out) {
    if (s.empty() || (s.size() > 1 && s.front() == '0')) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    const char* end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, out);
    return ec == std::errc() && ptr == end;
}

bool parse_i64_text(std::string_view s, int64_t& out) {
    const bool negative = !s.empty() && s.front() == '-';
    const std::string_view digits = negative ? s.substr(1) : s;
    if (digits.empty() || (digits.size() > 1 && digits.front() == '0')) return false;
    if (negative && digits == "0") return false;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
    }
    const char* end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, out);
    return ec == std::errc() && ptr == end;
}

bool is_lower_hex_digest(std::string_view s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// --- Base64 blobs (standard alphabet, padded, canonical) ---

constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(const std::vector<uint8_t>& in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t n = (uint32_t{in[i]} << 16) | (uint32_t{in[i + 1]} << 8) | uint32_t{in[i + 2]};
        out += kBase64Alphabet[(n >> 18) & 63u];
        out += kBase64Alphabet[(n >> 12) & 63u];
        out += kBase64Alphabet[(n >> 6) & 63u];
        out += kBase64Alphabet[n & 63u];
    }
    const std::size_t rest = in.size() - i;
    if (rest == 1) {
        const uint32_t n = uint32_t{in[i]} << 16;
        out += kBase64Alphabet[(n >> 18) & 63u];
        out += kBase64Alphabet[(n >> 12) & 63u];
        out += "==";
    } else if (rest == 2) {
        const uint32_t n = (uint32_t{in[i]} << 16) | (uint32_t{in[i + 1]} << 8);
        out += kBase64Alphabet[(n >> 18) & 63u];
        out += kBase64Alphabet[(n >> 12) & 63u];
        out += kBase64Alphabet[(n >> 6) & 63u];
        out += '=';
    }
    return out;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view s) {
    if (s.size() % 4 != 0) return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(s.size() / 4 * 3);
    for (std::size_t i = 0; i < s.size(); i += 4) {
        uint32_t n = 0;
        int pad = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char c = s[i + j];
            if (c == '=') {
                // Padding only appears in the final quartet, in its last one or two positions.
                if (i + 4 != s.size() || j < 2) return std::nullopt;
                ++pad;
                n <<= 6;
                continue;
            }
            if (pad > 0) return std::nullopt;
            const std::size_t value = kBase64Alphabet.find(c);
            if (value == std::string_view::npos) return std::nullopt;
            n = (n << 6) | static_cast<uint32_t>(value);
        }
        out.push_back(static_cast<uint8_t>((n >> 16) & 0xFFu));
        if (pad < 2) out.push_back(static_cast<uint8_t>((n >> 8) & 0xFFu));
        if (pad < 1) out.push_back(static_cast<uint8_t>(n & 0xFFu));
    }
    // Re-encoding rejects non-zero unused bits, so every byte string has exactly one spelling.
    if (base64_encode(out) != s) return std::nullopt;
    return out;
}

json encode_blob(const std::vector<uint8_t>& bytes) {
    return json{{"codec", "base64"}, {"compression", "none"}, {"data", base64_encode(bytes)}};
}

// --- Enum names (stable, lowercase, part of the document contract) ---

constexpr std::array<std::pair<FileCategory, const char*>, 5> kFileCategoryNames = {{
    {FileCategory::Other, "other"},
    {FileCategory::Image, "image"},
    {FileCategory::Video, "video"},
    {FileCategory::Audio, "audio"},
    {FileCategory::Document, "document"},
}};
constexpr std::array<std::pair<ScanStatus, const char*>, 3> kScanStatusNames = {{
    {ScanStatus::Active, "active"},
    {ScanStatus::Missing, "missing"},
    {ScanStatus::Moved, "moved"},
}};
constexpr std::array<std::pair<MetadataState, const char*>, 4> kMetadataStateNames = {{
    {MetadataState::Pending, "pending"},
    {MetadataState::Done, "done"},
    {MetadataState::Error, "error"},
    {MetadataState::Skipped, "skipped"},
}};
constexpr std::array<std::pair<HashState, const char*>, 4> kHashStateNames = {{
    {HashState::Pending, "pending"},
    {HashState::Partial, "partial"},
    {HashState::Full, "full"},
    {HashState::Error, "error"},
}};
constexpr std::array<std::pair<DetectionType, const char*>, 4> kDetectionTypeNames = {{
    {DetectionType::Exact, "exact"},
    {DetectionType::SimilarImage, "similar_image"},
    {DetectionType::SimilarVideo, "similar_video"},
    {DetectionType::SimilarAudio, "similar_audio"},
}};
constexpr std::array<std::pair<RecommendationDecision, const char*>, 3> kDecisionNames = {{
    {RecommendationDecision::Duplicate, "duplicate"},
    {RecommendationDecision::PossibleDuplicate, "possible_duplicate"},
    {RecommendationDecision::Review, "review"},
}};
constexpr std::array<std::pair<MemberAction, const char*>, 3> kMemberActionNames = {{
    {MemberAction::Keep, "keep"},
    {MemberAction::Move, "move"},
    {MemberAction::Review, "review"},
}};

template <typename E, std::size_t N>
std::string enum_name(const std::array<std::pair<E, const char*>, N>& table, E value) {
    for (const auto& [v, name] : table) {
        if (v == value) return name;
    }
    fail("stored enum value " + std::to_string(static_cast<unsigned>(value)) + " has no interchange name");
}

// --- Strict object reader ---
// Rejects unknown fields (JSON Schema additionalProperties: false) and reports every type or
// range error with the record and field path.

void check_keys(const json& object, const std::string& where, std::span<const char* const> allowed) {
    for (const auto& item : object.items()) {
        const bool known = std::any_of(allowed.begin(), allowed.end(),
                                       [&](const char* name) { return item.key() == name; });
        if (!known) fail(where + ": unknown field '" + item.key() + "'");
    }
}

uint64_t count_value(const json& v, const std::string& where) {
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0) return static_cast<uint64_t>(v.get<int64_t>());
    fail(where + " must be a non-negative integer");
}

class Obj {
public:
    Obj(const json& value, std::string where, std::initializer_list<const char*> allowed)
        : value_(value), where_(std::move(where)) {
        if (!value_.is_object()) fail(where_ + " must be a JSON object");
        check_keys(value_, where_, std::span<const char* const>(allowed.begin(), allowed.size()));
    }

    std::string field(const char* key) const { return where_ + "." + key; }

    const json& raw(const char* key) const {
        const auto it = value_.find(key);
        if (it == value_.end()) fail(where_ + ": missing field '" + key + "'");
        return *it;
    }

    std::string str(const char* key) const {
        const json& v = raw(key);
        if (!v.is_string()) fail(field(key) + " must be a string");
        return v.get<std::string>();
    }

    bool flag(const char* key) const {
        const json& v = raw(key);
        if (!v.is_boolean()) fail(field(key) + " must be a boolean");
        return v.get<bool>();
    }

    uint64_t u64(const char* key) const {
        const std::string s = str(key);
        uint64_t out = 0;
        if (!parse_u64_text(s, out)) fail(field(key) + " must be an unsigned decimal string, got '" + s + "'");
        return out;
    }

    int64_t i64(const char* key) const {
        const std::string s = str(key);
        int64_t out = 0;
        if (!parse_i64_text(s, out)) fail(field(key) + " must be a signed decimal string, got '" + s + "'");
        return out;
    }

    int64_t integer(const char* key) const {
        const json& v = raw(key);
        if (v.is_number_unsigned()) {
            const uint64_t u = v.get<uint64_t>();
            if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return static_cast<int64_t>(u);
        } else if (v.is_number_integer()) {
            return v.get<int64_t>();
        }
        fail(field(key) + " must be an integer");
    }

    int32_t i32(const char* key) const {
        const int64_t v = integer(key);
        if (v < std::numeric_limits<int32_t>::min() || v > std::numeric_limits<int32_t>::max()) {
            fail(field(key) + " is out of range");
        }
        return static_cast<int32_t>(v);
    }

    uint32_t u32(const char* key) const {
        const int64_t v = integer(key);
        if (v < 0 || v > std::numeric_limits<uint32_t>::max()) fail(field(key) + " is out of range");
        return static_cast<uint32_t>(v);
    }

    uint16_t u16(const char* key) const {
        const int64_t v = integer(key);
        if (v < 0 || v > std::numeric_limits<uint16_t>::max()) fail(field(key) + " is out of range");
        return static_cast<uint16_t>(v);
    }

    uint64_t count(const char* key) const { return count_value(raw(key), field(key)); }

    double f64(const char* key) const {
        const json& v = raw(key);
        if (!v.is_number()) fail(field(key) + " must be a number");
        const double d = v.get<double>();
        if (!std::isfinite(d)) fail(field(key) + " must be finite");
        return d;
    }

    Sha256Digest digest(const char* key) const {
        const std::string s = str(key);
        if (!is_lower_hex_digest(s)) fail(field(key) + " must be 64 lowercase hex characters");
        return *sha256_hex_to_raw(s);
    }

    std::vector<uint8_t> blob(const char* key) const {
        Obj b(raw(key), field(key), {"codec", "compression", "data"});
        if (b.str("codec") != "base64") fail(b.field("codec") + " must be \"base64\"");
        if (b.str("compression") != "none") fail(b.field("compression") + " must be \"none\"");
        const auto bytes = base64_decode(b.str("data"));
        if (!bytes) fail(b.field("data") + " is not canonical Base64");
        return *bytes;
    }

    const json& array(const char* key) const {
        const json& v = raw(key);
        if (!v.is_array()) fail(field(key) + " must be an array");
        return v;
    }

    template <typename E, std::size_t N>
    E named(const char* key, const std::array<std::pair<E, const char*>, N>& table) const {
        const std::string s = str(key);
        for (const auto& [v, name] : table) {
            if (s == name) return v;
        }
        fail(field(key) + " has unknown value '" + s + "'");
    }

private:
    const json& value_;
    std::string where_;
};

std::vector<uint64_t> u64_array(const json& array, const std::string& where) {
    std::vector<uint64_t> out;
    out.reserve(array.size());
    for (std::size_t i = 0; i < array.size(); ++i) {
        const std::string at = where + "[" + std::to_string(i) + "]";
        const json& item = array[i];
        if (!item.is_string()) fail(at + " must be a string");
        uint64_t value = 0;
        if (!parse_u64_text(item.get_ref<const std::string&>(), value)) {
            fail(at + " must be an unsigned decimal string");
        }
        out.push_back(value);
    }
    return out;
}

uint64_t primary_id(const Obj& o, const char* key) {
    const uint64_t id = o.u64(key);
    if (id == 0) fail(o.field(key) + " must be non-zero");
    return id;
}

double finite_number(double v, const char* name) {
    if (!std::isfinite(v)) fail(std::string(name) + " is not a finite number");
    return v;
}

// --- Record encoders and decoders ---
// Every optional value is written with an explicit has_* flag and its value is always present,
// so "absent", "zero", and "empty" are distinct without relying on null.

json enc_file(const CatalogFileRecord& r) {
    json j = json::object();
    j["file_id"] = u64_text(r.file_id);
    j["path"] = r.path;
    j["size_bytes"] = u64_text(r.size_bytes);
    j["has_dev_inode"] = r.has_dev_inode;
    j["device_id"] = u64_text(r.device_id);
    j["inode"] = u64_text(r.inode);
    j["mtime_ns"] = i64_text(r.mtime_ns);
    j["ctime_ns"] = i64_text(r.ctime_ns);
    j["has_birth_time"] = r.has_birth_time;
    j["permissions"] = r.permissions;
    j["category"] = enum_name(kFileCategoryNames, r.category);
    j["scan_status"] = enum_name(kScanStatusNames, r.scan_status);
    j["metadata_state"] = enum_name(kMetadataStateNames, r.metadata_state);
    j["hash_state"] = enum_name(kHashStateNames, r.hash_state);
    j["has_full_sha256"] = r.has_full_sha256;
    j["full_sha256"] = sha256_raw_to_hex(r.full_sha256);
    j["has_partial_sha256"] = r.has_partial_sha256;
    j["partial_sha256"] = sha256_raw_to_hex(r.partial_sha256);
    j["has_phash"] = r.has_phash;
    j["phash"] = u64_text(r.phash);
    j["has_dhash"] = r.has_dhash;
    j["dhash"] = u64_text(r.dhash);
    return j;
}

CatalogFileRecord dec_file(const json& value, const std::string& where) {
    Obj o(value, where,
          {"file_id", "path", "size_bytes", "has_dev_inode", "device_id", "inode", "mtime_ns", "ctime_ns",
           "has_birth_time", "permissions", "category", "scan_status", "metadata_state", "hash_state",
           "has_full_sha256", "full_sha256", "has_partial_sha256", "partial_sha256", "has_phash", "phash",
           "has_dhash", "dhash"});
    CatalogFileRecord r;
    r.file_id = primary_id(o, "file_id");
    r.path = o.str("path");
    if (r.path.empty()) fail(o.field("path") + " must not be empty");
    r.size_bytes = o.u64("size_bytes");
    r.has_dev_inode = o.flag("has_dev_inode");
    r.device_id = o.u64("device_id");
    r.inode = o.u64("inode");
    r.mtime_ns = o.i64("mtime_ns");
    r.ctime_ns = o.i64("ctime_ns");
    // has_birth_time was added after schema_version 1.0 exports shipped;
    // older exports lack it. Default to false (birth time unknown, so
    // ctime_ns is not treated as a genuine creation time) rather than
    // rejecting restorable backups.
    if (value.contains("has_birth_time")) r.has_birth_time = o.flag("has_birth_time");
    r.permissions = o.u32("permissions");
    r.category = o.named("category", kFileCategoryNames);
    r.scan_status = o.named("scan_status", kScanStatusNames);
    r.metadata_state = o.named("metadata_state", kMetadataStateNames);
    r.hash_state = o.named("hash_state", kHashStateNames);
    r.has_full_sha256 = o.flag("has_full_sha256");
    r.full_sha256 = o.digest("full_sha256");
    r.has_partial_sha256 = o.flag("has_partial_sha256");
    r.partial_sha256 = o.digest("partial_sha256");
    r.has_phash = o.flag("has_phash");
    r.phash = o.u64("phash");
    r.has_dhash = o.flag("has_dhash");
    r.dhash = o.u64("dhash");
    return r;
}

json enc_metadata(const CatalogMediaMetadata& m) {
    json j = json::object();
    j["file_id"] = u64_text(m.file_id);
    j["width"] = m.width;
    j["height"] = m.height;
    j["has_duration"] = m.has_duration;
    j["duration_seconds"] = finite_number(m.duration_seconds, "duration_seconds");
    j["has_frame_rate"] = m.has_frame_rate;
    j["frame_rate"] = finite_number(m.frame_rate, "frame_rate");
    j["audio_bitrate"] = i64_text(m.audio_bitrate);
    j["sample_rate"] = m.sample_rate;
    j["non_null_field_count"] = m.non_null_field_count;
    j["total_field_count"] = m.total_field_count;
    j["raw_source"] = m.raw_source;
    j["date_time_original"] = m.date_time_original;
    j["date_timezone_status"] = m.date_timezone_status;
    j["video_codec"] = m.video_codec;
    j["audio_codec"] = m.audio_codec;
    j["camera_make"] = m.camera_make;
    j["camera_model"] = m.camera_model;
    j["title"] = m.title;
    j["artist"] = m.artist;
    j["album"] = m.album;
    j["author"] = m.author;
    j["has_gps"] = m.has_gps;
    j["gps_latitude"] = finite_number(m.gps_latitude, "gps_latitude");
    j["gps_longitude"] = finite_number(m.gps_longitude, "gps_longitude");
    j["gps_timezone"] = m.gps_timezone;
    return j;
}

CatalogMediaMetadata dec_metadata(const json& value, const std::string& where) {
    Obj o(value, where,
          {"file_id", "width", "height", "has_duration", "duration_seconds", "has_frame_rate", "frame_rate",
           "audio_bitrate", "sample_rate", "non_null_field_count", "total_field_count", "raw_source",
           "date_time_original", "date_timezone_status", "video_codec", "audio_codec", "camera_make",
           "camera_model", "title", "artist", "album", "author",
           "has_gps", "gps_latitude", "gps_longitude", "gps_timezone"});
    CatalogMediaMetadata m;
    m.file_id = primary_id(o, "file_id");
    m.width = o.i32("width");
    m.height = o.i32("height");
    m.has_duration = o.flag("has_duration");
    m.duration_seconds = o.f64("duration_seconds");
    m.has_frame_rate = o.flag("has_frame_rate");
    m.frame_rate = o.f64("frame_rate");
    m.audio_bitrate = o.i64("audio_bitrate");
    m.sample_rate = o.i32("sample_rate");
    m.non_null_field_count = o.u16("non_null_field_count");
    m.total_field_count = o.u16("total_field_count");
    m.raw_source = o.str("raw_source");
    m.date_time_original = o.str("date_time_original");
    m.date_timezone_status = o.str("date_timezone_status");
    m.video_codec = o.str("video_codec");
    m.audio_codec = o.str("audio_codec");
    m.camera_make = o.str("camera_make");
    m.camera_model = o.str("camera_model");
    m.title = o.str("title");
    m.artist = o.str("artist");
    m.album = o.str("album");
    m.author = o.str("author");
    // Geolocation fields are optional for backward compatibility with
    // interchange documents exported before they existed.
    if (value.contains("has_gps")) m.has_gps = o.flag("has_gps");
    if (value.contains("gps_latitude")) m.gps_latitude = o.f64("gps_latitude");
    if (value.contains("gps_longitude")) m.gps_longitude = o.f64("gps_longitude");
    if (value.contains("gps_timezone")) m.gps_timezone = o.str("gps_timezone");
    return m;
}

json enc_raw(const CatalogRawMetadata& r) {
    json j = json::object();
    j["file_id"] = u64_text(r.file_id);
    j["exif_blob"] = encode_blob(r.exif_blob);
    j["ffprobe_blob"] = encode_blob(r.ffprobe_blob);
    return j;
}

CatalogRawMetadata dec_raw(const json& value, const std::string& where) {
    Obj o(value, where, {"file_id", "exif_blob", "ffprobe_blob"});
    CatalogRawMetadata r;
    r.file_id = primary_id(o, "file_id");
    r.exif_blob = o.blob("exif_blob");
    r.ffprobe_blob = o.blob("ffprobe_blob");
    return r;
}

json enc_fingerprints(const CatalogFingerprints& fp) {
    json frames = json::array();
    for (uint64_t h : fp.frame_phashes) frames.push_back(u64_text(h));
    json j = json::object();
    j["file_id"] = u64_text(fp.file_id);
    j["extracted_at_ns"] = i64_text(fp.extracted_at_ns);
    j["frame_phashes"] = std::move(frames);
    j["audio_fp"] = encode_blob(fp.audio_fp);
    return j;
}

CatalogFingerprints dec_fingerprints(const json& value, const std::string& where) {
    Obj o(value, where, {"file_id", "extracted_at_ns", "frame_phashes", "audio_fp"});
    CatalogFingerprints fp;
    fp.file_id = primary_id(o, "file_id");
    fp.extracted_at_ns = o.i64("extracted_at_ns");
    fp.frame_phashes = u64_array(o.array("frame_phashes"), o.field("frame_phashes"));
    fp.audio_fp = o.blob("audio_fp");
    return fp;
}

json enc_group(const CatalogDuplicateGroup& g) {
    json members = json::array();
    for (uint64_t id : g.member_file_ids) members.push_back(u64_text(id));
    json j = json::object();
    j["group_id"] = u64_text(g.group_id);
    j["detection_type"] = enum_name(kDetectionTypeNames, g.detection_type);
    j["exact_confidence"] = g.exact_confidence;
    j["auto_move_eligible"] = g.auto_move_eligible;
    j["similarity_score"] = finite_number(g.similarity_score, "similarity_score");
    j["matching_algorithm"] = g.matching_algorithm;
    j["member_file_ids"] = std::move(members);
    j["details_json"] = g.details_json;
    return j;
}

CatalogDuplicateGroup dec_group(const json& value, const std::string& where) {
    Obj o(value, where,
          {"group_id", "detection_type", "exact_confidence", "auto_move_eligible", "similarity_score",
           "matching_algorithm", "member_file_ids", "details_json"});
    CatalogDuplicateGroup g;
    g.group_id = primary_id(o, "group_id");
    g.detection_type = o.named("detection_type", kDetectionTypeNames);
    g.exact_confidence = o.flag("exact_confidence");
    g.auto_move_eligible = o.flag("auto_move_eligible");
    g.similarity_score = o.f64("similarity_score");
    g.matching_algorithm = o.str("matching_algorithm");
    g.member_file_ids = u64_array(o.array("member_file_ids"), o.field("member_file_ids"));
    for (std::size_t i = 0; i < g.member_file_ids.size(); ++i) {
        if (g.member_file_ids[i] == 0) fail(o.field("member_file_ids") + " must not contain 0");
    }
    g.details_json = o.str("details_json");
    return g;
}

json enc_recommendation(const CatalogRecommendation& r) {
    json scores = json::array();
    for (const auto& s : r.scores) {
        json item = json::object();
        item["file_id"] = u64_text(s.file_id);
        item["action"] = enum_name(kMemberActionNames, s.action);
        item["score"] = s.score;
        scores.push_back(std::move(item));
    }
    json reasons = json::array();
    for (const auto& reason : r.reasons) reasons.push_back(reason);
    json j = json::object();
    j["group_id"] = u64_text(r.group_id);
    j["keep_file_id"] = u64_text(r.keep_file_id);
    j["decision"] = enum_name(kDecisionNames, r.decision);
    j["scores"] = std::move(scores);
    j["reasons"] = std::move(reasons);
    return j;
}

CatalogRecommendation dec_recommendation(const json& value, const std::string& where) {
    Obj o(value, where, {"group_id", "keep_file_id", "decision", "scores", "reasons"});
    CatalogRecommendation r;
    r.group_id = primary_id(o, "group_id");
    // Zero means "no keeper recommended", matching the store's default.
    r.keep_file_id = o.u64("keep_file_id");
    r.decision = o.named("decision", kDecisionNames);

    const json& scores = o.array("scores");
    for (std::size_t i = 0; i < scores.size(); ++i) {
        const std::string at = o.field("scores") + "[" + std::to_string(i) + "]";
        Obj s(scores[i], at, {"file_id", "action", "score"});
        CatalogMemberScore score;
        score.file_id = primary_id(s, "file_id");
        score.action = s.named("action", kMemberActionNames);
        score.score = s.i32("score");
        r.scores.push_back(score);
    }

    const json& reasons = o.array("reasons");
    for (std::size_t i = 0; i < reasons.size(); ++i) {
        const std::string at = o.field("reasons") + "[" + std::to_string(i) + "]";
        if (!reasons[i].is_string()) fail(at + " must be a string");
        r.reasons.push_back(reasons[i].get<std::string>());
    }
    return r;
}

json enc_operation(const CatalogOperation& op) {
    json j = json::object();
    j["op_id"] = u64_text(op.op_id);
    j["file_id"] = u64_text(op.file_id);
    j["created_at_ns"] = i64_text(op.created_at_ns);
    j["workflow"] = op.workflow;
    j["status"] = std::string(catalog_operation_status_name(op.status));
    j["old_path"] = op.old_path;
    j["new_path"] = op.new_path;
    j["expected_size_bytes"] = u64_text(op.expected_size_bytes);
    j["has_expected_sha256"] = op.has_expected_sha256;
    j["expected_sha256"] = sha256_raw_to_hex(op.expected_sha256);
    j["reason"] = op.reason;
    return j;
}

CatalogOperation dec_operation(const json& value, const std::string& where) {
    Obj o(value, where,
          {"op_id", "file_id", "created_at_ns", "workflow", "status", "old_path", "new_path",
           "expected_size_bytes", "has_expected_sha256", "expected_sha256", "reason"});
    CatalogOperation op;
    op.op_id = primary_id(o, "op_id");
    op.file_id = primary_id(o, "file_id");
    op.created_at_ns = o.i64("created_at_ns");
    op.workflow = o.str("workflow");
    if (op.workflow.empty()) fail(o.field("workflow") + " must not be empty");
    const std::string status = o.str("status");
    const auto parsed = catalog_operation_status_from_name(status);
    if (!parsed) fail(o.field("status") + " has unknown value '" + status + "'");
    op.status = *parsed;
    op.old_path = o.str("old_path");
    op.new_path = o.str("new_path");
    op.expected_size_bytes = o.u64("expected_size_bytes");
    op.has_expected_sha256 = o.flag("has_expected_sha256");
    op.expected_sha256 = o.digest("expected_sha256");
    op.reason = o.str("reason");
    return op;
}

json enc_error(const CatalogErrorRecord& e) {
    json j = json::object();
    j["err_id"] = u64_text(e.err_id);
    j["file_id"] = u64_text(e.file_id);
    j["created_at_ns"] = i64_text(e.created_at_ns);
    j["tool"] = e.tool;
    j["stage"] = e.stage;
    j["path"] = e.path;
    j["message"] = e.message;
    return j;
}

CatalogErrorRecord dec_error(const json& value, const std::string& where) {
    Obj o(value, where, {"err_id", "file_id", "created_at_ns", "tool", "stage", "path", "message"});
    CatalogErrorRecord e;
    e.err_id = primary_id(o, "err_id");
    e.file_id = o.u64("file_id");  // zero: not tied to a file
    e.created_at_ns = o.i64("created_at_ns");
    e.tool = o.str("tool");
    e.stage = o.str("stage");
    e.path = o.str("path");
    e.message = o.str("message");
    return e;
}

// --- Import staging ---

using PendingRecord = std::variant<CatalogFileRecord, CatalogMediaMetadata, CatalogRawMetadata,
                                   CatalogFingerprints, CatalogDuplicateGroup, CatalogRecommendation,
                                   CatalogOperation, CatalogErrorRecord>;

PendingRecord decode_record(std::size_t section, const json& value, const std::string& where) {
    switch (section) {
        case 0: return dec_file(value, where);
        case 1: return dec_metadata(value, where);
        case 2: return dec_raw(value, where);
        case 3: return dec_fingerprints(value, where);
        case 4: return dec_group(value, where);
        case 5: return dec_recommendation(value, where);
        case 6: return dec_operation(value, where);
        case 7: return dec_error(value, where);
        default: break;
    }
    fail("internal error: unknown record section");
}

uint64_t record_id(const PendingRecord& p) {
    switch (p.index()) {
        case 0: return std::get<0>(p).file_id;
        case 1: return std::get<1>(p).file_id;
        case 2: return std::get<2>(p).file_id;
        case 3: return std::get<3>(p).file_id;
        case 4: return std::get<4>(p).group_id;
        case 5: return std::get<5>(p).group_id;
        case 6: return std::get<6>(p).op_id;
        default: return std::get<7>(p).err_id;
    }
}

std::string describe_record(const PendingRecord& p) {
    return std::string(kSectionNames[p.index()]) + " id " + u64_text(record_id(p));
}

bool require_absent(const CatalogStore::WriteBatch& b, CatalogTable table, uint64_t id, std::string* err) {
    if (!b.contains(table, id)) return true;
    return set_message(err, "duplicate primary id " + u64_text(id));
}

bool require_file(const CatalogStore::WriteBatch& b, uint64_t file_id, std::string* err) {
    if (b.contains(CatalogTable::Files, file_id)) return true;
    return set_message(err, "references file_id " + u64_text(file_id) + ", which is not in the catalog");
}

// Writes one decoded record through the store's own mutators so secondary indexes and
// invariants are maintained exactly as for live writes.
bool apply_record(CatalogStore::WriteBatch& b, const PendingRecord& pending, std::string* err) {
    switch (pending.index()) {
        case 0: {
            const auto& r = std::get<0>(pending);
            return require_absent(b, CatalogTable::Files, r.file_id, err) && b.upsert_file(r, err) != 0;
        }
        case 1: {
            const auto& m = std::get<1>(pending);
            return require_absent(b, CatalogTable::Metadata, m.file_id, err) &&
                   require_file(b, m.file_id, err) && b.put_metadata(m, err);
        }
        case 2: {
            const auto& r = std::get<2>(pending);
            return require_absent(b, CatalogTable::RawMetadata, r.file_id, err) &&
                   require_file(b, r.file_id, err) && b.put_raw_metadata(r, err);
        }
        case 3: {
            const auto& fp = std::get<3>(pending);
            return require_absent(b, CatalogTable::Fingerprints, fp.file_id, err) &&
                   require_file(b, fp.file_id, err) && b.put_fingerprints(fp, err);
        }
        case 4: {
            const auto& g = std::get<4>(pending);
            if (!require_absent(b, CatalogTable::DuplicateGroups, g.group_id, err)) return false;
            for (uint64_t member : g.member_file_ids) {
                if (!require_file(b, member, err)) return false;
            }
            return b.put_duplicate_group(g, err) != 0;
        }
        case 5: {
            const auto& r = std::get<5>(pending);
            if (!require_absent(b, CatalogTable::Recommendations, r.group_id, err)) return false;
            if (r.keep_file_id != 0 && !require_file(b, r.keep_file_id, err)) return false;
            for (const auto& s : r.scores) {
                if (!require_file(b, s.file_id, err)) return false;
            }
            return b.put_recommendation(r, err);
        }
        case 6: {
            const auto& op = std::get<6>(pending);
            return require_absent(b, CatalogTable::Operations, op.op_id, err) &&
                   require_file(b, op.file_id, err) && b.append_operation(op, err) != 0;
        }
        default: {
            const auto& e = std::get<7>(pending);
            if (!require_absent(b, CatalogTable::Errors, e.err_id, err)) return false;
            if (e.file_id != 0 && !require_file(b, e.file_id, err)) return false;
            return b.append_error(e, err) != 0;
        }
    }
}

uint64_t& section_count(CatalogRecordCounts& counts, std::size_t section) {
    switch (section) {
        case 0: return counts.files;
        case 1: return counts.metadata;
        case 2: return counts.raw_metadata;
        case 3: return counts.fingerprints;
        case 4: return counts.duplicate_groups;
        case 5: return counts.recommendations;
        case 6: return counts.operations;
        default: return counts.errors;
    }
}

bool is_reserved_meta_key(std::string_view key) {
    return key == kCatalogMetaSchemaVersion || key == kCatalogMetaNextFileId ||
           key == kCatalogMetaNextGroupId || key == kCatalogMetaNextOpId || key == kCatalogMetaNextErrId;
}

bool destination_exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}

bool fsync_path(const fs::path& path, std::string& error) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        error = "cannot open " + path.string() + " for fsync";
        return false;
    }
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) error = "fsync failed for " + path.string();
    return ok;
}

// --- Export ---

// Writes one records section. Encoding or scan failures abort the whole export with the
// offending record identified.
template <typename Record, typename Scan, typename Encode, typename IdOf>
bool write_section(std::ostream& out, std::size_t section, bool last, Scan&& scan, Encode&& encode,
                   IdOf&& id_of, uint64_t& written, std::string& error) {
    const std::string name = kSectionNames[section];
    out << "    \"" << name << "\": [";
    bool first = true;
    bool encode_failed = false;
    std::string encode_error;
    std::function<bool(const Record&)> emit = [&](const Record& record) -> bool {
        try {
            const std::string text = encode(record).dump();
            out << (first ? "\n      " : ",\n      ") << text;
            first = false;
            ++written;
            return true;
        } catch (const std::exception& e) {
            encode_error = name + " id " + u64_text(id_of(record)) + ": " + e.what();
            encode_failed = true;
            return false;
        }
    };
    std::string scan_error;
    const bool scanned = scan(emit, &scan_error);
    if (encode_failed) {
        error = encode_error;
        return false;
    }
    if (!scanned) {
        error = scan_error;
        return false;
    }
    out << (first ? "]" : "\n    ]") << (last ? "\n" : ",\n");
    return static_cast<bool>(out);
}

bool write_document(const CatalogStore::ReadSnapshot& snap, std::ostream& out,
                    CatalogRecordCounts& counts, std::string& error,
                    std::vector<std::string>* notes) {
    const auto schema_version = snap.get_meta_u64(kCatalogMetaSchemaVersion);
    if (!schema_version || *schema_version != kCatalogSchemaVersion) {
        error = "catalog schema version is not supported by this build";
        return false;
    }

    // Each counter must exceed the largest ID in its table, or the next allocation would reuse an
    // ID. Catalogs written before the store kept allocators ahead of explicit IDs can violate this
    // (duplicate_detector stores explicitly numbered groups), so such a counter is exported as one
    // past the largest ID and the change is reported.
    struct Allocator {
        const char* key;
        CatalogTable table;
        const char* id_name;
    };
    const Allocator allocators[] = {
        {kCatalogMetaNextFileId, CatalogTable::Files, "file_id"},
        {kCatalogMetaNextGroupId, CatalogTable::DuplicateGroups, "group_id"},
        {kCatalogMetaNextOpId, CatalogTable::Operations, "op_id"},
        {kCatalogMetaNextErrId, CatalogTable::Errors, "err_id"},
    };
    json counters = json::object();
    for (const auto& allocator : allocators) {
        // A never-allocated counter reads as 1, the store's own default.
        const uint64_t stored = snap.get_meta_u64(allocator.key).value_or(1);
        uint64_t exported = stored;
        const auto largest = snap.largest_id(allocator.table);
        if (largest && *largest >= stored) {
            if (*largest == std::numeric_limits<uint64_t>::max()) {
                error = std::string(allocator.key) + " cannot be advanced past the largest " +
                        allocator.id_name + " " + u64_text(*largest);
                return false;
            }
            exported = *largest + 1;
            if (notes) {
                notes->push_back(std::string(allocator.key) + " " + u64_text(stored) +
                                 " does not exceed the largest " + allocator.id_name + " " +
                                 u64_text(*largest) + "; exported as " + u64_text(exported));
            }
        }
        counters[allocator.key] = u64_text(exported);
    }

    json meta = json::object();
    std::string meta_error;
    const bool meta_ok = snap.for_each_meta(
        [&](std::string_view key, std::string_view value) {
            if (!is_reserved_meta_key(key)) meta[std::string(key)] = std::string(value);
            return true;
        },
        &meta_error);
    if (!meta_ok) {
        error = meta_error;
        return false;
    }

    try {
        out << "{\n";
        out << "  \"format\": " << json(kCatalogInterchangeFormat).dump() << ",\n";
        out << "  \"schema_version\": " << json(kCatalogInterchangeSchemaVersion).dump() << ",\n";
        out << "  \"catalog_schema_version\": " << kCatalogSchemaVersion << ",\n";
        out << "  \"exported_at\": " << json(format_utc_iso8601(std::time(nullptr))).dump() << ",\n";
        out << "  \"tool\": "
            << json{{"name", "db_to_json"}, {"version", kCatalogInterchangeToolVersion}}.dump() << ",\n";
        out << "  \"counters\": " << counters.dump() << ",\n";
        out << "  \"meta\": " << meta.dump() << ",\n";
        out << "  \"records\": {\n";
    } catch (const std::exception& e) {
        error = std::string("catalog metadata cannot be encoded: ") + e.what();
        return false;
    }

    const auto scan_files = [&](auto& cb, std::string* e) { return snap.for_each_file(cb, e); };
    const auto scan_metadata = [&](auto& cb, std::string* e) { return snap.for_each_metadata(cb, e); };
    const auto scan_raw = [&](auto& cb, std::string* e) { return snap.for_each_raw_metadata(cb, e); };
    const auto scan_fp = [&](auto& cb, std::string* e) { return snap.for_each_fingerprints(cb, e); };
    const auto scan_groups = [&](auto& cb, std::string* e) { return snap.for_each_duplicate_group(cb, e); };
    const auto scan_recs = [&](auto& cb, std::string* e) { return snap.for_each_recommendation(cb, e); };
    const auto scan_ops = [&](auto& cb, std::string* e) { return snap.for_each_operation(cb, e); };
    const auto scan_errors = [&](auto& cb, std::string* e) { return snap.for_each_error(cb, e); };

    if (!write_section<CatalogFileRecord>(out, 0, false, scan_files, enc_file,
                                          [](const CatalogFileRecord& r) { return r.file_id; },
                                          section_count(counts, 0), error)) return false;
    if (!write_section<CatalogMediaMetadata>(out, 1, false, scan_metadata, enc_metadata,
                                             [](const CatalogMediaMetadata& m) { return m.file_id; },
                                             section_count(counts, 1), error)) return false;
    if (!write_section<CatalogRawMetadata>(out, 2, false, scan_raw, enc_raw,
                                           [](const CatalogRawMetadata& r) { return r.file_id; },
                                           section_count(counts, 2), error)) return false;
    if (!write_section<CatalogFingerprints>(out, 3, false, scan_fp, enc_fingerprints,
                                            [](const CatalogFingerprints& f) { return f.file_id; },
                                            section_count(counts, 3), error)) return false;
    if (!write_section<CatalogDuplicateGroup>(out, 4, false, scan_groups, enc_group,
                                              [](const CatalogDuplicateGroup& g) { return g.group_id; },
                                              section_count(counts, 4), error)) return false;
    if (!write_section<CatalogRecommendation>(out, 5, false, scan_recs, enc_recommendation,
                                              [](const CatalogRecommendation& r) { return r.group_id; },
                                              section_count(counts, 5), error)) return false;
    if (!write_section<CatalogOperation>(out, 6, false, scan_ops, enc_operation,
                                         [](const CatalogOperation& op) { return op.op_id; },
                                         section_count(counts, 6), error)) return false;
    if (!write_section<CatalogErrorRecord>(out, 7, true, scan_errors, enc_error,
                                           [](const CatalogErrorRecord& e) { return e.err_id; },
                                           section_count(counts, 7), error)) return false;
    out << "  },\n";

    json declared = json::object();
    for (std::size_t i = 0; i < kSectionCount; ++i) {
        declared[kSectionNames[i]] = section_count(counts, i);
    }
    out << "  \"counts\": " << declared.dump() << "\n}\n";
    return static_cast<bool>(out);
}

// --- Import ---

struct StoredCounters {
    uint64_t next_file_id = 1;
    uint64_t next_group_id = 1;
    uint64_t next_op_id = 1;
    uint64_t next_err_id = 1;
};

// One open JSON container while streaming. Records are never attached to their parent: each
// record is decoded and staged as soon as it closes, so only one record is held at a time.
struct Frame {
    json value;
    bool is_object = false;
    bool is_record = false;       // an element of a records section, streamed out on close
    int section = -1;             // records section index for section arrays and their records
    std::string name;             // key of this container in its parent object
    std::string pending_key;      // object frames: key waiting for its value
    bool has_key = false;
};

Frame new_frame(bool is_object) {
    Frame f;
    f.is_object = is_object;
    f.value = is_object ? json::object() : json::array();
    return f;
}

bool is_top_level_field(std::string_view key) {
    return key == "format" || key == "schema_version" || key == "catalog_schema_version" ||
           key == "exported_at" || key == "tool" || key == "counters" || key == "meta" ||
           key == "records" || key == "counts";
}

int section_index(std::string_view name) {
    for (std::size_t i = 0; i < kSectionCount; ++i) {
        if (name == kSectionNames[i]) return static_cast<int>(i);
    }
    return -1;
}

// Streams an interchange document with nlohmann's SAX parser. Only the header and the record
// currently being read are materialized; records are written in batches and the document is
// validated as it goes.
class ImportSession final : public nlohmann::json_sax<json> {
public:
    explicit ImportSession(CatalogStore& store) : store_(store) {}

    bool run(const fs::path& input, CatalogRecordCounts& counts_out, std::string& error_out) {
        std::ifstream in(input, std::ios::binary);
        if (!in) {
            error_out = "cannot read interchange file " + input.string();
            return false;
        }
        if (!json::sax_parse(in, this)) {
            error_out = error_.empty() ? "invalid or truncated catalog interchange document" : error_;
            return false;
        }
        return finish(counts_out, error_out);
    }

    bool null() override { return attach(json(nullptr)); }
    bool boolean(bool val) override { return attach(json(val)); }
    bool number_integer(json::number_integer_t val) override { return attach(json(val)); }
    bool number_unsigned(json::number_unsigned_t val) override { return attach(json(val)); }
    bool number_float(json::number_float_t val, const json::string_t&) override { return attach(json(val)); }
    bool string(json::string_t& val) override { return attach(json(std::move(val))); }
    bool binary(json::binary_t&) override {
        return set_error("binary values are not allowed in a catalog interchange document");
    }

    bool start_object(std::size_t) override { return push_container(true); }

    bool key(json::string_t& val) override {
        if (frames_.empty() || !frames_.back().is_object) return set_error("unexpected object key");
        Frame& top = frames_.back();
        if (frames_.size() == 1 && !is_top_level_field(val)) {
            return set_error("unknown top-level field '" + val + "'");
        }
        if (frames_.size() == 2 && top.name == "records" && section_index(val) < 0) {
            return set_error("unknown records section '" + val + "'");
        }
        top.pending_key = val;
        top.has_key = true;
        return true;
    }

    bool end_object() override { return end_container(); }

    bool start_array(std::size_t) override {
        if (frames_.empty()) return set_error("the catalog document must be a JSON object");
        Frame& parent = frames_.back();
        if (parent.is_object && frames_.size() == 1) {
            return set_error("top-level field '" + parent.pending_key + "' must not be an array");
        }
        if (parent.is_object && frames_.size() == 2 && parent.name == "records") {
            if (!parent.has_key) return set_error("malformed JSON object (value without key)");
            const std::string name = parent.pending_key;
            const int index = section_index(name);
            if (index < 0) return set_error("unknown records section '" + name + "'");
            if (!begin_section(static_cast<std::size_t>(index))) return false;
            Frame section = new_frame(false);
            section.section = index;
            section.name = name;
            frames_.push_back(std::move(section));
            return true;
        }
        return push_container(false);
    }

    bool end_array() override { return end_container(); }

    bool parse_error(std::size_t position, const std::string&, const nlohmann::detail::exception& ex) override {
        return set_error("invalid JSON at byte " + std::to_string(position) + " (" + ex.what() + ")");
    }

private:
    bool set_error(std::string message) {
        if (error_.empty()) error_ = std::move(message);
        return false;
    }

    bool push_container(bool is_object) {
        if (frames_.empty()) {
            if (!is_object) return set_error("the catalog document must be a JSON object");
            frames_.push_back(new_frame(true));
            return true;
        }
        Frame& parent = frames_.back();
        if (!parent.is_object) {
            if (parent.section >= 0) {
                if (!is_object) {
                    return set_error("records." + std::string(kSectionNames[parent.section]) +
                                     " items must be JSON objects");
                }
                Frame record = new_frame(true);
                record.is_record = true;
                record.section = parent.section;
                frames_.push_back(std::move(record));
                return true;
            }
            frames_.push_back(new_frame(is_object));
            return true;
        }
        if (!parent.has_key) return set_error("malformed JSON object (value without key)");
        if (frames_.size() == 2 && parent.name == "records") {
            return set_error("records." + parent.pending_key + " must be an array");
        }
        Frame child = new_frame(is_object);
        child.name = parent.pending_key;
        frames_.push_back(std::move(child));
        return true;
    }

    bool attach(json&& value) {
        if (frames_.empty()) return set_error("values must appear inside the catalog document object");
        Frame& parent = frames_.back();
        if (parent.is_object) {
            if (!parent.has_key) return set_error("malformed JSON object (value without key)");
            const bool records_object = frames_.size() == 2 && parent.name == "records";
            if (records_object && !value.is_array()) {
                return set_error("records." + parent.pending_key + " must be an array");
            }
            if (parent.value.contains(parent.pending_key)) {
                return set_error("duplicate field '" + parent.pending_key + "'");
            }
            parent.value[parent.pending_key] = std::move(value);
            parent.has_key = false;
            return true;
        }
        if (parent.section >= 0) {
            return set_error("records." + std::string(kSectionNames[parent.section]) +
                             " items must be JSON objects");
        }
        parent.value.push_back(std::move(value));
        return true;
    }

    bool end_container() {
        if (frames_.empty()) return set_error("malformed JSON structure");
        Frame done = std::move(frames_.back());
        frames_.pop_back();
        if (done.is_record) return on_record(static_cast<std::size_t>(done.section), std::move(done.value));
        if (frames_.empty()) {
            root_ = std::move(done.value);
            return true;
        }
        return attach(std::move(done.value));
    }

    bool begin_section(std::size_t index) {
        if (index != sections_seen_) {
            const std::string expected = sections_seen_ < kSectionCount ? kSectionNames[sections_seen_] : "none";
            return set_error("records section '" + std::string(kSectionNames[index]) +
                             "' is out of order or repeated (expected '" + expected + "')");
        }
        if (!flush()) return false;
        if (index == 0 && !read_header()) return false;
        current_section_ = index;
        ++sections_seen_;
        record_index_ = 0;
        return true;
    }

    // Everything that must precede the records is validated before the first record is staged,
    // so an unsupported or foreign document is rejected without writing anything.
    bool read_header() {
        try {
            const json& root = frames_.front().value;
            check_keys(root, "document", kTopLevelFieldsSpan());
            for (const char* required : {"format", "schema_version", "catalog_schema_version", "exported_at",
                                         "tool", "counters", "meta"}) {
                if (!root.contains(required)) {
                    fail(std::string("document header must precede the records: missing '") + required + "'");
                }
            }
            Obj doc(root, "document", {"format", "schema_version", "catalog_schema_version", "exported_at",
                                       "tool", "counters", "meta", "records", "counts"});
            if (doc.str("format") != kCatalogInterchangeFormat) {
                fail("not a filededup catalog interchange document");
            }
            const std::string schema = doc.str("schema_version");
            if (schema != kCatalogInterchangeSchemaVersion) {
                fail("unsupported interchange schema_version '" + schema + "' (supported: " +
                     kCatalogInterchangeSchemaVersion + ")");
            }
            const uint64_t catalog_version = doc.count("catalog_schema_version");
            if (catalog_version != kCatalogSchemaVersion) {
                fail("unsupported catalog_schema_version " + u64_text(catalog_version) + " (supported: " +
                     std::to_string(kCatalogSchemaVersion) + ")");
            }
            doc.str("exported_at");
            Obj tool(doc.raw("tool"), "document.tool", {"name", "version"});
            tool.str("name");
            tool.str("version");

            Obj counters(doc.raw("counters"), "document.counters",
                         {kCatalogMetaNextFileId, kCatalogMetaNextGroupId, kCatalogMetaNextOpId,
                          kCatalogMetaNextErrId});
            const auto read_counter = [&](const char* key) {
                const uint64_t value = counters.u64(key);
                if (value == 0) fail(counters.field(key) + " must be at least 1");
                return value;
            };
            counters_.next_file_id = read_counter(kCatalogMetaNextFileId);
            counters_.next_group_id = read_counter(kCatalogMetaNextGroupId);
            counters_.next_op_id = read_counter(kCatalogMetaNextOpId);
            counters_.next_err_id = read_counter(kCatalogMetaNextErrId);

            const json& meta = doc.raw("meta");
            if (!meta.is_object()) fail("document.meta must be a JSON object");
            for (const auto& item : meta.items()) {
                const std::string& key = item.key();
                if (key.empty()) fail("document.meta keys must not be empty");
                if (is_reserved_meta_key(key)) fail("document.meta key '" + key + "' is reserved");
                if (!item.value().is_string()) fail("document.meta." + key + " must be a string");
                meta_entries_.emplace_back(key, item.value().get<std::string>());
            }
            return true;
        } catch (const std::exception& e) {
            return set_error(e.what());
        }
    }

    static std::span<const char* const> kTopLevelFieldsSpan() {
        static constexpr std::array<const char* const, 9> kFields = {
            "format", "schema_version", "catalog_schema_version", "exported_at", "tool",
            "counters", "meta", "records", "counts"};
        return std::span<const char* const>(kFields);
    }

    bool on_record(std::size_t section, json&& value) {
        const std::string where = "records." + std::string(kSectionNames[section]) + "[" +
                                  std::to_string(record_index_) + "]";
        ++record_index_;
        try {
            PendingRecord record = decode_record(section, value, where);
            note_max_id(record);
            ++section_count(counted_, section);
            pending_.push_back(std::move(record));
        } catch (const std::exception& e) {
            return set_error(e.what());
        }
        return pending_.size() < kImportBatchRecords || flush();
    }

    void note_max_id(const PendingRecord& record) {
        const uint64_t id = record_id(record);
        switch (record.index()) {
            case 0: max_file_id_ = std::max(max_file_id_, id); break;
            case 4: max_group_id_ = std::max(max_group_id_, id); break;
            case 6: max_op_id_ = std::max(max_op_id_, id); break;
            case 7: max_err_id_ = std::max(max_err_id_, id); break;
            default: break;
        }
    }

    bool flush() {
        if (pending_.empty()) return true;
        std::string txn_error;
        const bool ok = store_.with_write_txn(
            [&](CatalogStore::WriteBatch& batch) {
                for (const auto& record : pending_) {
                    std::string item_error;
                    if (!apply_record(batch, record, &item_error)) {
                        txn_error = describe_record(record) + ": " + item_error;
                        return false;
                    }
                }
                return true;
            },
            &txn_error);
        pending_.clear();
        if (!ok) return set_error(txn_error.empty() ? "failed to write imported records" : txn_error);
        return true;
    }

    bool finish(CatalogRecordCounts& counts_out, std::string& error_out) {
        const auto fail_with = [&](std::string message) {
            error_out = std::move(message);
            return false;
        };
        if (sections_seen_ != kSectionCount) {
            return fail_with("incomplete document: records section '" +
                             std::string(kSectionNames[std::min(sections_seen_, kSectionCount - 1)]) +
                             "' is missing or the document was truncated");
        }
        if (!flush()) return fail_with(error_);

        try {
            if (!root_.contains("counts")) fail("document is missing 'counts' (truncated document?)");
            const json& declared_object = root_.at("counts");
            check_keys(declared_object, "counts", kSectionSpan);
            for (std::size_t i = 0; i < kSectionCount; ++i) {
                const auto it = declared_object.find(kSectionNames[i]);
                if (it == declared_object.end()) fail(std::string("counts is missing '") + kSectionNames[i] + "'");
                const uint64_t declared = count_value(*it, std::string("counts.") + kSectionNames[i]);
                const uint64_t found = section_count(counted_, i);
                if (declared != found) {
                    fail("count mismatch for " + std::string(kSectionNames[i]) + ": document declares " +
                         u64_text(declared) + " but " + u64_text(found) + " were read");
                }
            }
            if (counters_.next_file_id <= max_file_id_) {
                fail("counter next_file_id (" + u64_text(counters_.next_file_id) +
                     ") must exceed the largest file_id " + u64_text(max_file_id_));
            }
            if (counters_.next_group_id <= max_group_id_) {
                fail("counter next_group_id (" + u64_text(counters_.next_group_id) +
                     ") must exceed the largest group_id " + u64_text(max_group_id_));
            }
            if (counters_.next_op_id <= max_op_id_) {
                fail("counter next_op_id (" + u64_text(counters_.next_op_id) +
                     ") must exceed the largest op_id " + u64_text(max_op_id_));
            }
            if (counters_.next_err_id <= max_err_id_) {
                fail("counter next_err_id (" + u64_text(counters_.next_err_id) +
                     ") must exceed the largest err_id " + u64_text(max_err_id_));
            }
        } catch (const std::exception& e) {
            return fail_with(e.what());
        }

        std::string txn_error;
        const bool written = store_.with_write_txn(
            [&](CatalogStore::WriteBatch& batch) {
                std::string e;
                if (!batch.set_meta_u64(kCatalogMetaNextFileId, counters_.next_file_id, &e) ||
                    !batch.set_meta_u64(kCatalogMetaNextGroupId, counters_.next_group_id, &e) ||
                    !batch.set_meta_u64(kCatalogMetaNextOpId, counters_.next_op_id, &e) ||
                    !batch.set_meta_u64(kCatalogMetaNextErrId, counters_.next_err_id, &e)) {
                    txn_error = e;
                    return false;
                }
                for (const auto& [key, value] : meta_entries_) {
                    if (!batch.set_meta_string(key, value, &e)) {
                        txn_error = e;
                        return false;
                    }
                }
                return true;
            },
            &txn_error);
        if (!written) return fail_with(txn_error.empty() ? "failed to write catalog metadata" : txn_error);

        const IntegrityReport report = store_.check_integrity();
        if (!report.ok) {
            std::string summary = "imported catalog failed integrity check";
            for (std::size_t i = 0; i < report.issues.size() && i < 3; ++i) summary += "; " + report.issues[i];
            return fail_with(summary);
        }
        counts_out = counted_;
        return true;
    }

    CatalogStore& store_;
    std::vector<Frame> frames_;
    json root_;
    std::string error_;
    std::size_t sections_seen_ = 0;
    std::size_t current_section_ = 0;
    uint64_t record_index_ = 0;
    std::vector<PendingRecord> pending_;
    CatalogRecordCounts counted_;
    StoredCounters counters_;
    std::vector<std::pair<std::string, std::string>> meta_entries_;
    uint64_t max_file_id_ = 0;
    uint64_t max_group_id_ = 0;
    uint64_t max_op_id_ = 0;
    uint64_t max_err_id_ = 0;
};

}  // namespace

bool export_catalog_to_json(const CatalogStore& store,
                            const fs::path& output,
                            CatalogRecordCounts* counts_out,
                            std::string* error_out,
                            std::vector<std::string>* notes_out) {
    const auto fail_with = [&](std::string message) {
        if (error_out) *error_out = std::move(message);
        return false;
    };
    if (notes_out) notes_out->clear();
    if (!store.is_open()) return fail_with("CatalogStore is not open");

    std::string error;
    auto snapshot = store.begin_read(&error);
    if (!snapshot) return fail_with(error);

    // Written beside the destination and renamed only once complete, so readers never see a
    // partial document.
    const fs::path temp = output.string() + ".tmp-" + std::to_string(::getpid());
    CatalogRecordCounts counts;
    bool ok = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return fail_with("cannot create " + temp.string());
        ok = write_document(*snapshot, out, counts, error, notes_out);
        if (ok) out.flush();
        out.close();
        ok = ok && !out.fail();
    }
    if (ok) ok = fsync_path(temp, error);
    if (ok) {
        std::error_code ec;
        fs::rename(temp, output, ec);
        if (ec) {
            error = "cannot publish " + output.string() + ": " + ec.message();
            ok = false;
        }
    }
    if (!ok) {
        std::error_code ec;
        fs::remove(temp, ec);
        return fail_with(error.empty() ? "export failed" : error);
    }
    if (counts_out) *counts_out = counts;
    return true;
}

bool import_catalog_from_json(const fs::path& input,
                              const fs::path& dest,
                              CatalogRecordCounts* counts_out,
                              std::string* error_out) {
    const auto fail_with = [&](std::string message) {
        if (error_out) *error_out = std::move(message);
        return false;
    };
    std::error_code ec;
    if (!fs::is_regular_file(input, ec)) {
        return fail_with("interchange file not found or not a regular file: " + input.string());
    }
    if (destination_exists(dest)) {
        return fail_with("destination already exists: " + dest.string() +
                         " (canonical import only creates new catalogs)");
    }
    const fs::path parent = dest.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) return fail_with("cannot create " + parent.string() + ": " + ec.message());
    }

    // Built beside the destination so the final rename stays on one filesystem.
    const fs::path temp = (parent.empty() ? fs::path(".") : parent) /
                          (dest.filename().string() + ".importing-" + std::to_string(::getpid()));
    fs::remove_all(temp, ec);

    CatalogConfig config;
    config.open_mode = CatalogOpenMode::CreateIfMissing;
    CatalogRecordCounts counts;
    std::string error;
    bool ok = false;
    {
        CatalogStore store;
        ok = store.open(temp, config, &error);
        if (ok) {
            ImportSession session(store);
            ok = session.run(input, counts, error);
        }
        store.close();
    }
    if (!ok) {
        fs::remove_all(temp, ec);
        return fail_with(error.empty() ? "import failed" : error);
    }
    if (destination_exists(dest)) {
        fs::remove_all(temp, ec);
        return fail_with("destination appeared during import: " + dest.string());
    }
    fs::rename(temp, dest, ec);
    if (ec) {
        fs::remove_all(temp, ec);
        return fail_with("cannot publish " + dest.string() + ": " + ec.message());
    }
    if (counts_out) *counts_out = counts;
    return true;
}

}  // namespace filededup
