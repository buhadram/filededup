#include "catalog_store.hpp"
#include "config.hpp"
#include "hashing.hpp"

#include <lmdb.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>

namespace filededup {

namespace fs = std::filesystem;

namespace {

constexpr uint16_t kCodecMagicVersion = 1;

constexpr const char* kMetaSchemaVersion = kCatalogMetaSchemaVersion;
constexpr const char* kMetaNextFileId = kCatalogMetaNextFileId;
constexpr const char* kMetaNextGroupId = kCatalogMetaNextGroupId;
constexpr const char* kMetaNextOpId = kCatalogMetaNextOpId;
constexpr const char* kMetaNextErrId = kCatalogMetaNextErrId;

constexpr unsigned int kDupIntFlags = MDB_DUPSORT | MDB_DUPFIXED | MDB_INTEGERDUP;
constexpr unsigned int kIntDupIntFlags = MDB_INTEGERKEY | kDupIntFlags;

// --- Bounds-checked little-endian binary codec ---

class BinaryWriter {
public:
    void reserve(std::size_t n) { buf_.reserve(n); }
    const std::vector<uint8_t>& data() const { return buf_; }
    std::vector<uint8_t>& data() { return buf_; }

    void write_header(uint16_t version = kCodecMagicVersion, uint16_t flags = 0) {
        write_u16(version);
        write_u16(flags);
    }

    void write_u8(uint8_t v) { buf_.push_back(v); }

    void write_u16(uint16_t v) {
        const uint8_t bytes[2] = {
            static_cast<uint8_t>(v & 0xFFu),
            static_cast<uint8_t>((v >> 8) & 0xFFu),
        };
        buf_.insert(buf_.end(), bytes, bytes + 2);
    }

    void write_u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    }

    void write_i32(int32_t v) { write_u32(static_cast<uint32_t>(v)); }

    void write_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    }

    void write_i64(int64_t v) { write_u64(static_cast<uint64_t>(v)); }

    void write_f64(double v) {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        write_u64(bits);
    }

    void write_bytes(const void* ptr, std::size_t len) {
        const auto* p = static_cast<const uint8_t*>(ptr);
        buf_.insert(buf_.end(), p, p + len);
    }

    void write_str(std::string_view s) {
        write_u32(static_cast<uint32_t>(s.size()));
        if (!s.empty()) write_bytes(s.data(), s.size());
    }

    void write_blob(const std::vector<uint8_t>& b) {
        write_u32(static_cast<uint32_t>(b.size()));
        if (!b.empty()) write_bytes(b.data(), b.size());
    }

private:
    std::vector<uint8_t> buf_;
};

class BinaryReader {
public:
    BinaryReader(const void* data, std::size_t len)
        : ptr_(static_cast<const uint8_t*>(data)), end_(ptr_ + len) {}

    bool read_header(uint16_t* version_out = nullptr, uint16_t* flags_out = nullptr) {
        uint16_t ver = 0, flags = 0;
        if (!read_u16(ver) || !read_u16(flags)) return false;
        if (ver != kCodecMagicVersion) return false;
        if (version_out) *version_out = ver;
        if (flags_out) *flags_out = flags;
        return true;
    }

    bool read_u8(uint8_t& out) {
        if (remaining() < 1) return false;
        out = *ptr_++;
        return true;
    }

    bool read_u16(uint16_t& out) {
        if (remaining() < 2) return false;
        out = static_cast<uint16_t>(ptr_[0]) | (static_cast<uint16_t>(ptr_[1]) << 8);
        ptr_ += 2;
        return true;
    }

    bool read_u32(uint32_t& out) {
        if (remaining() < 4) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            out |= static_cast<uint32_t>(ptr_[i]) << (i * 8);
        }
        ptr_ += 4;
        return true;
    }

    bool read_i32(int32_t& out) {
        uint32_t u = 0;
        if (!read_u32(u)) return false;
        out = static_cast<int32_t>(u);
        return true;
    }

    bool read_u64(uint64_t& out) {
        if (remaining() < 8) return false;
        out = 0;
        for (int i = 0; i < 8; ++i) {
            out |= static_cast<uint64_t>(ptr_[i]) << (i * 8);
        }
        ptr_ += 8;
        return true;
    }

    bool read_i64(int64_t& out) {
        uint64_t u = 0;
        if (!read_u64(u)) return false;
        out = static_cast<int64_t>(u);
        return true;
    }

    bool read_f64(double& out) {
        uint64_t bits = 0;
        if (!read_u64(bits)) return false;
        std::memcpy(&out, &bits, sizeof(out));
        return true;
    }

    bool read_bytes(void* dst, std::size_t len) {
        if (remaining() < len) return false;
        std::memcpy(dst, ptr_, len);
        ptr_ += len;
        return true;
    }

    bool read_str(std::string& out) {
        uint32_t len = 0;
        if (!read_u32(len) || remaining() < len) return false;
        out.assign(reinterpret_cast<const char*>(ptr_), len);
        ptr_ += len;
        return true;
    }

    bool read_blob(std::vector<uint8_t>& out) {
        uint32_t len = 0;
        if (!read_u32(len) || remaining() < len) return false;
        out.assign(ptr_, ptr_ + len);
        ptr_ += len;
        return true;
    }

    std::size_t remaining() const { return static_cast<std::size_t>(end_ - ptr_); }

private:
    const uint8_t* ptr_;
    const uint8_t* end_;
};

// --- Record serializers / deserializers ---

std::vector<uint8_t> encode_file_record(const CatalogFileRecord& r) {
    BinaryWriter w;
    w.reserve(128 + r.path.size());
    uint16_t flags = 0;
    if (r.has_dev_inode) flags |= 1u << 0;
    if (r.has_full_sha256) flags |= 1u << 1;
    if (r.has_partial_sha256) flags |= 1u << 2;
    if (r.has_phash) flags |= 1u << 3;
    if (r.has_dhash) flags |= 1u << 4;
    if (r.has_birth_time) flags |= 1u << 5;
    w.write_header(kCodecMagicVersion, flags);

    w.write_u64(r.file_id);
    w.write_u64(r.size_bytes);
    w.write_u64(r.device_id);
    w.write_u64(r.inode);
    w.write_i64(r.mtime_ns);
    w.write_i64(r.ctime_ns);
    w.write_u32(r.permissions);
    w.write_u8(static_cast<uint8_t>(r.category));
    w.write_u8(static_cast<uint8_t>(r.scan_status));
    w.write_u8(static_cast<uint8_t>(r.metadata_state));
    w.write_u8(static_cast<uint8_t>(r.hash_state));
    w.write_bytes(r.full_sha256.data(), r.full_sha256.size());
    w.write_bytes(r.partial_sha256.data(), r.partial_sha256.size());
    w.write_u64(r.phash);
    w.write_u64(r.dhash);
    w.write_str(r.path);
    return w.data();
}

std::optional<CatalogFileRecord> decode_file_record(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    uint16_t ver = 0, flags = 0;
    if (!rd.read_header(&ver, &flags)) return std::nullopt;
    CatalogFileRecord r;
    r.has_dev_inode = (flags & (1u << 0)) != 0;
    r.has_full_sha256 = (flags & (1u << 1)) != 0;
    r.has_partial_sha256 = (flags & (1u << 2)) != 0;
    r.has_phash = (flags & (1u << 3)) != 0;
    r.has_dhash = (flags & (1u << 4)) != 0;
    r.has_birth_time = (flags & (1u << 5)) != 0;

    uint8_t cat = 0, scan = 0, meta = 0, hash = 0;
    if (!rd.read_u64(r.file_id) ||
        !rd.read_u64(r.size_bytes) ||
        !rd.read_u64(r.device_id) ||
        !rd.read_u64(r.inode) ||
        !rd.read_i64(r.mtime_ns) ||
        !rd.read_i64(r.ctime_ns) ||
        !rd.read_u32(r.permissions) ||
        !rd.read_u8(cat) ||
        !rd.read_u8(scan) ||
        !rd.read_u8(meta) ||
        !rd.read_u8(hash) ||
        !rd.read_bytes(r.full_sha256.data(), r.full_sha256.size()) ||
        !rd.read_bytes(r.partial_sha256.data(), r.partial_sha256.size()) ||
        !rd.read_u64(r.phash) ||
        !rd.read_u64(r.dhash) ||
        !rd.read_str(r.path)) {
        return std::nullopt;
    }
    r.category = static_cast<FileCategory>(cat);
    r.scan_status = static_cast<ScanStatus>(scan);
    r.metadata_state = static_cast<MetadataState>(meta);
    r.hash_state = static_cast<HashState>(hash);
    return r;
}

std::vector<uint8_t> encode_media_metadata(const CatalogMediaMetadata& m) {
    BinaryWriter w;
    uint16_t flags = 0;
    if (m.has_duration) flags |= 1u << 0;
    if (m.has_frame_rate) flags |= 1u << 1;
    w.write_header(kCodecMagicVersion, flags);

    w.write_u64(m.file_id);
    w.write_i32(m.width);
    w.write_i32(m.height);
    w.write_f64(m.duration_seconds);
    w.write_f64(m.frame_rate);
    w.write_i64(m.audio_bitrate);
    w.write_i32(m.sample_rate);
    w.write_u16(m.non_null_field_count);
    w.write_u16(m.total_field_count);
    w.write_str(m.raw_source);
    w.write_str(m.date_time_original);
    w.write_str(m.date_timezone_status);
    w.write_str(m.video_codec);
    w.write_str(m.audio_codec);
    w.write_str(m.camera_make);
    w.write_str(m.camera_model);
    w.write_str(m.title);
    w.write_str(m.artist);
    w.write_str(m.album);
    w.write_str(m.author);
    // Optional geolocation trailer (older records end after author).
    w.write_u8(m.has_gps ? 1 : 0);
    w.write_f64(m.gps_latitude);
    w.write_f64(m.gps_longitude);
    w.write_str(m.gps_timezone);
    return w.data();
}

