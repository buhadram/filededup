#include <gtest/gtest.h>

#include "catalog_store.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace filededup;

namespace {

class TempDir {
public:
    explicit TempDir(const std::string& label) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() / ("filededup_catalog_test_" + label + "_" + std::to_string(tick));
        fs::create_directories(path_);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

Sha256Digest make_digest(const std::string& seed) {
    return sha256_path_raw(seed);
}

std::string make_long_path(std::size_t target_len, const std::string& suffix) {
    std::string p = "/archive";
    while (p.size() + suffix.size() < target_len) {
        p += "/nested_directory_segment_0123456789abcdef";
    }
    p += "/" + suffix;
    return p;
}

}  // namespace

TEST(CatalogStoreTest, DigestHelpersRoundTrip) {
    const std::string hex = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    auto raw = sha256_hex_to_raw(hex);
    ASSERT_TRUE(raw.has_value());
    EXPECT_EQ(sha256_raw_to_hex(*raw), hex);
    EXPECT_FALSE(sha256_hex_to_raw("not_a_hash").has_value());
}

TEST(CatalogStoreTest, OpenReopenReadOnlyAndSchemaVersion) {
    TempDir tmp("reopen");
    const fs::path db_path = tmp.path() / "catalog.lmdb";
    std::string err;

    {
        CatalogStore store;
        ASSERT_TRUE(store.open(db_path, {}, &err)) << err;
        EXPECT_TRUE(store.is_open());
        EXPECT_FALSE(store.is_read_only());
        EXPECT_EQ(store.schema_version(), kCatalogSchemaVersion);

        CatalogFileRecord rec;
        rec.path = "/photos/a.jpg";
        rec.size_bytes = 1234;
        rec.category = FileCategory::Image;
        auto id = store.upsert_file(rec, &err);
        ASSERT_TRUE(id.has_value()) << err;
        EXPECT_EQ(*id, 1u);
    }

    CatalogConfig ro;
    ro.read_only = true;
    CatalogStore store_ro;
    ASSERT_TRUE(store_ro.open(db_path, ro, &err)) << err;
    EXPECT_TRUE(store_ro.is_read_only());
    EXPECT_EQ(store_ro.schema_version(), kCatalogSchemaVersion);
    EXPECT_EQ(store_ro.count_files(), 1u);

    auto found = store_ro.find_file_by_path("/photos/a.jpg");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->size_bytes, 1234u);

    // Writes must fail on read-only store.
    CatalogFileRecord extra;
    extra.path = "/photos/b.jpg";
    EXPECT_FALSE(store_ro.upsert_file(extra, &err).has_value());
}

TEST(CatalogStoreTest, LongPathsExceeding511BytesAndExactLookup) {
    TempDir tmp("long_paths");
    CatalogStore store;
    std::string err;
    ASSERT_TRUE(store.open(tmp.path() / "catalog.lmdb", {}, &err)) << err;

    const std::string p700 = make_long_path(700, "photo_700.jpg");
    const std::string p3900 = make_long_path(3900, "photo_3900.jpg");
    ASSERT_GT(p700.size(), 511u);
    ASSERT_GT(p3900.size(), 3900u);

    CatalogFileRecord r1;
    r1.path = p700;
    r1.size_bytes = 4096;
    r1.has_full_sha256 = true;
    r1.full_sha256 = make_digest("long-content-1");
    auto id1 = store.upsert_file(r1, &err);
    ASSERT_TRUE(id1.has_value()) << err;

    CatalogFileRecord r2;
    r2.path = p3900;
    r2.size_bytes = 8192;
    r2.has_full_sha256 = true;
    r2.full_sha256 = make_digest("long-content-2");
    auto id2 = store.upsert_file(r2, &err);
    ASSERT_TRUE(id2.has_value()) << err;

    auto f1 = store.find_file_by_path(p700);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->file_id, *id1);
    EXPECT_EQ(f1->path, p700);

    auto f2 = store.find_file_by_path(p3900);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(f2->file_id, *id2);
    EXPECT_EQ(f2->path, p3900);

    // Rename long path -> another long path and ensure old path is gone.
    const std::string p800_new = make_long_path(800, "renamed_800.jpg");
    ASSERT_TRUE(store.update_path(*id1, p800_new, &err)) << err;
    EXPECT_FALSE(store.find_file_by_path(p700).has_value());
    auto f1_renamed = store.find_file_by_path(p800_new);
    ASSERT_TRUE(f1_renamed.has_value());
    EXPECT_EQ(f1_renamed->file_id, *id1);

    auto integrity = store.check_integrity();
    EXPECT_TRUE(integrity.ok) << (integrity.issues.empty() ? "" : integrity.issues.front());
}

