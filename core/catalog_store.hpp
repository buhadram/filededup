#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct MDB_env;
struct MDB_txn;

namespace filededup {

using Sha256Digest = std::array<uint8_t, 32>;

constexpr uint32_t kCatalogSchemaVersion = 1;
constexpr std::size_t kCatalogDefaultMapSize = 1024ULL * 1024ULL * 1024ULL;  // 1 GiB sparse
constexpr unsigned int kCatalogDefaultMaxDbs = 32;

enum class FileCategory : uint8_t {
    Other = 0,
    Image = 1,
    Video = 2,
    Audio = 3,
    Document = 4,
};

enum class ScanStatus : uint8_t {
    Active = 0,
    Missing = 1,
    Moved = 2,
};

enum class MetadataState : uint8_t {
    Pending = 0,
    Done = 1,
    Error = 2,
    Skipped = 3,
};

enum class HashState : uint8_t {
    Pending = 0,
    Partial = 1,
    Full = 2,
    Error = 3,
};

enum class DetectionType : uint8_t {
    Exact = 0,
    SimilarImage = 1,
    SimilarVideo = 2,
    SimilarAudio = 3,
};

enum class RecommendationDecision : uint8_t {
    Duplicate = 0,
    PossibleDuplicate = 1,
    Review = 2,
};

enum class CatalogOpenMode : uint8_t {
    OpenExisting = 0,
    CreateIfMissing = 1,
};

enum class CatalogOperationStatus : uint8_t {
    Planned = 0,
    Intent = 1,
    Completed = 2,
    Failed = 3,
    NeedsReview = 4,
};

std::string_view catalog_operation_status_name(CatalogOperationStatus status);
std::optional<CatalogOperationStatus> catalog_operation_status_from_name(std::string_view name);

enum class MemberAction : uint8_t {
    Keep = 0,
    Move = 1,
    Review = 2,
};

struct CatalogFileRecord {
    uint64_t file_id = 0;  // 0 on insert => auto-assigned from meta["next_file_id"]
    std::string path;      // Arbitrary length UTF-8 absolute path (supports > 511 B)
    uint64_t size_bytes = 0;
    bool has_dev_inode = false;
    uint64_t device_id = 0;
    uint64_t inode = 0;
    int64_t mtime_ns = 0;
    int64_t ctime_ns = 0;
    // True when ctime_ns is a genuine filesystem birth time; false when the
    // filesystem reports no birth time and ctime_ns is the inode-change time
    // (or when the birth time is simply unknown). The evaluator must not treat
    // an inode-change time as "creation time".
    bool has_birth_time = false;
    uint32_t permissions = 0;
    FileCategory category = FileCategory::Other;
    ScanStatus scan_status = ScanStatus::Active;
    MetadataState metadata_state = MetadataState::Pending;
    HashState hash_state = HashState::Pending;
    bool has_full_sha256 = false;
    Sha256Digest full_sha256{};
    bool has_partial_sha256 = false;
    Sha256Digest partial_sha256{};
    bool has_phash = false;
    uint64_t phash = 0;
    bool has_dhash = false;
    uint64_t dhash = 0;
};

struct CatalogMediaMetadata {
    uint64_t file_id = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool has_duration = false;
    double duration_seconds = 0.0;
    bool has_frame_rate = false;
    double frame_rate = 0.0;
    int64_t audio_bitrate = 0;
    int32_t sample_rate = 0;
    uint16_t non_null_field_count = 0;
    uint16_t total_field_count = 0;
    std::string raw_source;            // e.g. "exiftool", "ffprobe", "both", "none"
    std::string date_time_original;
    std::string date_timezone_status;
    std::string video_codec;
    std::string audio_codec;
    std::string camera_make;
    std::string camera_model;
    std::string title;
    std::string artist;
    std::string album;
    std::string author;
    // Geolocation (optional trailer in the binary record; absent in
    // catalogs written before this field existed).
    bool has_gps = false;
    double gps_latitude = 0.0;
    double gps_longitude = 0.0;
    std::string gps_timezone;  // IANA zone resolved from coordinates, if any
};

struct CatalogRawMetadata {
    uint64_t file_id = 0;
    std::vector<uint8_t> exif_blob;
    std::vector<uint8_t> ffprobe_blob;
};

struct CatalogFingerprints {
    uint64_t file_id = 0;
    std::vector<uint64_t> frame_phashes;
    std::vector<uint8_t> audio_fp;
    int64_t extracted_at_ns = 0;
};

struct CatalogDuplicateGroup {
    uint64_t group_id = 0;  // 0 on insert => auto-assigned from meta["next_group_id"]
    DetectionType detection_type = DetectionType::Exact;
    bool exact_confidence = true;
    bool auto_move_eligible = false;
    double similarity_score = 1.0;
    std::string matching_algorithm;
    std::vector<uint64_t> member_file_ids;
    std::string details_json;
};

struct CatalogMemberScore {
    uint64_t file_id = 0;
    MemberAction action = MemberAction::Keep;
    int32_t score = 0;
};

struct CatalogRecommendation {
    uint64_t group_id = 0;
    uint64_t keep_file_id = 0;
    RecommendationDecision decision = RecommendationDecision::Review;
    std::vector<CatalogMemberScore> scores;
    std::vector<std::string> reasons;
};

struct CatalogOperation {
    uint64_t op_id = 0;  // 0 on insert => auto-assigned from meta["next_op_id"]
    uint64_t file_id = 0;
    int64_t created_at_ns = 0;
    std::string workflow;  // "organize", "rename", "rollback"
    CatalogOperationStatus status = CatalogOperationStatus::Planned;
    std::string old_path;
    std::string new_path;
    uint64_t expected_size_bytes = 0;
    bool has_expected_sha256 = false;
    Sha256Digest expected_sha256{};
    std::string reason;
};

struct CatalogErrorRecord {
    uint64_t err_id = 0;  // 0 on insert => auto-assigned from meta["next_err_id"]
    uint64_t file_id = 0;
    int64_t created_at_ns = 0;
    std::string tool;
    std::string stage;
    std::string path;
    std::string message;
};

struct CatalogConfig {
    std::size_t initial_map_size = kCatalogDefaultMapSize;
    unsigned int max_dbs = kCatalogDefaultMaxDbs;
    CatalogOpenMode open_mode = CatalogOpenMode::OpenExisting;
    bool read_only = false;
    bool auto_grow = true;
    unsigned int max_grow_retries = 8;
};

struct IntegrityReport {
    bool ok = true;
    uint64_t file_count = 0;
    uint64_t metadata_count = 0;
    uint64_t operation_count = 0;
    uint64_t error_count = 0;
    std::vector<std::string> issues;
};

// Primary tables addressed by stable numeric IDs (see WriteBatch::contains).
enum class CatalogTable : uint8_t {
    Files = 0,
    Metadata = 1,
    RawMetadata = 2,
    Fingerprints = 3,
    DuplicateGroups = 4,
    Recommendations = 5,
    Operations = 6,
    Errors = 7,
};

// Reserved `meta` keys. Schema version and ID counters are 8-byte little-endian integers;
// every other meta entry is a UTF-8 string.
inline constexpr const char* kCatalogMetaSchemaVersion = "schema_version";
inline constexpr const char* kCatalogMetaNextFileId = "next_file_id";
inline constexpr const char* kCatalogMetaNextGroupId = "next_group_id";
inline constexpr const char* kCatalogMetaNextOpId = "next_op_id";
inline constexpr const char* kCatalogMetaNextErrId = "next_err_id";

// Digest conversion helpers.
Sha256Digest sha256_path_raw(std::string_view path);
std::optional<Sha256Digest> sha256_hex_to_raw(std::string_view hex);
std::string sha256_raw_to_hex(const Sha256Digest& digest);

// High-scale LMDB catalog storing file metadata, binary digests, and secondary indexes.
// Secondary DBIs use MDB_DUPSORT | MDB_DUPFIXED | MDB_INTEGERDUP with 8-byte file_id values.
// Variable-length paths (up to PATH_MAX=4096) are stored in `files` values and indexed via
// 32-byte SHA-256(path) in `by_path` to avoid LMDB's 511-byte key limit.
class CatalogStore {
public:
    CatalogStore() = default;
    ~CatalogStore();