std::optional<CatalogMediaMetadata> decode_media_metadata(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    uint16_t ver = 0, flags = 0;
    if (!rd.read_header(&ver, &flags)) return std::nullopt;
    CatalogMediaMetadata m;
    m.has_duration = (flags & (1u << 0)) != 0;
    m.has_frame_rate = (flags & (1u << 1)) != 0;

    if (!rd.read_u64(m.file_id) ||
        !rd.read_i32(m.width) ||
        !rd.read_i32(m.height) ||
        !rd.read_f64(m.duration_seconds) ||
        !rd.read_f64(m.frame_rate) ||
        !rd.read_i64(m.audio_bitrate) ||
        !rd.read_i32(m.sample_rate) ||
        !rd.read_u16(m.non_null_field_count) ||
        !rd.read_u16(m.total_field_count) ||
        !rd.read_str(m.raw_source) ||
        !rd.read_str(m.date_time_original) ||
        !rd.read_str(m.date_timezone_status) ||
        !rd.read_str(m.video_codec) ||
        !rd.read_str(m.audio_codec) ||
        !rd.read_str(m.camera_make) ||
        !rd.read_str(m.camera_model) ||
        !rd.read_str(m.title) ||
        !rd.read_str(m.artist) ||
        !rd.read_str(m.album) ||
        !rd.read_str(m.author)) {
        return std::nullopt;
    }
    // Optional geolocation trailer (absent in older records).
    if (rd.remaining() > 0) {
        uint8_t has_gps = 0;
        if (!rd.read_u8(has_gps) || !rd.read_f64(m.gps_latitude) ||
            !rd.read_f64(m.gps_longitude) || !rd.read_str(m.gps_timezone)) {
            return std::nullopt;
        }
        m.has_gps = has_gps != 0;
    }
    return m;
}

std::vector<uint8_t> encode_raw_metadata(const CatalogRawMetadata& r) {
    BinaryWriter w;
    w.write_header();
    w.write_u64(r.file_id);
    w.write_blob(r.exif_blob);
    w.write_blob(r.ffprobe_blob);
    return w.data();
}

std::optional<CatalogRawMetadata> decode_raw_metadata(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    if (!rd.read_header()) return std::nullopt;
    CatalogRawMetadata r;
    if (!rd.read_u64(r.file_id) || !rd.read_blob(r.exif_blob) || !rd.read_blob(r.ffprobe_blob)) {
        return std::nullopt;
    }
    return r;
}

std::vector<uint8_t> encode_fingerprints(const CatalogFingerprints& fp) {
    BinaryWriter w;
    w.write_header();
    w.write_u64(fp.file_id);
    w.write_i64(fp.extracted_at_ns);
    w.write_u32(static_cast<uint32_t>(fp.frame_phashes.size()));
    for (uint64_t h : fp.frame_phashes) w.write_u64(h);
    w.write_blob(fp.audio_fp);
    return w.data();
}

std::optional<CatalogFingerprints> decode_fingerprints(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    if (!rd.read_header()) return std::nullopt;
    CatalogFingerprints fp;
    uint32_t n = 0;
    if (!rd.read_u64(fp.file_id) || !rd.read_i64(fp.extracted_at_ns) || !rd.read_u32(n)) {
        return std::nullopt;
    }
    fp.frame_phashes.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        if (!rd.read_u64(fp.frame_phashes[i])) return std::nullopt;
    }
    if (!rd.read_blob(fp.audio_fp)) return std::nullopt;
    return fp;
}

std::vector<uint8_t> encode_dup_group(const CatalogDuplicateGroup& g) {
    BinaryWriter w;
    uint16_t flags = 0;
    if (g.exact_confidence) flags |= 1u << 0;
    if (g.auto_move_eligible) flags |= 1u << 1;
    w.write_header(kCodecMagicVersion, flags);
    w.write_u64(g.group_id);
    w.write_u8(static_cast<uint8_t>(g.detection_type));
    w.write_f64(g.similarity_score);
    w.write_str(g.matching_algorithm);
    w.write_u32(static_cast<uint32_t>(g.member_file_ids.size()));
    for (uint64_t id : g.member_file_ids) w.write_u64(id);
    w.write_str(g.details_json);
    return w.data();
}

std::optional<CatalogDuplicateGroup> decode_dup_group(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    uint16_t ver = 0, flags = 0;
    if (!rd.read_header(&ver, &flags)) return std::nullopt;
    CatalogDuplicateGroup g;
    g.exact_confidence = (flags & (1u << 0)) != 0;
    g.auto_move_eligible = (flags & (1u << 1)) != 0;
    uint8_t dtype = 0;
    uint32_t n = 0;
    if (!rd.read_u64(g.group_id) || !rd.read_u8(dtype) || !rd.read_f64(g.similarity_score) ||
        !rd.read_str(g.matching_algorithm) || !rd.read_u32(n)) {
        return std::nullopt;
    }
    g.detection_type = static_cast<DetectionType>(dtype);
    g.member_file_ids.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        if (!rd.read_u64(g.member_file_ids[i])) return std::nullopt;
    }
    if (!rd.read_str(g.details_json)) return std::nullopt;
    return g;
}

std::vector<uint8_t> encode_rec(const CatalogRecommendation& r) {
    BinaryWriter w;
    w.write_header();
    w.write_u64(r.group_id);
    w.write_u64(r.keep_file_id);
    w.write_u8(static_cast<uint8_t>(r.decision));
    w.write_u32(static_cast<uint32_t>(r.scores.size()));
    for (const auto& s : r.scores) {
        w.write_u64(s.file_id);
        w.write_u8(static_cast<uint8_t>(s.action));
        w.write_i32(s.score);
    }
    w.write_u32(static_cast<uint32_t>(r.reasons.size()));
    for (const auto& reason : r.reasons) w.write_str(reason);
    return w.data();
}

std::optional<CatalogRecommendation> decode_rec(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    if (!rd.read_header()) return std::nullopt;
    CatalogRecommendation r;
    uint8_t dec = 0;
    uint32_t ns = 0, nr = 0;
    if (!rd.read_u64(r.group_id) || !rd.read_u64(r.keep_file_id) || !rd.read_u8(dec) ||
        !rd.read_u32(ns)) {
        return std::nullopt;
    }
    r.decision = static_cast<RecommendationDecision>(dec);
    r.scores.resize(ns);
    for (uint32_t i = 0; i < ns; ++i) {
        uint8_t act = 0;
        if (!rd.read_u64(r.scores[i].file_id) || !rd.read_u8(act) || !rd.read_i32(r.scores[i].score)) {
            return std::nullopt;
        }
        r.scores[i].action = static_cast<MemberAction>(act);
    }
    if (!rd.read_u32(nr)) return std::nullopt;
    r.reasons.resize(nr);
    for (uint32_t i = 0; i < nr; ++i) {
        if (!rd.read_str(r.reasons[i])) return std::nullopt;
    }
    return r;
}

std::vector<uint8_t> encode_operation(const CatalogOperation& op) {
    BinaryWriter w;
    const uint16_t flags = op.has_expected_sha256 ? (1u << 0) : 0;
    w.write_header(kCodecMagicVersion, flags);
    w.write_u64(op.op_id);
    w.write_u64(op.file_id);
    w.write_i64(op.created_at_ns);
    w.write_str(op.workflow);
    w.write_str(std::string(catalog_operation_status_name(op.status)));
    w.write_str(op.old_path);
    w.write_str(op.new_path);
    w.write_u64(op.expected_size_bytes);
    w.write_bytes(op.expected_sha256.data(), op.expected_sha256.size());
    w.write_str(op.reason);
    return w.data();
}

std::optional<CatalogOperation> decode_operation(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    uint16_t ver = 0, flags = 0;
    if (!rd.read_header(&ver, &flags)) return std::nullopt;
    CatalogOperation op;
    op.has_expected_sha256 = (flags & (1u << 0)) != 0;
    std::string status;
    if (!rd.read_u64(op.op_id) || !rd.read_u64(op.file_id) || !rd.read_i64(op.created_at_ns) ||
        !rd.read_str(op.workflow) || !rd.read_str(status) || !rd.read_str(op.old_path) ||
        !rd.read_str(op.new_path) || !rd.read_u64(op.expected_size_bytes) ||
        !rd.read_bytes(op.expected_sha256.data(), op.expected_sha256.size()) ||
        !rd.read_str(op.reason)) {
        return std::nullopt;
    }
    auto parsed_status = catalog_operation_status_from_name(status);
    if (!parsed_status) return std::nullopt;
    op.status = *parsed_status;
    return op;
}

std::vector<uint8_t> encode_error(const CatalogErrorRecord& err) {
    BinaryWriter w;
    w.write_header();
    w.write_u64(err.err_id);
    w.write_u64(err.file_id);
    w.write_i64(err.created_at_ns);
    w.write_str(err.tool);
    w.write_str(err.stage);
    w.write_str(err.path);
    w.write_str(err.message);
    return w.data();
}

std::optional<CatalogErrorRecord> decode_error(const MDB_val& v) {
    BinaryReader rd(v.mv_data, v.mv_size);
    if (!rd.read_header()) return std::nullopt;
    CatalogErrorRecord err;
    if (!rd.read_u64(err.err_id) || !rd.read_u64(err.file_id) || !rd.read_i64(err.created_at_ns) ||
        !rd.read_str(err.tool) || !rd.read_str(err.stage) || !rd.read_str(err.path) ||
        !rd.read_str(err.message)) {
        return std::nullopt;
    }
    return err;
}

// --- Key helpers ---

uint64_t duration_to_ms(double seconds) {
    if (!std::isfinite(seconds) || seconds <= 0.0) return 0;
    const double ms = std::round(seconds * 1000.0);
    if (ms >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(ms);
}

std::array<uint8_t, 16> make_dev_inode_key(uint64_t dev, uint64_t ino) {
    std::array<uint8_t, 16> k{};
    std::memcpy(k.data(), &dev, sizeof(dev));
    std::memcpy(k.data() + sizeof(dev), &ino, sizeof(ino));
    return k;
}

void set_err(std::string* out, const std::string& msg) {
    if (out) *out = msg;
}

void set_lmdb_err(std::string* out, const char* context, int rc) {
    if (out) *out = std::string(context) + ": " + mdb_strerror(rc);
}

int put_dup_id(MDB_txn* txn, unsigned int dbi, MDB_val key, uint64_t file_id) {
    MDB_val val{sizeof(uint64_t), &file_id};
    return mdb_put(txn, dbi, &key, &val, 0);
}

int del_dup_id(MDB_txn* txn, unsigned int dbi, MDB_val key, uint64_t file_id) {
    MDB_val val{sizeof(uint64_t), &file_id};
    int rc = mdb_del(txn, dbi, &key, &val);
    return (rc == MDB_NOTFOUND) ? MDB_SUCCESS : rc;
}

std::vector<uint64_t> collect_dup_ids(MDB_txn* txn, unsigned int dbi, MDB_val key, std::size_t limit = 0) {
    std::vector<uint64_t> out;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbi, &cur) != MDB_SUCCESS) return out;
    MDB_val val{};
    int rc = mdb_cursor_get(cur, &key, &val, MDB_SET_KEY);
    while (rc == MDB_SUCCESS) {
        if (val.mv_size == sizeof(uint64_t)) {
            uint64_t id = 0;
            std::memcpy(&id, val.mv_data, sizeof(id));
            out.push_back(id);
            if (limit > 0 && out.size() >= limit) break;
        }
        rc = mdb_cursor_get(cur, &key, &val, MDB_NEXT_DUP);
    }
    mdb_cursor_close(cur);
    return out;
}