TEST(CatalogStoreTest, DuplicateSha256AndSecondaryIndexesStayConsistent) {
    TempDir tmp("secondary");
    CatalogStore store;
    std::string err;
    ASSERT_TRUE(store.open(tmp.path() / "catalog.lmdb", {}, &err)) << err;

    const Sha256Digest dup_hash = make_digest("same-bytes");
    const Sha256Digest partial_hash = make_digest("same-prefix");
    const Sha256Digest other_hash = make_digest("different-bytes");

    CatalogFileRecord a;
    a.path = "/dir/a.jpg";
    a.size_bytes = 5000;
    a.has_dev_inode = true;
    a.device_id = 10;
    a.inode = 1001;
    a.metadata_state = MetadataState::Pending;
    a.has_full_sha256 = true;
    a.full_sha256 = dup_hash;
    a.has_partial_sha256 = true;
    a.partial_sha256 = partial_hash;
    auto id_a = store.upsert_file(a, &err);
    ASSERT_TRUE(id_a.has_value()) << err;

    CatalogFileRecord b = a;
    b.path = "/dir/b.jpg";
    b.inode = 1002;
    auto id_b = store.upsert_file(b, &err);
    ASSERT_TRUE(id_b.has_value()) << err;

    CatalogFileRecord zero;
    zero.path = "/dir/empty.txt";
    zero.size_bytes = 0;
    zero.metadata_state = MetadataState::Skipped;
    auto id_zero = store.upsert_file(zero, &err);
    ASSERT_TRUE(id_zero.has_value()) << err;

    auto by_hash = store.find_files_by_sha256(dup_hash);
    EXPECT_EQ(by_hash.size(), 2u);
    EXPECT_NE(std::find(by_hash.begin(), by_hash.end(), *id_a), by_hash.end());
    EXPECT_NE(std::find(by_hash.begin(), by_hash.end(), *id_b), by_hash.end());

    EXPECT_EQ(store.find_files_by_partial_sha256(partial_hash).size(), 2u);
    EXPECT_EQ(store.find_files_by_size(5000).size(), 2u);
    EXPECT_EQ(store.find_files_by_size(0), std::vector<uint64_t>{*id_zero});
    EXPECT_EQ(store.find_files_by_dev_inode(10, 1001), std::vector<uint64_t>{*id_a});
    EXPECT_EQ(store.find_files_by_meta_state(MetadataState::Pending).size(), 2u);
    EXPECT_EQ(store.find_files_by_meta_state(MetadataState::Pending, 1).size(), 1u);

    // Reject registering an existing path under a different file_id.
    CatalogFileRecord conflict = b;
    conflict.file_id = *id_a;
    EXPECT_FALSE(store.upsert_file(conflict, &err).has_value());

    // Update sha256 and metadata_state on id_b.
    ASSERT_TRUE(store.set_sha256(*id_b, other_hash, &err)) << err;
    ASSERT_TRUE(store.set_meta_state(*id_b, MetadataState::Done, &err)) << err;
    EXPECT_EQ(store.find_files_by_sha256(dup_hash), std::vector<uint64_t>{*id_a});
    EXPECT_EQ(store.find_files_by_sha256(other_hash), std::vector<uint64_t>{*id_b});
    EXPECT_EQ(store.find_files_by_meta_state(MetadataState::Pending), std::vector<uint64_t>{*id_a});
    EXPECT_EQ(store.find_files_by_meta_state(MetadataState::Done), std::vector<uint64_t>{*id_b});

    // Metadata duration index update & range query.
    CatalogMediaMetadata m1;
    m1.file_id = *id_a;
    m1.width = 1920;
    m1.height = 1080;
    m1.has_duration = true;
    m1.duration_seconds = 12.5;
    m1.video_codec = "h264";
    m1.raw_source = "ffprobe";
    ASSERT_TRUE(store.put_metadata(m1, &err)) << err;

    CatalogMediaMetadata m2;
    m2.file_id = *id_b;
    m2.has_duration = true;
    m2.duration_seconds = 14.0;
    ASSERT_TRUE(store.put_metadata(m2, &err)) << err;

    EXPECT_EQ(store.find_files_by_duration_range(12.0, 13.0), std::vector<uint64_t>{*id_a});
    EXPECT_EQ(store.find_files_by_duration_range(12.0, 15.0).size(), 2u);

    // Update duration removes old index entry.
    m1.duration_seconds = 60.0;
    ASSERT_TRUE(store.put_metadata(m1, &err)) << err;
    EXPECT_EQ(store.find_files_by_duration_range(12.0, 13.0).size(), 0u);
    EXPECT_EQ(store.find_files_by_duration_range(59.0, 61.0), std::vector<uint64_t>{*id_a});

    // Delete removes file, metadata, and all secondary indexes.
    ASSERT_TRUE(store.delete_file(*id_a, &err)) << err;
    EXPECT_FALSE(store.get_file_by_id(*id_a).has_value());
    EXPECT_FALSE(store.find_file_by_path("/dir/a.jpg").has_value());
    EXPECT_FALSE(store.get_metadata(*id_a).has_value());
    EXPECT_TRUE(store.find_files_by_sha256(dup_hash).empty());
    EXPECT_TRUE(store.find_files_by_duration_range(59.0, 61.0).empty());

    auto integrity = store.check_integrity();
    EXPECT_TRUE(integrity.ok) << (integrity.issues.empty() ? "" : integrity.issues.front());
}