    CatalogStore(const CatalogStore&) = delete;
    CatalogStore& operator=(const CatalogStore&) = delete;
    CatalogStore(CatalogStore&& other) noexcept;
    CatalogStore& operator=(CatalogStore&& other) noexcept;

    // Opens an existing catalog by default. Catalog creation requires the explicit
    // CatalogOpenMode::CreateIfMissing mode and is never implicit for normal tools.
    bool open(const std::filesystem::path& path,
              const CatalogConfig& config = CatalogConfig{},
              std::string* error_out = nullptr);
    void close();
    bool is_open() const { return env_ != nullptr; }
    bool is_read_only() const { return read_only_; }
    std::size_t map_size() const;
    uint32_t schema_version() const;

    // RAII batch handle for explicit atomic multi-record writes (or manual rollback).
    // Destroying without commit() aborts the transaction cleanly.
    class WriteBatch {
    public:
        ~WriteBatch();
        WriteBatch(const WriteBatch&) = delete;
        WriteBatch& operator=(const WriteBatch&) = delete;
        WriteBatch(WriteBatch&& other) noexcept;
        WriteBatch& operator=(WriteBatch&& other) noexcept;

        // Returns the assigned file_id (0 on failure; inspect error_out).
        uint64_t upsert_file(const CatalogFileRecord& record, std::string* error_out = nullptr);
        bool update_path(uint64_t file_id, std::string_view new_path, std::string* error_out = nullptr);
        bool set_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out = nullptr);
        bool set_partial_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out = nullptr);
        bool set_meta_state(uint64_t file_id, MetadataState state, std::string* error_out = nullptr);
        bool delete_file(uint64_t file_id, std::string* error_out = nullptr);