bool dup_id_exists(MDB_txn* txn, unsigned int dbi, MDB_val key, uint64_t expected_id) {
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbi, &cur) != MDB_SUCCESS) return false;
    MDB_val val{sizeof(uint64_t), &expected_id};
    int rc = mdb_cursor_get(cur, &key, &val, MDB_GET_BOTH);
    mdb_cursor_close(cur);
    return rc == MDB_SUCCESS;
}

uint64_t read_u64_meta(MDB_txn* txn, unsigned int meta_dbi, const char* key_str, uint64_t default_val) {
    MDB_val k{std::strlen(key_str), const_cast<char*>(key_str)};
    MDB_val v{};
    if (mdb_get(txn, meta_dbi, &k, &v) != MDB_SUCCESS || v.mv_size != sizeof(uint64_t)) {
        return default_val;
    }
    uint64_t out = default_val;
    std::memcpy(&out, v.mv_data, sizeof(out));
    return out;
}

int write_u64_meta(MDB_txn* txn, unsigned int meta_dbi, const char* key_str, uint64_t val) {
    MDB_val k{std::strlen(key_str), const_cast<char*>(key_str)};
    MDB_val v{sizeof(uint64_t), &val};
    return mdb_put(txn, meta_dbi, &k, &v, 0);
}

int next_id(MDB_txn* txn, unsigned int meta_dbi, const char* key_str, uint64_t& out) {
    uint64_t cur = read_u64_meta(txn, meta_dbi, key_str, 1);
    out = cur;
    return write_u64_meta(txn, meta_dbi, key_str, cur + 1);
}

// Keeps an allocator ahead of an ID that was stored with an explicit value, so the allocator can
// never hand that ID out again. Auto-assigned IDs advance the allocator through next_id().
bool advance_allocator_past(MDB_txn* txn, unsigned int meta_dbi, const char* key_str, uint64_t id,
                            std::string* error_out) {
    if (id == std::numeric_limits<uint64_t>::max()) {
        set_err(error_out, "ID " + std::to_string(id) + " leaves no successor for " + key_str);
        return false;
    }
    if (read_u64_meta(txn, meta_dbi, key_str, 1) > id) return true;
    const int rc = write_u64_meta(txn, meta_dbi, key_str, id + 1);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, key_str, rc);
        return false;
    }
    return true;
}

std::optional<CatalogFileRecord> get_file_in_txn(MDB_txn* txn, unsigned int files_dbi, uint64_t file_id) {
    MDB_val k{sizeof(uint64_t), &file_id};
    MDB_val v{};
    if (mdb_get(txn, files_dbi, &k, &v) != MDB_SUCCESS) return std::nullopt;
    return decode_file_record(v);
}

std::optional<CatalogMediaMetadata> get_meta_in_txn(MDB_txn* txn, unsigned int meta_dbi, uint64_t file_id) {
    MDB_val k{sizeof(uint64_t), &file_id};
    MDB_val v{};
    if (mdb_get(txn, meta_dbi, &k, &v) != MDB_SUCCESS) return std::nullopt;
    return decode_media_metadata(v);
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::size_t round_up_page(std::size_t n) {
    long page = ::sysconf(_SC_PAGESIZE);
    const std::size_t ps = (page > 0) ? static_cast<std::size_t>(page) : 4096ULL;
    return ((n + ps - 1) / ps) * ps;
}

}  // namespace

// --- Public helpers ---

std::string_view catalog_operation_status_name(CatalogOperationStatus status) {
    switch (status) {
        case CatalogOperationStatus::Planned: return "planned";
        case CatalogOperationStatus::Intent: return "intent";
        case CatalogOperationStatus::Completed: return "completed";
        case CatalogOperationStatus::Failed: return "failed";
        case CatalogOperationStatus::NeedsReview: return "needs_review";
    }
    return "needs_review";
}

std::optional<CatalogOperationStatus> catalog_operation_status_from_name(std::string_view name) {
    if (name == "planned") return CatalogOperationStatus::Planned;
    if (name == "intent") return CatalogOperationStatus::Intent;
    if (name == "completed") return CatalogOperationStatus::Completed;
    if (name == "failed") return CatalogOperationStatus::Failed;
    if (name == "needs_review") return CatalogOperationStatus::NeedsReview;
    return std::nullopt;
}

std::optional<Sha256Digest> sha256_hex_to_raw(std::string_view hex) {
    if (hex.size() != 64) return std::nullopt;
    Sha256Digest out{};
    for (std::size_t i = 0; i < 32; ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

std::string sha256_raw_to_hex(const Sha256Digest& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '\0');
    for (std::size_t i = 0; i < 32; ++i) {
        out[i * 2] = kHex[(digest[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

Sha256Digest sha256_path_raw(std::string_view path) {
    const std::string hex = sha256_bytes(reinterpret_cast<const uint8_t*>(path.data()), path.size());
    return sha256_hex_to_raw(hex).value_or(Sha256Digest{});
}

// --- CatalogStore lifecycle ---

CatalogStore::~CatalogStore() {
    close();
}

CatalogStore::CatalogStore(CatalogStore&& other) noexcept
    : env_(other.env_),
      dbis_(other.dbis_),
      config_(other.config_),
      read_only_(other.read_only_) {
    other.env_ = nullptr;
    other.dbis_ = {};
}

CatalogStore& CatalogStore::operator=(CatalogStore&& other) noexcept {
    if (this != &other) {
        close();
        env_ = other.env_;
        dbis_ = other.dbis_;
        config_ = other.config_;
        read_only_ = other.read_only_;
        other.env_ = nullptr;
        other.dbis_ = {};
    }
    return *this;
}

bool CatalogStore::open_dbis(MDB_txn* txn, bool create, std::string* error_out) {
    const unsigned int cflag = create ? MDB_CREATE : 0;
    auto open_one = [&](const char* name, unsigned int flags, unsigned int& dbi_out) {
        int rc = mdb_dbi_open(txn, name, cflag | flags, &dbi_out);
        if (rc != MDB_SUCCESS) {
            set_lmdb_err(error_out, name, rc);
            return false;
        }
        return true;
    };

    return open_one("meta", 0, dbis_.meta) &&
           open_one("files", MDB_INTEGERKEY, dbis_.files) &&
           open_one("metadata", MDB_INTEGERKEY, dbis_.metadata) &&
           open_one("metadata_raw", MDB_INTEGERKEY, dbis_.metadata_raw) &&
           open_one("fingerprints", MDB_INTEGERKEY, dbis_.fingerprints) &&
           open_one("by_path", kDupIntFlags, dbis_.by_path) &&
           open_one("by_sha256", kDupIntFlags, dbis_.by_sha256) &&
           open_one("by_partial", kDupIntFlags, dbis_.by_partial) &&
           open_one("by_size", kIntDupIntFlags, dbis_.by_size) &&
           open_one("by_dev_inode", kDupIntFlags, dbis_.by_dev_inode) &&
           open_one("by_meta_state", kDupIntFlags, dbis_.by_meta_state) &&
           open_one("by_duration", kIntDupIntFlags, dbis_.by_duration) &&
           open_one("dup_groups", MDB_INTEGERKEY, dbis_.dup_groups) &&
           open_one("recs", MDB_INTEGERKEY, dbis_.recs) &&
           open_one("operations", MDB_INTEGERKEY, dbis_.operations) &&
           open_one("errors", MDB_INTEGERKEY, dbis_.errors);
}

bool CatalogStore::open(const fs::path& path, const CatalogConfig& config, std::string* error_out) {
    close();
    config_ = config;
    read_only_ = config.read_only;

    const bool create = config.open_mode == CatalogOpenMode::CreateIfMissing;
    if (create && config.read_only) {
        set_err(error_out, "A read-only catalog cannot be opened in create mode");
        return false;
    }
    if (config.open_mode != CatalogOpenMode::OpenExisting && !create) {
        set_err(error_out, "Invalid catalog open mode");
        return false;
    }

    std::error_code ec;
    const bool path_exists = fs::exists(path, ec);
    if (ec) {
        set_err(error_out, "Cannot inspect LMDB catalog " + path.string() + ": " + ec.message());
        return false;
    }

    if (!create) {
        if (!path_exists) {
            set_err(error_out, "LMDB catalog does not exist: " + path.string() +
                               "; initialize it explicitly with 'filededup catalog init --db " +
                               path.string() + "'");
            return false;
        }
        if (!fs::is_directory(path, ec) || ec) {
            set_err(error_out, "LMDB catalog path is not a directory: " + path.string());
            return false;
        }
        for (const char* required_file : {"data.mdb", "lock.mdb"}) {
            const fs::path required_path = path / required_file;
            const bool present = fs::is_regular_file(required_path, ec);
            if (ec || !present) {
                set_err(error_out, "Invalid LMDB catalog at " + path.string() +
                                   ": missing or unreadable " + required_file +
                                   "; normal opens never create or repair a catalog");
                return false;
            }
        }
    } else {
        if (path_exists && (!fs::is_directory(path, ec) || ec)) {
            set_err(error_out, "LMDB catalog path is not a directory: " + path.string());
            return false;
        }
        fs::create_directories(path, ec);
        if (ec) {
            set_err(error_out, "Failed to create LMDB directory " + path.string() + ": " + ec.message());
            return false;
        }
    }

    // LMDB relies on local mmap coherence and POSIX lock semantics, which network
    // filesystems (CIFS/NFS) do not guarantee. Warn loudly rather than fail, so an
    // explicitly misconfigured deployment still surfaces the risk without breaking.
    if (filededup::is_network_filesystem(path)) {
        std::fprintf(stderr,
                     "WARNING: LMDB catalog '%s' resides on a network filesystem "
                     "(CIFS/NFS). LMDB requires local mmap coherence and POSIX lock "
                     "semantics; keep the catalog on local storage to avoid corruption "
                     "and lock failures.\n",
                     path.string().c_str());
    }

    int rc = mdb_env_create(&env_);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_env_create", rc);
        env_ = nullptr;
        return false;
    }

    rc = mdb_env_set_maxdbs(env_, config.max_dbs);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_env_set_maxdbs", rc);
        close();
        return false;
    }

    if (config.initial_map_size > 0) {
        rc = mdb_env_set_mapsize(env_, round_up_page(config.initial_map_size));
        if (rc != MDB_SUCCESS) {
            set_lmdb_err(error_out, "mdb_env_set_mapsize", rc);
            close();
            return false;
        }
    }

    const unsigned int env_flags = config.read_only ? MDB_RDONLY : 0;
    rc = mdb_env_open(env_, path.c_str(), env_flags, 0644);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, ("mdb_env_open " + path.string()).c_str(), rc);
        close();
        return false;
    }

    MDB_txn* txn = nullptr;
    rc = mdb_txn_begin(env_, nullptr, config.read_only ? MDB_RDONLY : 0, &txn);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_txn_begin", rc);
        close();
        return false;
    }

    // Existing catalogs must already contain every required named DBI. Only explicit
    // creation mode may create a new schema or add missing DBIs.
    if (!open_dbis(txn, create, error_out)) {
        if (error_out && !create) {
            *error_out = "Invalid or incompatible LMDB catalog at " + path.string() + ": " + *error_out;
        }
        mdb_txn_abort(txn);
        close();
        return false;
    }

    const uint64_t existing_ver = read_u64_meta(txn, dbis_.meta, kMetaSchemaVersion, 0);
    if (existing_ver == 0) {
        if (!create) {
            set_err(error_out, "Invalid LMDB catalog at " + path.string() + ": schema_version is missing");
            mdb_txn_abort(txn);
            close();
            return false;
        }
        rc = write_u64_meta(txn, dbis_.meta, kMetaSchemaVersion, kCatalogSchemaVersion);
        if (rc != MDB_SUCCESS) {
            set_lmdb_err(error_out, "write schema_version", rc);
            mdb_txn_abort(txn);
            close();
            return false;
        }
    } else if (existing_ver != kCatalogSchemaVersion) {
        set_err(error_out, "Unsupported LMDB catalog schema version " + std::to_string(existing_ver) +
                           " at " + path.string() + "; supported version is " +
                           std::to_string(kCatalogSchemaVersion));
        mdb_txn_abort(txn);
        close();
        return false;
    }

    // Commit read-only transactions too so the opened MDB_dbi handles remain valid.
    rc = mdb_txn_commit(txn);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_txn_commit (catalog open)", rc);
        close();
        return false;
    }

    return true;
}