TEST(CatalogStoreTest, FullRecordCrudForAllSubDbs) {
    TempDir tmp("crud");
    CatalogStore store;
    std::string err;
    ASSERT_TRUE(store.open(tmp.path() / "catalog.lmdb", {}, &err)) << err;

    CatalogFileRecord f1;
    f1.path = "/media/clip1.mp4";
    f1.category = FileCategory::Video;
    f1.has_phash = true;
    f1.phash = 0x0123456789abcdefULL;
    f1.has_dhash = true;
    f1.dhash = 0xfedcba9876543210ULL;
    auto id1 = store.upsert_file(f1, &err);
    ASSERT_TRUE(id1.has_value()) << err;

    CatalogMediaMetadata m;
    m.file_id = *id1;
    m.width = 3840;
    m.height = 2160;
    m.has_duration = true;
    m.duration_seconds = 123.456;
    m.has_frame_rate = true;
    m.frame_rate = 29.97;
    m.audio_bitrate = 192000;
    m.sample_rate = 48000;
    m.non_null_field_count = 8;
    m.total_field_count = 10;
    m.raw_source = "both";
    m.date_time_original = "2024:05:17 14:32:45";
    m.date_timezone_status = "unknown";
    m.video_codec = "hevc";
    m.audio_codec = "aac";
    m.camera_make = "Sony";
    m.camera_model = "A7IV";
    m.title = "Sunset";
    m.artist = "Lutfi";
    m.album = "Trips";
    m.author = "Lutfi";
    ASSERT_TRUE(store.put_metadata(m, &err)) << err;
    auto m_got = store.get_metadata(*id1);
    ASSERT_TRUE(m_got.has_value());
    EXPECT_EQ(m_got->width, 3840);
    EXPECT_EQ(m_got->date_time_original, "2024:05:17 14:32:45");
    EXPECT_EQ(m_got->title, "Sunset");
    EXPECT_DOUBLE_EQ(m_got->frame_rate, 29.97);

    CatalogRawMetadata raw;
    raw.file_id = *id1;
    raw.exif_blob = {1, 2, 3, 4, 5};
    raw.ffprobe_blob = {9, 8, 7};
    ASSERT_TRUE(store.put_raw_metadata(raw, &err)) << err;
    auto raw_got = store.get_raw_metadata(*id1);
    ASSERT_TRUE(raw_got.has_value());
    EXPECT_EQ(raw_got->exif_blob, raw.exif_blob);
    EXPECT_EQ(raw_got->ffprobe_blob, raw.ffprobe_blob);

    CatalogFingerprints fp;
    fp.file_id = *id1;
    fp.extracted_at_ns = 999999;
    fp.frame_phashes = {11, 22, 33, 44};
    fp.audio_fp = {0xAA, 0xBB, 0xCC};
    ASSERT_TRUE(store.put_fingerprints(fp, &err)) << err;
    auto fp_got = store.get_fingerprints(*id1);
    ASSERT_TRUE(fp_got.has_value());
    EXPECT_EQ(fp_got->frame_phashes, fp.frame_phashes);
    EXPECT_EQ(fp_got->audio_fp, fp.audio_fp);

    CatalogDuplicateGroup grp;
    grp.detection_type = DetectionType::Exact;
    grp.exact_confidence = true;
    grp.auto_move_eligible = true;
    grp.similarity_score = 1.0;
    grp.matching_algorithm = "sha256";
    grp.member_file_ids = {*id1, 2};
    grp.details_json = R"({"note":"test"})";
    auto gid = store.put_duplicate_group(grp, &err);
    ASSERT_TRUE(gid.has_value()) << err;
    auto grp_got = store.get_duplicate_group(*gid);
    ASSERT_TRUE(grp_got.has_value());
    EXPECT_EQ(grp_got->member_file_ids, grp.member_file_ids);
    EXPECT_TRUE(grp_got->auto_move_eligible);

    CatalogRecommendation rec;
    rec.group_id = *gid;
    rec.keep_file_id = *id1;
    rec.decision = RecommendationDecision::Duplicate;
    rec.scores = {{*id1, MemberAction::Keep, 95}, {2, MemberAction::Move, 40}};
    rec.reasons = {"Original capture date available", "Highest resolution"};
    ASSERT_TRUE(store.put_recommendation(rec, &err)) << err;
    auto rec_got = store.get_recommendation(*gid);
    ASSERT_TRUE(rec_got.has_value());
    EXPECT_EQ(rec_got->keep_file_id, *id1);
    ASSERT_EQ(rec_got->scores.size(), 2u);
    EXPECT_EQ(rec_got->scores[1].action, MemberAction::Move);
    EXPECT_EQ(rec_got->reasons.size(), 2u);

    CatalogOperation op;
    op.file_id = *id1;
    op.created_at_ns = 123456789;
    op.workflow = "rename";
    op.status = "renamed";
    op.old_path = "/media/clip1.mp4";
    op.new_path = "/media/2024-05-17_14-32-45_clip1.mp4";
    auto oid = store.append_operation(op, &err);
    ASSERT_TRUE(oid.has_value()) << err;
    auto op_got = store.get_operation(*oid);
    ASSERT_TRUE(op_got.has_value());
    EXPECT_EQ(op_got->new_path, op.new_path);

    CatalogErrorRecord er;
    er.file_id = *id1;
    er.created_at_ns = 123456790;
    er.tool = "metadata_extractor";
    er.stage = "ffprobe";
    er.path = f1.path;
    er.message = "timeout";
    auto eid = store.append_error(er, &err);
    ASSERT_TRUE(eid.has_value()) << err;
    auto er_got = store.get_error(*eid);
    ASSERT_TRUE(er_got.has_value());
    EXPECT_EQ(er_got->message, "timeout");
}