        bool put_metadata(const CatalogMediaMetadata& meta, std::string* error_out = nullptr);
        bool put_raw_metadata(const CatalogRawMetadata& raw, std::string* error_out = nullptr);
        bool put_fingerprints(const CatalogFingerprints& fp, std::string* error_out = nullptr);

        uint64_t put_duplicate_group(const CatalogDuplicateGroup& group, std::string* error_out = nullptr);
        bool clear_duplicate_groups(std::string* error_out = nullptr);
        bool put_recommendation(const CatalogRecommendation& rec, std::string* error_out = nullptr);
        bool clear_recommendations(std::string* error_out = nullptr);
        uint64_t append_operation(const CatalogOperation& op, std::string* error_out = nullptr);
        bool update_operation_status(uint64_t op_id, CatalogOperationStatus status,
                                     std::string_view reason = {}, std::string* error_out = nullptr);
        uint64_t append_error(const CatalogErrorRecord& err, std::string* error_out = nullptr);

        bool set_meta_string(std::string_view key, std::string_view value, std::string* error_out = nullptr);
        bool set_meta_u64(std::string_view key, uint64_t value, std::string* error_out = nullptr);

        // True when a primary record with this ID exists, including writes made earlier in this batch.
        bool contains(CatalogTable table, uint64_t id) const;

        // Returns MDB_SUCCESS (0) or LMDB error code (e.g., MDB_MAP_FULL).
        int commit_raw();
        bool commit(std::string* error_out = nullptr);
        void abort();