void CatalogStore::close() {
    if (env_) {
        mdb_env_close(env_);
        env_ = nullptr;
    }
    dbis_ = {};
}

std::size_t CatalogStore::map_size() const {
    if (!env_) return 0;
    MDB_envinfo info{};
    if (mdb_env_info(env_, &info) != MDB_SUCCESS) return 0;
    return info.me_mapsize;
}

uint32_t CatalogStore::schema_version() const {
    if (!env_) return 0;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return 0;
    uint64_t ver = read_u64_meta(txn, dbis_.meta, kMetaSchemaVersion, 0);
    mdb_txn_abort(txn);
    return static_cast<uint32_t>(ver);
}

bool CatalogStore::grow_map_locked(std::string* error_out) {
    if (!env_) return false;
    MDB_envinfo info{};
    int rc = mdb_env_info(env_, &info);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_env_info", rc);
        return false;
    }
    const std::size_t current = info.me_mapsize;
    const std::size_t step = std::max<std::size_t>(current, 4ULL * 1024ULL * 1024ULL);
    if (current > std::numeric_limits<std::size_t>::max() - step) {
        set_err(error_out, "LMDB map size overflow");
        return false;
    }
    const std::size_t next = round_up_page(current + step);
    rc = mdb_env_set_mapsize(env_, next);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_env_set_mapsize (grow)", rc);
        return false;
    }
    return true;
}

// --- WriteBatch ---

CatalogStore::WriteBatch::WriteBatch(CatalogStore* store, MDB_txn* txn, std::unique_lock<std::mutex> lock)
    : store_(store), txn_(txn), lock_(std::move(lock)), active_(true) {}

CatalogStore::WriteBatch::~WriteBatch() {
    abort();
}

CatalogStore::WriteBatch::WriteBatch(WriteBatch&& other) noexcept
    : store_(other.store_),
      txn_(other.txn_),
      lock_(std::move(other.lock_)),
      active_(other.active_),
      last_rc_(other.last_rc_) {
    other.store_ = nullptr;
    other.txn_ = nullptr;
    other.active_ = false;
}

CatalogStore::WriteBatch& CatalogStore::WriteBatch::operator=(WriteBatch&& other) noexcept {
    if (this != &other) {
        abort();
        store_ = other.store_;
        txn_ = other.txn_;
        lock_ = std::move(other.lock_);
        active_ = other.active_;
        last_rc_ = other.last_rc_;
        other.store_ = nullptr;
        other.txn_ = nullptr;
        other.active_ = false;
    }
    return *this;
}

int CatalogStore::WriteBatch::commit_raw() {
    if (!active_ || !txn_) return MDB_BAD_TXN;
    if (last_rc_ == MDB_MAP_FULL) {
        abort();
        return MDB_MAP_FULL;
    }
    int rc = mdb_txn_commit(txn_);
    txn_ = nullptr;
    active_ = false;
    if (lock_.owns_lock()) lock_.unlock();
    return rc;
}

bool CatalogStore::WriteBatch::commit(std::string* error_out) {
    int rc = commit_raw();
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_txn_commit", rc);
        return false;
    }
    return true;
}

void CatalogStore::WriteBatch::abort() {
    if (active_ && txn_) {
        mdb_txn_abort(txn_);
    }
    txn_ = nullptr;
    active_ = false;
    if (lock_.owns_lock()) lock_.unlock();
}

namespace {

int remove_file_secondary_indexes(MDB_txn* txn,
                                  unsigned int by_path,
                                  unsigned int by_sha256,
                                  unsigned int by_partial,
                                  unsigned int by_size,
                                  unsigned int by_dev_inode,
                                  unsigned int by_meta_state,
                                  const CatalogFileRecord& old_rec) {
    int rc = MDB_SUCCESS;
    Sha256Digest ph = sha256_path_raw(old_rec.path);
    rc = del_dup_id(txn, by_path, {ph.size(), ph.data()}, old_rec.file_id);
    if (rc != MDB_SUCCESS) return rc;

    if (old_rec.has_full_sha256) {
        Sha256Digest h = old_rec.full_sha256;
        rc = del_dup_id(txn, by_sha256, {h.size(), h.data()}, old_rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    if (old_rec.has_partial_sha256) {
        Sha256Digest h = old_rec.partial_sha256;
        rc = del_dup_id(txn, by_partial, {h.size(), h.data()}, old_rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    uint64_t sz = old_rec.size_bytes;
    rc = del_dup_id(txn, by_size, {sizeof(uint64_t), &sz}, old_rec.file_id);
    if (rc != MDB_SUCCESS) return rc;

    if (old_rec.has_dev_inode) {
        auto dik = make_dev_inode_key(old_rec.device_id, old_rec.inode);
        rc = del_dup_id(txn, by_dev_inode, {dik.size(), dik.data()}, old_rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    uint8_t st = static_cast<uint8_t>(old_rec.metadata_state);
    rc = del_dup_id(txn, by_meta_state, {sizeof(uint8_t), &st}, old_rec.file_id);
    return rc;
}

int insert_file_secondary_indexes(MDB_txn* txn,
                                  unsigned int by_path,
                                  unsigned int by_sha256,
                                  unsigned int by_partial,
                                  unsigned int by_size,
                                  unsigned int by_dev_inode,
                                  unsigned int by_meta_state,
                                  const CatalogFileRecord& rec) {
    int rc = MDB_SUCCESS;
    Sha256Digest ph = sha256_path_raw(rec.path);
    rc = put_dup_id(txn, by_path, {ph.size(), ph.data()}, rec.file_id);
    if (rc != MDB_SUCCESS) return rc;

    if (rec.has_full_sha256) {
        Sha256Digest h = rec.full_sha256;
        rc = put_dup_id(txn, by_sha256, {h.size(), h.data()}, rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    if (rec.has_partial_sha256) {
        Sha256Digest h = rec.partial_sha256;
        rc = put_dup_id(txn, by_partial, {h.size(), h.data()}, rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    uint64_t sz = rec.size_bytes;
    rc = put_dup_id(txn, by_size, {sizeof(uint64_t), &sz}, rec.file_id);
    if (rc != MDB_SUCCESS) return rc;

    if (rec.has_dev_inode) {
        auto dik = make_dev_inode_key(rec.device_id, rec.inode);
        rc = put_dup_id(txn, by_dev_inode, {dik.size(), dik.data()}, rec.file_id);
        if (rc != MDB_SUCCESS) return rc;
    }
    uint8_t st = static_cast<uint8_t>(rec.metadata_state);
    rc = put_dup_id(txn, by_meta_state, {sizeof(uint8_t), &st}, rec.file_id);
    return rc;
}

std::optional<uint64_t> find_id_by_path_in_txn(MDB_txn* txn,
                                               unsigned int files_dbi,
                                               unsigned int by_path_dbi,
                                               std::string_view path) {
    Sha256Digest ph = sha256_path_raw(path);
    auto candidates = collect_dup_ids(txn, by_path_dbi, {ph.size(), ph.data()});
    for (uint64_t id : candidates) {
        auto rec = get_file_in_txn(txn, files_dbi, id);
        if (rec && rec->path == path) return id;
    }
    return std::nullopt;
}

}  // namespace

uint64_t CatalogStore::WriteBatch::upsert_file(const CatalogFileRecord& input, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return 0;
    }
    if (input.path.empty()) {
        set_err(error_out, "CatalogFileRecord.path must not be empty");
        return 0;
    }

    CatalogFileRecord rec = input;
    auto& d = store_->dbis_;

    // Enforce unique path across distinct file_ids.
    if (auto existing_path_id = find_id_by_path_in_txn(txn_, d.files, d.by_path, rec.path)) {
        if (rec.file_id == 0) {
            rec.file_id = *existing_path_id;
        } else if (rec.file_id != *existing_path_id) {
            set_err(error_out, "Path already registered under a different file_id");
            return 0;
        }
    }

    if (rec.file_id == 0) {
        int rc = next_id(txn_, d.meta, kMetaNextFileId, rec.file_id);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "allocate file_id", rc);
            return 0;
        }
    }
    if (!advance_allocator_past(txn_, d.meta, kMetaNextFileId, rec.file_id, error_out)) return 0;

    if (auto old_rec = get_file_in_txn(txn_, d.files, rec.file_id)) {
        int rc = remove_file_secondary_indexes(txn_, d.by_path, d.by_sha256, d.by_partial,
                                               d.by_size, d.by_dev_inode, d.by_meta_state, *old_rec);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "remove old secondary indexes", rc);
            return 0;
        }
    }

    auto encoded = encode_file_record(rec);
    MDB_val k{sizeof(uint64_t), &rec.file_id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, d.files, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put files", rc);
        return 0;
    }

    rc = insert_file_secondary_indexes(txn_, d.by_path, d.by_sha256, d.by_partial,
                                       d.by_size, d.by_dev_inode, d.by_meta_state, rec);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "insert secondary indexes", rc);
        return 0;
    }

    return rec.file_id;
}

bool CatalogStore::WriteBatch::update_path(uint64_t file_id, std::string_view new_path, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto rec = get_file_in_txn(txn_, store_->dbis_.files, file_id);
    if (!rec) {
        set_err(error_out, "file_id not found");
        return false;
    }
    rec->path.assign(new_path.data(), new_path.size());
    return upsert_file(*rec, error_out) != 0;
}

bool CatalogStore::WriteBatch::set_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto rec = get_file_in_txn(txn_, store_->dbis_.files, file_id);
    if (!rec) {
        set_err(error_out, "file_id not found");
        return false;
    }
    rec->has_full_sha256 = true;
    rec->full_sha256 = digest;
    rec->hash_state = HashState::Full;
    return upsert_file(*rec, error_out) != 0;
}

bool CatalogStore::WriteBatch::set_partial_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto rec = get_file_in_txn(txn_, store_->dbis_.files, file_id);
    if (!rec) {
        set_err(error_out, "file_id not found");
        return false;
    }
    rec->has_partial_sha256 = true;
    rec->partial_sha256 = digest;
    if (rec->hash_state == HashState::Pending) rec->hash_state = HashState::Partial;
    return upsert_file(*rec, error_out) != 0;
}

bool CatalogStore::WriteBatch::set_meta_state(uint64_t file_id, MetadataState state, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto rec = get_file_in_txn(txn_, store_->dbis_.files, file_id);
    if (!rec) {
        set_err(error_out, "file_id not found");
        return false;
    }
    rec->metadata_state = state;
    return upsert_file(*rec, error_out) != 0;
}

bool CatalogStore::WriteBatch::delete_file(uint64_t file_id, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto& d = store_->dbis_;
    auto old_rec = get_file_in_txn(txn_, d.files, file_id);
    if (!old_rec) return true;

    int rc = remove_file_secondary_indexes(txn_, d.by_path, d.by_sha256, d.by_partial,
                                           d.by_size, d.by_dev_inode, d.by_meta_state, *old_rec);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "remove secondary indexes on delete", rc);
        return false;
    }

    if (auto old_meta = get_meta_in_txn(txn_, d.metadata, file_id)) {
        if (old_meta->has_duration) {
            uint64_t ms = duration_to_ms(old_meta->duration_seconds);
            rc = del_dup_id(txn_, d.by_duration, {sizeof(uint64_t), &ms}, file_id);
            if (rc != MDB_SUCCESS) {
                last_rc_ = rc;
                set_lmdb_err(error_out, "remove by_duration on delete", rc);
                return false;
            }
        }
    }

    MDB_val k{sizeof(uint64_t), &file_id};
    for (unsigned int dbi : {d.files, d.metadata, d.metadata_raw, d.fingerprints}) {
        rc = mdb_del(txn_, dbi, &k, nullptr);
        if (rc != MDB_SUCCESS && rc != MDB_NOTFOUND) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "delete file data", rc);
            return false;
        }
    }
    return true;
}