TEST(CatalogStoreTest, WriteBatchRollbackLeavesCatalogClean) {
    TempDir tmp("rollback");
    CatalogStore store;
    std::string err;
    ASSERT_TRUE(store.open(tmp.path() / "catalog.lmdb", {}, &err)) << err;

    {
        auto batch = store.begin_write(&err);
        ASSERT_TRUE(batch.has_value()) << err;
        CatalogFileRecord rec;
        rec.path = "/tmp/aborted.jpg";
        rec.size_bytes = 999;
        rec.has_full_sha256 = true;
        rec.full_sha256 = make_digest("aborted");
        ASSERT_NE(batch->upsert_file(rec, &err), 0u) << err;
        // Destroy without calling commit() -> automatic abort.
    }

    EXPECT_EQ(store.count_files(), 0u);
    EXPECT_FALSE(store.find_file_by_path("/tmp/aborted.jpg").has_value());
    EXPECT_TRUE(store.find_files_by_sha256(make_digest("aborted")).empty());
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST(CatalogStoreTest, AutoGrowOnMapFullAndSnapshotCopy) {
    TempDir tmp("autogrow");
    CatalogConfig cfg;
    cfg.initial_map_size = 256ULL * 1024ULL;  // Intentionally tiny (256 KiB)
    cfg.auto_grow = true;
    cfg.max_grow_retries = 8;

    CatalogStore store;
    std::string err;
    ASSERT_TRUE(store.open(tmp.path() / "catalog.lmdb", cfg, &err)) << err;
    const std::size_t initial_map = store.map_size();

    // Write enough raw metadata to force multiple map expansions.
    const std::vector<uint8_t> payload(64 * 1024, 0x5Au);
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(store.with_write_txn([&](CatalogStore::WriteBatch& b) {
            CatalogFileRecord rec;
            rec.path = "/big/file_" + std::to_string(i) + ".bin";
            rec.size_bytes = payload.size();
            uint64_t fid = b.upsert_file(rec, &err);
            if (fid == 0) return false;
            CatalogRawMetadata raw;
            raw.file_id = fid;
            raw.exif_blob = payload;
            return b.put_raw_metadata(raw, &err);
        }, &err)) << err;
    }

    EXPECT_GT(store.map_size(), initial_map);
    EXPECT_EQ(store.count_files(), 20u);
    EXPECT_TRUE(store.check_integrity().ok);

    // Snapshot copy via mdb_env_copy2.
    const fs::path backup_dir = tmp.path() / "backup.lmdb";
    ASSERT_TRUE(store.copy_to(backup_dir, true, &err)) << err;

    CatalogConfig ro;
    ro.read_only = true;
    CatalogStore backup;
    ASSERT_TRUE(backup.open(backup_dir, ro, &err)) << err;
    EXPECT_EQ(backup.count_files(), 20u);
    EXPECT_TRUE(backup.check_integrity().ok);
}