    private:
        friend class CatalogStore;
        WriteBatch(CatalogStore* store, MDB_txn* txn, std::unique_lock<std::mutex> lock);
        CatalogStore* store_ = nullptr;
        MDB_txn* txn_ = nullptr;
        std::unique_lock<std::mutex> lock_;
        bool active_ = false;
        int last_rc_ = 0;
    };

    // Opens a manual write batch (does not auto-retry on MDB_MAP_FULL).
    std::optional<WriteBatch> begin_write(std::string* error_out = nullptr);

    // Executes `fn(batch)` inside a write transaction, automatically growing the LMDB map
    // and retrying if MDB_MAP_FULL occurs (when config.auto_grow is enabled). Because `fn`
    // may run again after an aborted transaction, it must be idempotent and must not perform
    // irreversible external side effects such as filesystem mutations.
    bool with_write_txn(const std::function<bool(WriteBatch&)>& fn,
                        std::string* error_out = nullptr);

    // Convenience single-record transactional mutations (auto-grow enabled).
    std::optional<uint64_t> upsert_file(const CatalogFileRecord& record, std::string* error_out = nullptr);
    bool update_path(uint64_t file_id, std::string_view new_path, std::string* error_out = nullptr);
    bool set_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out = nullptr);
    bool set_partial_sha256(uint64_t file_id, const Sha256Digest& digest, std::string* error_out = nullptr);
    bool set_meta_state(uint64_t file_id, MetadataState state, std::string* error_out = nullptr);
    bool delete_file(uint64_t file_id, std::string* error_out = nullptr);

    bool put_metadata(const CatalogMediaMetadata& meta, std::string* error_out = nullptr);
    bool put_raw_metadata(const CatalogRawMetadata& raw, std::string* error_out = nullptr);
    bool put_fingerprints(const CatalogFingerprints& fp, std::string* error_out = nullptr);

    std::optional<uint64_t> put_duplicate_group(const CatalogDuplicateGroup& group, std::string* error_out = nullptr);
    bool put_recommendation(const CatalogRecommendation& rec, std::string* error_out = nullptr);
    std::optional<uint64_t> append_operation(const CatalogOperation& op, std::string* error_out = nullptr);
    bool update_operation_status(uint64_t op_id, CatalogOperationStatus status,
                                 std::string_view reason = {}, std::string* error_out = nullptr);
    std::optional<uint64_t> append_error(const CatalogErrorRecord& err, std::string* error_out = nullptr);

    // RAII read snapshot: one LMDB read transaction shared by many lookups, so per-lookup
    // transaction setup/teardown is paid once. Must not outlive the CatalogStore.
    class ReadSnapshot {
    public:
        ~ReadSnapshot();
        ReadSnapshot(const ReadSnapshot&) = delete;
        ReadSnapshot& operator=(const ReadSnapshot&) = delete;
        ReadSnapshot(ReadSnapshot&& other) noexcept;
        ReadSnapshot& operator=(ReadSnapshot&& other) noexcept;

        std::optional<CatalogFileRecord> find_file_by_path(std::string_view path) const;
        std::vector<uint64_t> find_files_by_sha256(const Sha256Digest& digest) const;

        // Ascending-ID iteration over the primary tables of this snapshot. A callback returning
        // false stops the scan. Returns false (and sets error_out) if a stored record cannot be
        // decoded, so callers never silently skip data.
        bool for_each_file(const std::function<bool(const CatalogFileRecord&)>& fn,
                           std::string* error_out = nullptr) const;
        bool for_each_metadata(const std::function<bool(const CatalogMediaMetadata&)>& fn,
                               std::string* error_out = nullptr) const;
        bool for_each_raw_metadata(const std::function<bool(const CatalogRawMetadata&)>& fn,
                                   std::string* error_out = nullptr) const;
        bool for_each_fingerprints(const std::function<bool(const CatalogFingerprints&)>& fn,
                                   std::string* error_out = nullptr) const;
        bool for_each_duplicate_group(const std::function<bool(const CatalogDuplicateGroup&)>& fn,
                                      std::string* error_out = nullptr) const;
        bool for_each_recommendation(const std::function<bool(const CatalogRecommendation&)>& fn,
                                     std::string* error_out = nullptr) const;
        bool for_each_operation(const std::function<bool(const CatalogOperation&)>& fn,
                                std::string* error_out = nullptr) const;
        bool for_each_error(const std::function<bool(const CatalogErrorRecord&)>& fn,
                            std::string* error_out = nullptr) const;
        // Raw `meta` entries (keys and values as stored, including counters).
        bool for_each_meta(const std::function<bool(std::string_view key, std::string_view value)>& fn,
                           std::string* error_out = nullptr) const;
        // Returns nullopt when the key is absent or is not an 8-byte integer.
        std::optional<uint64_t> get_meta_u64(std::string_view key) const;
        // Largest primary ID stored in `table`, or nullopt when the table is empty.
        std::optional<uint64_t> largest_id(CatalogTable table) const;

    private:
        friend class CatalogStore;
        ReadSnapshot(const CatalogStore* store, MDB_txn* txn);
        const CatalogStore* store_ = nullptr;
        MDB_txn* txn_ = nullptr;
    };

    // Opens a read snapshot (MVCC; does not block writers).
    std::optional<ReadSnapshot> begin_read(std::string* error_out = nullptr) const;

    // Primary and secondary lookups (lock-free MVCC read transactions).
    std::optional<std::string> get_meta_string(std::string_view key) const;
    std::optional<CatalogFileRecord> get_file_by_id(uint64_t file_id) const;
    std::optional<CatalogFileRecord> find_file_by_path(std::string_view path) const;
    std::vector<uint64_t> find_files_by_sha256(const Sha256Digest& digest) const;
    std::vector<uint64_t> find_files_by_partial_sha256(const Sha256Digest& digest) const;
    std::vector<uint64_t> find_files_by_size(uint64_t size_bytes) const;
    std::vector<uint64_t> find_files_by_dev_inode(uint64_t device_id, uint64_t inode) const;
    std::vector<uint64_t> find_files_by_meta_state(MetadataState state, std::size_t limit = 0) const;
    std::vector<uint64_t> find_files_by_duration_range(double min_seconds, double max_seconds) const;

    std::optional<CatalogMediaMetadata> get_metadata(uint64_t file_id) const;
    std::optional<CatalogRawMetadata> get_raw_metadata(uint64_t file_id) const;
    std::optional<CatalogFingerprints> get_fingerprints(uint64_t file_id) const;

    std::optional<CatalogDuplicateGroup> get_duplicate_group(uint64_t group_id) const;
    void for_each_file(const std::function<bool(const CatalogFileRecord&)>& fn) const;
    void for_each_size_bucket(
        uint64_t min_count,
        const std::function<bool(uint64_t size_bytes, const std::vector<uint64_t>& file_ids)>& fn) const;
    void for_each_duplicate_group(const std::function<bool(const CatalogDuplicateGroup&)>& fn) const;
    std::optional<CatalogRecommendation> get_recommendation(uint64_t group_id) const;
    void for_each_recommendation(const std::function<bool(const CatalogRecommendation&)>& fn) const;
    std::optional<CatalogOperation> get_operation(uint64_t op_id) const;
    void for_each_operation(const std::function<bool(const CatalogOperation&)>& fn) const;
    // Durable intents are the only operations automatically reconciled on restart.
    // Planned dry-runs are audit records; failed/needs_review require explicit handling.
    std::vector<CatalogOperation> get_operations_requiring_recovery() const;
    std::optional<CatalogErrorRecord> get_error(uint64_t err_id) const;
    void for_each_error(const std::function<bool(const CatalogErrorRecord&)>& fn) const;

    uint64_t count_files() const;
    IntegrityReport check_integrity() const;

    // Copies a consistent snapshot of the LMDB environment to `dest_dir` (uses mdb_env_copy2).
    bool copy_to(const std::filesystem::path& dest_dir, bool compact = true,
                 std::string* error_out = nullptr) const;

private:
    struct DbiHandles {
        unsigned int meta = 0;
        unsigned int files = 0;
        unsigned int metadata = 0;
        unsigned int metadata_raw = 0;
        unsigned int fingerprints = 0;
        unsigned int by_path = 0;
        unsigned int by_sha256 = 0;
        unsigned int by_partial = 0;
        unsigned int by_size = 0;
        unsigned int by_dev_inode = 0;
        unsigned int by_meta_state = 0;
        unsigned int by_duration = 0;
        unsigned int dup_groups = 0;
        unsigned int recs = 0;
        unsigned int operations = 0;
        unsigned int errors = 0;
    };

    bool open_dbis(MDB_txn* txn, bool create, std::string* error_out);
    bool grow_map_locked(std::string* error_out);
    std::optional<CatalogFileRecord> find_file_by_path_in_txn(MDB_txn* txn, std::string_view path) const;
    std::vector<uint64_t> find_files_by_sha256_in_txn(MDB_txn* txn, const Sha256Digest& digest) const;

    MDB_env* env_ = nullptr;
    DbiHandles dbis_{};
    CatalogConfig config_{};
    bool read_only_ = false;
    mutable std::mutex write_mutex_;
};

}  // namespace filededup