bool CatalogStore::WriteBatch::put_metadata(const CatalogMediaMetadata& meta, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    if (meta.file_id == 0) {
        set_err(error_out, "CatalogMediaMetadata.file_id must be non-zero");
        return false;
    }
    auto& d = store_->dbis_;
    if (auto old_meta = get_meta_in_txn(txn_, d.metadata, meta.file_id)) {
        if (old_meta->has_duration) {
            uint64_t old_ms = duration_to_ms(old_meta->duration_seconds);
            int rc = del_dup_id(txn_, d.by_duration, {sizeof(uint64_t), &old_ms}, meta.file_id);
            if (rc != MDB_SUCCESS) {
                last_rc_ = rc;
                set_lmdb_err(error_out, "remove old by_duration", rc);
                return false;
            }
        }
    }

    auto encoded = encode_media_metadata(meta);
    uint64_t id = meta.file_id;
    MDB_val k{sizeof(uint64_t), &id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, d.metadata, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put metadata", rc);
        return false;
    }

    if (meta.has_duration) {
        uint64_t ms = duration_to_ms(meta.duration_seconds);
        rc = put_dup_id(txn_, d.by_duration, {sizeof(uint64_t), &ms}, id);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "put by_duration", rc);
            return false;
        }
    }
    return true;
}

bool CatalogStore::WriteBatch::put_raw_metadata(const CatalogRawMetadata& raw, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    if (raw.file_id == 0) {
        set_err(error_out, "CatalogRawMetadata.file_id must be non-zero");
        return false;
    }
    auto encoded = encode_raw_metadata(raw);
    uint64_t id = raw.file_id;
    MDB_val k{sizeof(uint64_t), &id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.metadata_raw, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put metadata_raw", rc);
        return false;
    }
    return true;
}

bool CatalogStore::WriteBatch::put_fingerprints(const CatalogFingerprints& fp, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    if (fp.file_id == 0) {
        set_err(error_out, "CatalogFingerprints.file_id must be non-zero");
        return false;
    }
    auto encoded = encode_fingerprints(fp);
    uint64_t id = fp.file_id;
    MDB_val k{sizeof(uint64_t), &id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.fingerprints, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put fingerprints", rc);
        return false;
    }
    return true;
}

uint64_t CatalogStore::WriteBatch::put_duplicate_group(const CatalogDuplicateGroup& input, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return 0;
    }
    CatalogDuplicateGroup g = input;
    if (g.group_id == 0) {
        int rc = next_id(txn_, store_->dbis_.meta, kMetaNextGroupId, g.group_id);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "allocate group_id", rc);
            return 0;
        }
    }
    if (!advance_allocator_past(txn_, store_->dbis_.meta, kMetaNextGroupId, g.group_id, error_out)) return 0;
    auto encoded = encode_dup_group(g);
    MDB_val k{sizeof(uint64_t), &g.group_id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.dup_groups, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put dup_groups", rc);
        return 0;
    }
    return g.group_id;
}

bool CatalogStore::WriteBatch::clear_duplicate_groups(std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    auto& d = store_->dbis_;
    int rc = mdb_drop(txn_, d.dup_groups, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "clear dup_groups", rc);
        return false;
    }
    rc = write_u64_meta(txn_, d.meta, kMetaNextGroupId, 1);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "reset next_group_id", rc);
        return false;
    }
    return true;
}

bool CatalogStore::WriteBatch::put_recommendation(const CatalogRecommendation& rec, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    if (rec.group_id == 0) {
        set_err(error_out, "CatalogRecommendation.group_id must be non-zero");
        return false;
    }
    auto encoded = encode_rec(rec);
    uint64_t id = rec.group_id;
    MDB_val k{sizeof(uint64_t), &id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.recs, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put recs", rc);
        return false;
    }
    return true;
}

bool CatalogStore::WriteBatch::clear_recommendations(std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    int rc = mdb_drop(txn_, store_->dbis_.recs, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "clear recs", rc);
        return false;
    }
    return true;
}

uint64_t CatalogStore::WriteBatch::append_operation(const CatalogOperation& input, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return 0;
    }
    if (input.file_id == 0 || input.workflow.empty()) {
        set_err(error_out, "CatalogOperation requires a non-zero file_id and a workflow");
        return 0;
    }
    if (input.status == CatalogOperationStatus::Intent &&
        (input.old_path.empty() || input.new_path.empty() || !input.has_expected_sha256)) {
        set_err(error_out, "An operation intent requires old/new paths and an expected SHA-256");
        return 0;
    }
    CatalogOperation op = input;
    if (op.op_id == 0) {
        int rc = next_id(txn_, store_->dbis_.meta, kMetaNextOpId, op.op_id);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "allocate op_id", rc);
            return 0;
        }
    }
    if (!advance_allocator_past(txn_, store_->dbis_.meta, kMetaNextOpId, op.op_id, error_out)) return 0;
    auto encoded = encode_operation(op);
    MDB_val k{sizeof(uint64_t), &op.op_id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.operations, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put operations", rc);
        return 0;
    }
    return op.op_id;
}

bool CatalogStore::WriteBatch::update_operation_status(uint64_t op_id,
                                                       CatalogOperationStatus status,
                                                       std::string_view reason,
                                                       std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    MDB_val k{sizeof(uint64_t), &op_id};
    MDB_val v{};
    int rc = mdb_get(txn_, store_->dbis_.operations, &k, &v);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "get operation for status update", rc);
        return false;
    }
    auto op = decode_operation(v);
    if (!op || op->op_id != op_id) {
        set_err(error_out, "Cannot decode operation " + std::to_string(op_id));
        return false;
    }
    op->status = status;
    if (!reason.empty()) op->reason.assign(reason.data(), reason.size());
    if (op->status == CatalogOperationStatus::Intent &&
        (op->old_path.empty() || op->new_path.empty() || !op->has_expected_sha256)) {
        set_err(error_out, "An operation intent requires old/new paths and an expected SHA-256");
        return false;
    }
    auto encoded = encode_operation(*op);
    v = MDB_val{encoded.size(), encoded.data()};
    rc = mdb_put(txn_, store_->dbis_.operations, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "update operation status", rc);
        return false;
    }
    return true;
}

uint64_t CatalogStore::WriteBatch::append_error(const CatalogErrorRecord& input, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return 0;
    }
    CatalogErrorRecord err = input;
    if (err.err_id == 0) {
        int rc = next_id(txn_, store_->dbis_.meta, kMetaNextErrId, err.err_id);
        if (rc != MDB_SUCCESS) {
            last_rc_ = rc;
            set_lmdb_err(error_out, "allocate err_id", rc);
            return 0;
        }
    }
    if (!advance_allocator_past(txn_, store_->dbis_.meta, kMetaNextErrId, err.err_id, error_out)) return 0;
    auto encoded = encode_error(err);
    MDB_val k{sizeof(uint64_t), &err.err_id};
    MDB_val v{encoded.size(), encoded.data()};
    int rc = mdb_put(txn_, store_->dbis_.errors, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put errors", rc);
        return 0;
    }
    return err.err_id;
}

bool CatalogStore::WriteBatch::set_meta_string(std::string_view key, std::string_view value, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    MDB_val k{key.size(), const_cast<char*>(key.data())};
    MDB_val v{value.size(), const_cast<char*>(value.data())};
    int rc = mdb_put(txn_, store_->dbis_.meta, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put meta", rc);
        return false;
    }
    return true;
}

bool CatalogStore::WriteBatch::set_meta_u64(std::string_view key, uint64_t value, std::string* error_out) {
    if (!active_ || !txn_) {
        set_err(error_out, "WriteBatch is not active");
        return false;
    }
    MDB_val k{key.size(), const_cast<char*>(key.data())};
    MDB_val v{sizeof(uint64_t), &value};
    int rc = mdb_put(txn_, store_->dbis_.meta, &k, &v, 0);
    if (rc != MDB_SUCCESS) {
        last_rc_ = rc;
        set_lmdb_err(error_out, "put meta u64", rc);
        return false;
    }
    return true;
}

bool CatalogStore::WriteBatch::contains(CatalogTable table, uint64_t id) const {
    if (!active_ || !txn_ || id == 0) return false;
    const auto& d = store_->dbis_;
    unsigned int dbi = 0;
    switch (table) {
        case CatalogTable::Files: dbi = d.files; break;
        case CatalogTable::Metadata: dbi = d.metadata; break;
        case CatalogTable::RawMetadata: dbi = d.metadata_raw; break;
        case CatalogTable::Fingerprints: dbi = d.fingerprints; break;
        case CatalogTable::DuplicateGroups: dbi = d.dup_groups; break;
        case CatalogTable::Recommendations: dbi = d.recs; break;
        case CatalogTable::Operations: dbi = d.operations; break;
        case CatalogTable::Errors: dbi = d.errors; break;
    }
    MDB_val k{sizeof(uint64_t), &id};
    MDB_val v{};
    return mdb_get(txn_, dbi, &k, &v) == MDB_SUCCESS;
}

// --- Transaction orchestration ---

std::optional<CatalogStore::WriteBatch> CatalogStore::begin_write(std::string* error_out) {
    if (!env_) {
        set_err(error_out, "CatalogStore is not open");
        return std::nullopt;
    }
    if (read_only_) {
        set_err(error_out, "CatalogStore is opened read-only");
        return std::nullopt;
    }
    std::unique_lock<std::mutex> lock(write_mutex_);
    MDB_txn* txn = nullptr;
    int rc = mdb_txn_begin(env_, nullptr, 0, &txn);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_txn_begin (write)", rc);
        return std::nullopt;
    }
    return WriteBatch(this, txn, std::move(lock));
}

bool CatalogStore::with_write_txn(const std::function<bool(WriteBatch&)>& fn, std::string* error_out) {
    if (!env_) {
        set_err(error_out, "CatalogStore is not open");
        return false;
    }
    if (read_only_) {
        set_err(error_out, "CatalogStore is opened read-only");
        return false;
    }

    const unsigned int max_attempts = config_.auto_grow ? (config_.max_grow_retries + 1) : 1;
    for (unsigned int attempt = 0; attempt < max_attempts; ++attempt) {
        std::unique_lock<std::mutex> lock(write_mutex_);
        MDB_txn* txn = nullptr;
        int rc = mdb_txn_begin(env_, nullptr, 0, &txn);
        if (rc != MDB_SUCCESS) {
            set_lmdb_err(error_out, "mdb_txn_begin (write)", rc);
            return false;
        }

        WriteBatch batch(this, txn, std::move(lock));
        bool ok = fn(batch);
        if (!ok) {
            const bool map_full = (batch.last_rc_ == MDB_MAP_FULL);
            batch.abort();
            if (map_full && config_.auto_grow && attempt + 1 < max_attempts) {
                std::lock_guard<std::mutex> grow_lock(write_mutex_);
                if (!grow_map_locked(error_out)) return false;
                continue;
            }
            return false;
        }

        rc = batch.commit_raw();
        if (rc == MDB_SUCCESS) return true;
        if (rc == MDB_MAP_FULL && config_.auto_grow && attempt + 1 < max_attempts) {
            std::lock_guard<std::mutex> grow_lock(write_mutex_);
            if (!grow_map_locked(error_out)) return false;
            continue;
        }
        set_lmdb_err(error_out, "mdb_txn_commit", rc);
        return false;
    }
    set_err(error_out, "Exceeded max LMDB map-grow retries");
    return false;
}

// --- Convenience mutators ---

std::optional<uint64_t> CatalogStore::upsert_file(const CatalogFileRecord& record, std::string* error_out) {
    uint64_t assigned = 0;
    bool ok = with_write_txn([&](WriteBatch& b) {
        assigned = b.upsert_file(record, error_out);
        return assigned != 0;
    }, error_out);
    return ok ? std::optional<uint64_t>(assigned) : std::nullopt;
}

bool CatalogStore::update_path(uint64_t file_id, std::string_view new_path, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.update_path(file_id, new_path, error_out); }, error_out);
}

bool CatalogStore::set_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.set_sha256(file_id, digest, error_out); }, error_out);
}

bool CatalogStore::set_partial_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.set_partial_sha256(file_id, digest, error_out); }, error_out);
}

bool CatalogStore::set_meta_state(uint64_t file_id, MetadataState state, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.set_meta_state(file_id, state, error_out); }, error_out);
}

bool CatalogStore::delete_file(uint64_t file_id, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.delete_file(file_id, error_out); }, error_out);
}

bool CatalogStore::put_metadata(const CatalogMediaMetadata& meta, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.put_metadata(meta, error_out); }, error_out);
}

bool CatalogStore::put_raw_metadata(const CatalogRawMetadata& raw, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.put_raw_metadata(raw, error_out); }, error_out);
}

bool CatalogStore::put_fingerprints(const CatalogFingerprints& fp, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.put_fingerprints(fp, error_out); }, error_out);
}

std::optional<uint64_t> CatalogStore::put_duplicate_group(const CatalogDuplicateGroup& group, std::string* error_out) {
    uint64_t assigned = 0;
    bool ok = with_write_txn([&](WriteBatch& b) {
        assigned = b.put_duplicate_group(group, error_out);
        return assigned != 0;
    }, error_out);
    return ok ? std::optional<uint64_t>(assigned) : std::nullopt;
}

bool CatalogStore::put_recommendation(const CatalogRecommendation& rec, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) { return b.put_recommendation(rec, error_out); }, error_out);
}

std::optional<uint64_t> CatalogStore::append_operation(const CatalogOperation& op, std::string* error_out) {
    uint64_t assigned = 0;
    bool ok = with_write_txn([&](WriteBatch& b) {
        assigned = b.append_operation(op, error_out);
        return assigned != 0;
    }, error_out);
    return ok ? std::optional<uint64_t>(assigned) : std::nullopt;
}

bool CatalogStore::update_operation_status(uint64_t op_id, CatalogOperationStatus status,
                                           std::string_view reason, std::string* error_out) {
    return with_write_txn([&](WriteBatch& b) {
        return b.update_operation_status(op_id, status, reason, error_out);
    }, error_out);
}

std::optional<uint64_t> CatalogStore::append_error(const CatalogErrorRecord& err, std::string* error_out) {
    uint64_t assigned = 0;
    bool ok = with_write_txn([&](WriteBatch& b) {
        assigned = b.append_error(err, error_out);
        return assigned != 0;
    }, error_out);
    return ok ? std::optional<uint64_t>(assigned) : std::nullopt;
}

// --- Read lookups ---

std::optional<std::string> CatalogStore::get_meta_string(std::string_view key) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{key.size(), const_cast<char*>(key.data())};
    MDB_val v{};
    std::optional<std::string> res;
    if (mdb_get(txn, dbis_.meta, &k, &v) == MDB_SUCCESS) {
        res.emplace(static_cast<const char*>(v.mv_data), v.mv_size);
    }
    mdb_txn_abort(txn);
    return res;
}

std::optional<CatalogFileRecord> CatalogStore::get_file_by_id(uint64_t file_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    auto res = get_file_in_txn(txn, dbis_.files, file_id);
    mdb_txn_abort(txn);
    return res;
}

std::optional<CatalogFileRecord> CatalogStore::find_file_by_path_in_txn(MDB_txn* txn,
                                                                       std::string_view path) const {
    std::optional<CatalogFileRecord> res;
    Sha256Digest ph = sha256_path_raw(path);
    auto candidates = collect_dup_ids(txn, dbis_.by_path, {ph.size(), ph.data()});
    for (uint64_t id : candidates) {
        auto rec = get_file_in_txn(txn, dbis_.files, id);
        if (rec && rec->path == path) {
            res = std::move(rec);
            break;
        }
    }
    return res;
}

std::vector<uint64_t> CatalogStore::find_files_by_sha256_in_txn(MDB_txn* txn,
                                                                const Sha256Digest& digest) const {
    Sha256Digest copy = digest;
    return collect_dup_ids(txn, dbis_.by_sha256, {copy.size(), copy.data()});
}

std::optional<CatalogFileRecord> CatalogStore::find_file_by_path(std::string_view path) const {
    if (!env_ || path.empty()) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    auto res = find_file_by_path_in_txn(txn, path);
    mdb_txn_abort(txn);
    return res;
}

std::vector<uint64_t> CatalogStore::find_files_by_sha256(const Sha256Digest& digest) const {
    if (!env_) return {};
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return {};
    auto ids = find_files_by_sha256_in_txn(txn, digest);
    mdb_txn_abort(txn);
    return ids;
}

std::optional<CatalogStore::ReadSnapshot> CatalogStore::begin_read(std::string* error_out) const {
    if (!env_) {
        set_err(error_out, "CatalogStore is not open");
        return std::nullopt;
    }
    MDB_txn* txn = nullptr;
    int rc = mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_txn_begin (read)", rc);
        return std::nullopt;
    }
    return ReadSnapshot(this, txn);
}

CatalogStore::ReadSnapshot::ReadSnapshot(const CatalogStore* store, MDB_txn* txn)
    : store_(store), txn_(txn) {}

CatalogStore::ReadSnapshot::~ReadSnapshot() {
    if (txn_) mdb_txn_abort(txn_);
}

CatalogStore::ReadSnapshot::ReadSnapshot(ReadSnapshot&& other) noexcept
    : store_(other.store_), txn_(other.txn_) {
    other.txn_ = nullptr;
    other.store_ = nullptr;
}

CatalogStore::ReadSnapshot& CatalogStore::ReadSnapshot::operator=(ReadSnapshot&& other) noexcept {
    if (this != &other) {
        if (txn_) mdb_txn_abort(txn_);
        store_ = other.store_;
        txn_ = other.txn_;
        other.txn_ = nullptr;
        other.store_ = nullptr;
    }
    return *this;
}

std::optional<CatalogFileRecord> CatalogStore::ReadSnapshot::find_file_by_path(std::string_view path) const {
    if (!txn_ || path.empty()) return std::nullopt;
    return store_->find_file_by_path_in_txn(txn_, path);
}

std::vector<uint64_t> CatalogStore::ReadSnapshot::find_files_by_sha256(const Sha256Digest& digest) const {
    if (!txn_) return {};
    return store_->find_files_by_sha256_in_txn(txn_, digest);
}

namespace {

// Scans every entry of `dbi` in key order within `txn`. Stops when `fn` returns false; fails
// (without invoking `fn` on the bad entry) when a stored value cannot be decoded.
template <typename Decode, typename Fn>
bool snapshot_scan(MDB_txn* txn, unsigned int dbi, const char* table_name, Decode decode, Fn&& fn,
                   std::string* error_out) {
    MDB_cursor* cur = nullptr;
    int rc = mdb_cursor_open(txn, dbi, &cur);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, (std::string("open cursor on ") + table_name).c_str(), rc);
        return false;
    }
    bool ok = true;
    MDB_val k{}, v{};
    for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS;
         rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
        auto rec = decode(v);
        if (!rec) {
            set_err(error_out, std::string("Corrupt record in ") + table_name + " DBI");
            ok = false;
            break;
        }
        if (!fn(*rec)) break;
    }
    mdb_cursor_close(cur);
    return ok;
}

}  // namespace

bool CatalogStore::ReadSnapshot::for_each_file(const std::function<bool(const CatalogFileRecord&)>& fn,
                                               std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.files, "files", decode_file_record, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_metadata(const std::function<bool(const CatalogMediaMetadata&)>& fn,
                                                   std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.metadata, "metadata", decode_media_metadata, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_raw_metadata(const std::function<bool(const CatalogRawMetadata&)>& fn,
                                                       std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.metadata_raw, "metadata_raw", decode_raw_metadata, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_fingerprints(
    const std::function<bool(const CatalogFingerprints&)>& fn, std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.fingerprints, "fingerprints", decode_fingerprints, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_duplicate_group(
    const std::function<bool(const CatalogDuplicateGroup&)>& fn, std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.dup_groups, "dup_groups", decode_dup_group, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_recommendation(
    const std::function<bool(const CatalogRecommendation&)>& fn, std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.recs, "recs", decode_rec, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_operation(const std::function<bool(const CatalogOperation&)>& fn,
                                                    std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.operations, "operations", decode_operation, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_error(const std::function<bool(const CatalogErrorRecord&)>& fn,
                                                std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    return snapshot_scan(txn_, store_->dbis_.errors, "errors", decode_error, fn, error_out);
}

bool CatalogStore::ReadSnapshot::for_each_meta(
    const std::function<bool(std::string_view, std::string_view)>& fn, std::string* error_out) const {
    if (!txn_) { set_err(error_out, "ReadSnapshot is not active"); return false; }
    if (!fn) return true;
    MDB_cursor* cur = nullptr;
    int rc = mdb_cursor_open(txn_, store_->dbis_.meta, &cur);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "open cursor on meta", rc);
        return false;
    }
    MDB_val k{}, v{};
    for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS;
         rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
        const std::string_view key(static_cast<const char*>(k.mv_data), k.mv_size);
        const std::string_view value(static_cast<const char*>(v.mv_data), v.mv_size);
        if (!fn(key, value)) break;
    }
    mdb_cursor_close(cur);
    return true;
}

std::optional<uint64_t> CatalogStore::ReadSnapshot::get_meta_u64(std::string_view key) const {
    if (!txn_) return std::nullopt;
    MDB_val k{key.size(), const_cast<char*>(key.data())};
    MDB_val v{};
    if (mdb_get(txn_, store_->dbis_.meta, &k, &v) != MDB_SUCCESS || v.mv_size != sizeof(uint64_t)) {
        return std::nullopt;
    }
    uint64_t out = 0;
    std::memcpy(&out, v.mv_data, sizeof(out));
    return out;
}

std::optional<uint64_t> CatalogStore::ReadSnapshot::largest_id(CatalogTable table) const {
    if (!txn_) return std::nullopt;
    const auto& d = store_->dbis_;
    unsigned int dbi = 0;
    switch (table) {
        case CatalogTable::Files: dbi = d.files; break;
        case CatalogTable::Metadata: dbi = d.metadata; break;
        case CatalogTable::RawMetadata: dbi = d.metadata_raw; break;
        case CatalogTable::Fingerprints: dbi = d.fingerprints; break;
        case CatalogTable::DuplicateGroups: dbi = d.dup_groups; break;
        case CatalogTable::Recommendations: dbi = d.recs; break;
        case CatalogTable::Operations: dbi = d.operations; break;
        case CatalogTable::Errors: dbi = d.errors; break;
    }
    // Primary tables are keyed by their integer ID (MDB_INTEGERKEY), so the last key is the largest.
    MDB_cursor* cursor = nullptr;
    if (mdb_cursor_open(txn_, dbi, &cursor) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{};
    MDB_val v{};
    std::optional<uint64_t> out;
    if (mdb_cursor_get(cursor, &k, &v, MDB_LAST) == MDB_SUCCESS && k.mv_size == sizeof(uint64_t)) {
        uint64_t id = 0;
        std::memcpy(&id, k.mv_data, sizeof(id));
        out = id;
    }
    mdb_cursor_close(cursor);
    return out;
}

std::vector<uint64_t> CatalogStore::find_files_by_partial_sha256(const Sha256Digest& digest) const {
    if (!env_) return {};
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return {};
    Sha256Digest copy = digest;
    auto ids = collect_dup_ids(txn, dbis_.by_partial, {copy.size(), copy.data()});
    mdb_txn_abort(txn);
    return ids;
}

std::vector<uint64_t> CatalogStore::find_files_by_size(uint64_t size_bytes) const {
    if (!env_) return {};
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return {};
    auto ids = collect_dup_ids(txn, dbis_.by_size, {sizeof(uint64_t), &size_bytes});
    mdb_txn_abort(txn);
    return ids;
}

std::vector<uint64_t> CatalogStore::find_files_by_dev_inode(uint64_t device_id, uint64_t inode) const {
    if (!env_) return {};
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return {};
    auto dik = make_dev_inode_key(device_id, inode);
    auto ids = collect_dup_ids(txn, dbis_.by_dev_inode, {dik.size(), dik.data()});
    mdb_txn_abort(txn);
    return ids;
}

std::vector<uint64_t> CatalogStore::find_files_by_meta_state(MetadataState state, std::size_t limit) const {
    if (!env_) return {};
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return {};
    uint8_t st = static_cast<uint8_t>(state);
    auto ids = collect_dup_ids(txn, dbis_.by_meta_state, {sizeof(uint8_t), &st}, limit);
    mdb_txn_abort(txn);
    return ids;
}

std::vector<uint64_t> CatalogStore::find_files_by_duration_range(double min_seconds, double max_seconds) const {
    std::vector<uint64_t> out;
    if (!env_ || max_seconds < min_seconds) return out;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return out;

    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.by_duration, &cur) == MDB_SUCCESS) {
        uint64_t min_ms = duration_to_ms(min_seconds);
        uint64_t max_ms = duration_to_ms(max_seconds);
        MDB_val k{sizeof(uint64_t), &min_ms};
        MDB_val v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_SET_RANGE);
        while (rc == MDB_SUCCESS && k.mv_size == sizeof(uint64_t)) {
            uint64_t cur_ms = 0;
            std::memcpy(&cur_ms, k.mv_data, sizeof(cur_ms));
            if (cur_ms > max_ms) break;
            if (v.mv_size == sizeof(uint64_t)) {
                uint64_t id = 0;
                std::memcpy(&id, v.mv_data, sizeof(id));
                out.push_back(id);
            }
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
    return out;
}

std::optional<CatalogMediaMetadata> CatalogStore::get_metadata(uint64_t file_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    auto res = get_meta_in_txn(txn, dbis_.metadata, file_id);
    mdb_txn_abort(txn);
    return res;
}

std::optional<CatalogRawMetadata> CatalogStore::get_raw_metadata(uint64_t file_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &file_id};
    MDB_val v{};
    std::optional<CatalogRawMetadata> res;
    if (mdb_get(txn, dbis_.metadata_raw, &k, &v) == MDB_SUCCESS) {
        res = decode_raw_metadata(v);
    }
    mdb_txn_abort(txn);
    return res;
}

std::optional<CatalogFingerprints> CatalogStore::get_fingerprints(uint64_t file_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &file_id};
    MDB_val v{};
    std::optional<CatalogFingerprints> res;
    if (mdb_get(txn, dbis_.fingerprints, &k, &v) == MDB_SUCCESS) {
        res = decode_fingerprints(v);
    }
    mdb_txn_abort(txn);
    return res;
}

std::optional<CatalogDuplicateGroup> CatalogStore::get_duplicate_group(uint64_t group_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &group_id};
    MDB_val v{};
    std::optional<CatalogDuplicateGroup> res;
    if (mdb_get(txn, dbis_.dup_groups, &k, &v) == MDB_SUCCESS) {
        res = decode_dup_group(v);
    }
    mdb_txn_abort(txn);
    return res;
}

void CatalogStore::for_each_file(const std::function<bool(const CatalogFileRecord&)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.files, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto rec = decode_file_record(v);
            if (rec && !fn(*rec)) break;
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

void CatalogStore::for_each_size_bucket(
    uint64_t min_count,
    const std::function<bool(uint64_t size_bytes, const std::vector<uint64_t>& file_ids)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.by_size, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            uint64_t size_bytes = 0;
            if (k.mv_size == sizeof(size_bytes)) {
                std::memcpy(&size_bytes, k.mv_data, sizeof(size_bytes));
            }
            size_t dup_count = 0;
            const int cnt_rc = mdb_cursor_count(cur, &dup_count);
            if (size_bytes == 0 || (cnt_rc == MDB_SUCCESS && dup_count < min_count)) {
                rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT_NODUP);
                continue;
            }
            std::vector<uint64_t> ids;
            if (cnt_rc == MDB_SUCCESS) ids.reserve(dup_count);
            int dup_rc = rc;
            while (dup_rc == MDB_SUCCESS) {
                if (v.mv_size == sizeof(uint64_t)) {
                    uint64_t id = 0;
                    std::memcpy(&id, v.mv_data, sizeof(id));
                    ids.push_back(id);
                }
                dup_rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT_DUP);
            }
            if (ids.size() >= min_count) {
                if (!fn(size_bytes, ids)) break;
            }
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT_NODUP);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

void CatalogStore::for_each_duplicate_group(
    const std::function<bool(const CatalogDuplicateGroup&)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.dup_groups, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto g = decode_dup_group(v);
            if (g && !fn(*g)) break;
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

std::optional<CatalogRecommendation> CatalogStore::get_recommendation(uint64_t group_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &group_id};
    MDB_val v{};
    std::optional<CatalogRecommendation> res;
    if (mdb_get(txn, dbis_.recs, &k, &v) == MDB_SUCCESS) {
        res = decode_rec(v);
    }
    mdb_txn_abort(txn);
    return res;
}

void CatalogStore::for_each_recommendation(
    const std::function<bool(const CatalogRecommendation&)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.recs, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto r = decode_rec(v);
            if (r && !fn(*r)) break;
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

std::optional<CatalogOperation> CatalogStore::get_operation(uint64_t op_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &op_id};
    MDB_val v{};
    std::optional<CatalogOperation> res;
    if (mdb_get(txn, dbis_.operations, &k, &v) == MDB_SUCCESS) {
        res = decode_operation(v);
    }
    mdb_txn_abort(txn);
    return res;
}

void CatalogStore::for_each_operation(
    const std::function<bool(const CatalogOperation&)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.operations, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto op = decode_operation(v);
            if (op && !fn(*op)) break;
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

std::vector<CatalogOperation> CatalogStore::get_operations_requiring_recovery() const {
    std::vector<CatalogOperation> out;
    if (!env_) return out;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return out;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.operations, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto op = decode_operation(v);
            if (op && op->status == CatalogOperationStatus::Intent) out.push_back(std::move(*op));
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
    return out;
}

std::optional<CatalogErrorRecord> CatalogStore::get_error(uint64_t err_id) const {
    if (!env_) return std::nullopt;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return std::nullopt;
    MDB_val k{sizeof(uint64_t), &err_id};
    MDB_val v{};
    std::optional<CatalogErrorRecord> res;
    if (mdb_get(txn, dbis_.errors, &k, &v) == MDB_SUCCESS) {
        res = decode_error(v);
    }
    mdb_txn_abort(txn);
    return res;
}

void CatalogStore::for_each_error(
    const std::function<bool(const CatalogErrorRecord&)>& fn) const {
    if (!env_ || !fn) return;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return;
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.errors, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        int rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST);
        while (rc == MDB_SUCCESS) {
            auto er = decode_error(v);
            if (er && !fn(*er)) break;
            rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT);
        }
        mdb_cursor_close(cur);
    }
    mdb_txn_abort(txn);
}

uint64_t CatalogStore::count_files() const {
    if (!env_) return 0;
    MDB_txn* txn = nullptr;
    if (mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn) != MDB_SUCCESS) return 0;
    MDB_stat st{};
    uint64_t count = 0;
    if (mdb_stat(txn, dbis_.files, &st) == MDB_SUCCESS) {
        count = static_cast<uint64_t>(st.ms_entries);
    }
    mdb_txn_abort(txn);
    return count;
}

IntegrityReport CatalogStore::check_integrity() const {
    IntegrityReport report;
    if (!env_) {
        report.ok = false;
        report.issues.push_back("CatalogStore is not open");
        return report;
    }
    MDB_txn* txn = nullptr;
    int rc = mdb_txn_begin(env_, nullptr, MDB_RDONLY, &txn);
    if (rc != MDB_SUCCESS) {
        report.ok = false;
        report.issues.push_back(std::string("mdb_txn_begin failed: ") + mdb_strerror(rc));
        return report;
    }

    std::size_t expected_path = 0, expected_sha = 0, expected_partial = 0;
    std::size_t expected_size = 0, expected_dev_ino = 0, expected_meta_state = 0;
    std::size_t expected_duration = 0;

    // Verify all `files` entries exist in secondary DBIs.
    MDB_cursor* cur = nullptr;
    if (mdb_cursor_open(txn, dbis_.files, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS; rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
            ++report.file_count;
            auto rec = decode_file_record(v);
            if (!rec) {
                report.issues.push_back("Corrupt record in files DBI");
                continue;
            }
            Sha256Digest ph = sha256_path_raw(rec->path);
            ++expected_path;
            if (!dup_id_exists(txn, dbis_.by_path, {ph.size(), ph.data()}, rec->file_id)) {
                report.issues.push_back("Missing by_path entry for file_id=" + std::to_string(rec->file_id));
            }
            if (rec->has_full_sha256) {
                ++expected_sha;
                if (!dup_id_exists(txn, dbis_.by_sha256, {rec->full_sha256.size(), rec->full_sha256.data()}, rec->file_id)) {
                    report.issues.push_back("Missing by_sha256 entry for file_id=" + std::to_string(rec->file_id));
                }
            }
            if (rec->has_partial_sha256) {
                ++expected_partial;
                if (!dup_id_exists(txn, dbis_.by_partial, {rec->partial_sha256.size(), rec->partial_sha256.data()}, rec->file_id)) {
                    report.issues.push_back("Missing by_partial entry for file_id=" + std::to_string(rec->file_id));
                }
            }
            ++expected_size;
            if (!dup_id_exists(txn, dbis_.by_size, {sizeof(uint64_t), &rec->size_bytes}, rec->file_id)) {
                report.issues.push_back("Missing by_size entry for file_id=" + std::to_string(rec->file_id));
            }
            if (rec->has_dev_inode) {
                ++expected_dev_ino;
                auto dik = make_dev_inode_key(rec->device_id, rec->inode);
                if (!dup_id_exists(txn, dbis_.by_dev_inode, {dik.size(), dik.data()}, rec->file_id)) {
                    report.issues.push_back("Missing by_dev_inode entry for file_id=" + std::to_string(rec->file_id));
                }
            }
            ++expected_meta_state;
            uint8_t st = static_cast<uint8_t>(rec->metadata_state);
            if (!dup_id_exists(txn, dbis_.by_meta_state, {sizeof(uint8_t), &st}, rec->file_id)) {
                report.issues.push_back("Missing by_meta_state entry for file_id=" + std::to_string(rec->file_id));
            }
        }
        mdb_cursor_close(cur);
    }

    // Verify all `metadata` duration entries exist in `by_duration`.
    if (mdb_cursor_open(txn, dbis_.metadata, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS; rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
            ++report.metadata_count;
            auto m = decode_media_metadata(v);
            if (!m) {
                report.issues.push_back("Corrupt record in metadata DBI");
                continue;
            }
            if (m->has_duration) {
                ++expected_duration;
                uint64_t ms = duration_to_ms(m->duration_seconds);
                if (!dup_id_exists(txn, dbis_.by_duration, {sizeof(uint64_t), &ms}, m->file_id)) {
                    report.issues.push_back("Missing by_duration entry for file_id=" + std::to_string(m->file_id));
                }
            }
        }
        mdb_cursor_close(cur);
    }

    // Check secondary DBI entry counts to catch orphan/stale index entries.
    auto check_count = [&](const char* name, unsigned int dbi, std::size_t expected) {
        MDB_stat st{};
        if (mdb_stat(txn, dbi, &st) == MDB_SUCCESS && st.ms_entries != expected) {
            report.issues.push_back(std::string(name) + " entry count mismatch: got " +
                                    std::to_string(st.ms_entries) + ", expected " + std::to_string(expected));
        }
    };
    check_count("by_path", dbis_.by_path, expected_path);
    check_count("by_sha256", dbis_.by_sha256, expected_sha);
    check_count("by_partial", dbis_.by_partial, expected_partial);
    check_count("by_size", dbis_.by_size, expected_size);
    check_count("by_dev_inode", dbis_.by_dev_inode, expected_dev_ino);
    check_count("by_meta_state", dbis_.by_meta_state, expected_meta_state);
    check_count("by_duration", dbis_.by_duration, expected_duration);

    // Validate durable journal records so a corrupt operation cannot be mistaken for
    // an empty recovery queue during restart.
    if (mdb_cursor_open(txn, dbis_.operations, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS;
             rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
            ++report.operation_count;
            if (!decode_operation(v)) {
                report.issues.push_back("Corrupt record in operations DBI");
            }
        }
        mdb_cursor_close(cur);
    } else {
        report.issues.push_back("Cannot open cursor for operations DBI");
    }

    if (mdb_cursor_open(txn, dbis_.errors, &cur) == MDB_SUCCESS) {
        MDB_val k{}, v{};
        for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == MDB_SUCCESS;
             rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT)) {
            ++report.error_count;
            if (!decode_error(v)) {
                report.issues.push_back("Corrupt record in errors DBI");
            }
        }
        mdb_cursor_close(cur);
    } else {
        report.issues.push_back("Cannot open cursor for errors DBI");
    }

    mdb_txn_abort(txn);
    report.ok = report.issues.empty();
    return report;
}

bool CatalogStore::copy_to(const fs::path& dest_dir, bool compact, std::string* error_out) const {
    if (!env_) {
        set_err(error_out, "CatalogStore is not open");
        return false;
    }
    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (ec) {
        set_err(error_out, "Failed to create backup directory " + dest_dir.string() + ": " + ec.message());
        return false;
    }
    const unsigned int flags = compact ? MDB_CP_COMPACT : 0;
    int rc = mdb_env_copy2(env_, dest_dir.c_str(), flags);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "mdb_env_copy2", rc);
        return false;
    }

    // mdb_env_copy2 copies data.mdb but deliberately not lock.mdb. Open the new
    // snapshot once to initialize its own lock file; never reuse the source's lock.
    MDB_env* snapshot_env = nullptr;
    rc = mdb_env_create(&snapshot_env);
    if (rc == MDB_SUCCESS) {
        rc = mdb_env_open(snapshot_env, dest_dir.c_str(), 0, 0644);
    }
    if (snapshot_env) mdb_env_close(snapshot_env);
    if (rc != MDB_SUCCESS) {
        set_lmdb_err(error_out, "initialize snapshot lock.mdb", rc);
        return false;
    }
    return true;
}

}  // namespace filededup
