#include <gtest/gtest.h>

#include "catalog_interchange.hpp"
#include "catalog_store.hpp"
#include <nlohmann/json.hpp>

#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace filededup;
using json = nlohmann::json;

namespace {

class TempDir {
public:
    explicit TempDir(const std::string& label) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() / ("filededup_interchange_test_" + label + "_" + std::to_string(tick));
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

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char ch : value) {
        if (ch == '\'') quoted += "'\\''";
        else quoted += ch;
    }
    return quoted + "'";
}

Sha256Digest digest_of(uint8_t seed) {
    Sha256Digest d{};
    for (std::size_t i = 0; i < d.size(); ++i) d[i] = static_cast<uint8_t>(seed + i);
    return d;
}

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

json read_json(const fs::path& path) { return json::parse(read_text(path)); }

// nlohmann::json sorts object keys, which would move "records" ahead of the header fields the
// importer requires. Mutated documents are therefore written in the documented order.
std::string canonical_text(const json& doc, const std::vector<std::string>& section_order = {
                               "files", "metadata", "raw_metadata", "fingerprints", "duplicate_groups",
                               "recommendations", "operations", "errors"}) {
    static const std::vector<std::string> kTop = {"format", "schema_version", "catalog_schema_version",
                                                  "exported_at", "tool", "counters", "meta", "records", "counts"};
    std::ostringstream out;
    out << "{\n";
    bool first = true;
    for (const auto& key : kTop) {
        if (!doc.contains(key)) continue;
        out << (first ? "" : ",\n") << "  " << json(key).dump() << ": ";
        first = false;
        if (key != "records") {
            out << doc.at(key).dump();
            continue;
        }
        out << "{";
        bool first_section = true;
        for (const auto& section : section_order) {
            if (!doc.at("records").contains(section)) continue;
            out << (first_section ? "" : ",") << "\n    " << json(section).dump() << ": "
                << doc.at("records").at(section).dump();
            first_section = false;
        }
        out << "\n  }";
    }
    out << "\n}\n";
    return out.str();
}

void write_json(const fs::path& path, const json& doc) { write_text(path, canonical_text(doc)); }

// Opens (and optionally creates) a catalog with the normal writable configuration.
bool open_store(CatalogStore& store, const fs::path& path, bool create) {
    CatalogConfig cfg;
    cfg.open_mode = create ? CatalogOpenMode::CreateIfMissing : CatalogOpenMode::OpenExisting;
    std::string err;
    return store.open(path, cfg, &err);
}

struct Ids {
    uint64_t a = 0, b = 0, c = 0, d = 0, e = 0;
};

// Builds a catalog that exercises every record type and every tricky value class: Unicode and
// >511-byte paths, present-versus-absent optional fields, zero versus missing, binary blobs,
// 64-bit extremes, duplicate hashes, and the full range of enum values.
void populate(CatalogStore& store, Ids& ids) {
    CatalogFileRecord a;
    a.path = "/photos/фото/café 📷.jpg";
    a.size_bytes = 4096;
    a.has_dev_inode = true;
    a.device_id = 2049;
    a.inode = 1234567;
    a.mtime_ns = 1700000000123456789;
    a.ctime_ns = -5;
    a.permissions = 0644;
    a.category = FileCategory::Image;
    a.scan_status = ScanStatus::Active;
    a.metadata_state = MetadataState::Done;
    a.hash_state = HashState::Full;
    a.has_full_sha256 = true;
    a.full_sha256 = digest_of(0x10);
    a.has_partial_sha256 = true;
    a.partial_sha256 = digest_of(0x20);
    a.has_phash = true;
    a.phash = std::numeric_limits<uint64_t>::max();
    auto id_a = store.upsert_file(a);
    ASSERT_TRUE(id_a.has_value());
    ids.a = *id_a;

    CatalogFileRecord b;
    b.path = "/archive/" + std::string(600, 'p') + "/long-path.mp4";
    b.size_bytes = 0;
    b.category = FileCategory::Video;
    b.scan_status = ScanStatus::Moved;
    b.metadata_state = MetadataState::Pending;
    b.hash_state = HashState::Partial;
    b.has_partial_sha256 = true;
    b.partial_sha256 = digest_of(0x30);
    auto id_b = store.upsert_file(b);
    ASSERT_TRUE(id_b.has_value());
    ids.b = *id_b;

    CatalogFileRecord c;  // Same content as `a`: a duplicate hash.
    c.path = "/backup/dup.jpg";
    c.size_bytes = 4096;
    c.mtime_ns = -1;
    c.ctime_ns = 1700000000111111111LL;
    c.has_birth_time = true;
    c.category = FileCategory::Image;
    c.metadata_state = MetadataState::Pending;
    c.hash_state = HashState::Full;
    c.has_full_sha256 = true;
    c.full_sha256 = digest_of(0x10);
    auto id_c = store.upsert_file(c);
    ASSERT_TRUE(id_c.has_value());
    ids.c = *id_c;

    CatalogFileRecord d;  // Missing, errored, no hashes at all.
    d.path = "/empty.txt";
    d.category = FileCategory::Document;
    d.scan_status = ScanStatus::Missing;
    d.metadata_state = MetadataState::Error;
    d.hash_state = HashState::Error;
    auto id_d = store.upsert_file(d);
    ASSERT_TRUE(id_d.has_value());
    ids.d = *id_d;

    CatalogFileRecord e;
    e.path = "/archive/e.mp3";
    e.size_bytes = std::numeric_limits<uint64_t>::max();
    e.category = FileCategory::Audio;
    e.metadata_state = MetadataState::Skipped;
    e.hash_state = HashState::Pending;
    auto id_e = store.upsert_file(e);
    ASSERT_TRUE(id_e.has_value());
    ids.e = *id_e;

    CatalogMediaMetadata ma;
    ma.file_id = ids.a;
    ma.width = 4000;
    ma.height = 3000;
    ma.has_duration = true;
    ma.duration_seconds = 12.345678901234567;
    ma.has_frame_rate = true;
    ma.frame_rate = 29.97;
    ma.audio_bitrate = 9007199254740993LL;  // 2^53 + 1: not representable as a double
    ma.sample_rate = 48000;
    ma.non_null_field_count = 9;
    ma.total_field_count = 15;
    ma.raw_source = "both";
    ma.date_time_original = "2024:05:17 14:32:45";
    ma.date_timezone_status = "unknown";
    ma.camera_make = "Canon";
    ma.camera_model = "EOS R6";
    ma.title = "Sunrise ☀";
    ASSERT_TRUE(store.put_metadata(ma));

    CatalogMediaMetadata mb;  // Duration explicitly absent, not zero.
    mb.file_id = ids.b;
    mb.raw_source = "none";
    mb.total_field_count = 15;
    ASSERT_TRUE(store.put_metadata(mb));

    CatalogMediaMetadata me;  // Duration present and exactly zero.
    me.file_id = ids.e;
    me.has_duration = true;
    me.duration_seconds = 0.0;
    me.artist = "Artist";
    me.album = "Album";
    me.author = "";
    me.raw_source = "ffprobe";
    ASSERT_TRUE(store.put_metadata(me));

    CatalogRawMetadata raw_a;
    raw_a.file_id = ids.a;
    raw_a.exif_blob = {0x00, 0x01, 0xFF, 'a', '='};
    ASSERT_TRUE(store.put_raw_metadata(raw_a));

    CatalogRawMetadata raw_b;
    raw_b.file_id = ids.b;
    raw_b.ffprobe_blob = {'{', '}'};
    ASSERT_TRUE(store.put_raw_metadata(raw_b));

    CatalogFingerprints fp;
    fp.file_id = ids.a;
    fp.frame_phashes = {0, 1, std::numeric_limits<uint64_t>::max()};
    fp.audio_fp = {0x00, 0x7F, 0x80};
    fp.extracted_at_ns = -42;
    ASSERT_TRUE(store.put_fingerprints(fp));

    CatalogDuplicateGroup g1;
    g1.detection_type = DetectionType::Exact;
    g1.exact_confidence = true;
    g1.auto_move_eligible = false;
    g1.similarity_score = 1.0;
    g1.matching_algorithm = "sha256";
    g1.member_file_ids = {ids.a, ids.c};
    g1.details_json = "{\"note\":\"café\"}";
    auto gid1 = store.put_duplicate_group(g1);
    ASSERT_TRUE(gid1.has_value());

    CatalogDuplicateGroup g2;
    g2.detection_type = DetectionType::SimilarImage;
    g2.exact_confidence = false;
    g2.auto_move_eligible = true;
    g2.similarity_score = 0.9375;
    g2.matching_algorithm = "phash";
    g2.member_file_ids = {ids.b, ids.d};
    auto gid2 = store.put_duplicate_group(g2);
    ASSERT_TRUE(gid2.has_value());

    CatalogRecommendation r1;
    r1.group_id = *gid1;
    r1.keep_file_id = ids.a;
    r1.decision = RecommendationDecision::Duplicate;
    r1.scores = {{ids.a, MemberAction::Keep, 90}, {ids.c, MemberAction::Move, -10}};
    r1.reasons = {"larger resolution", "has metadata", ""};
    ASSERT_TRUE(store.put_recommendation(r1));

    CatalogRecommendation r2;  // No keeper recommended: keep_file_id stays zero.
    r2.group_id = *gid2;
    r2.decision = RecommendationDecision::Review;
    r2.scores = {{ids.b, MemberAction::Review, 0}};
    ASSERT_TRUE(store.put_recommendation(r2));

    CatalogOperation op1;
    op1.file_id = ids.c;
    op1.workflow = "organize";
    op1.status = CatalogOperationStatus::Planned;
    op1.reason = "dry run";
    ASSERT_TRUE(store.append_operation(op1).has_value());

    CatalogOperation op2;
    op2.file_id = ids.a;
    op2.workflow = "rename";
    op2.status = CatalogOperationStatus::Intent;
    op2.old_path = "/photos/old.jpg";
    op2.new_path = "/photos/new.jpg";
    op2.expected_size_bytes = 4096;
    op2.has_expected_sha256 = true;
    op2.expected_sha256 = digest_of(0x10);
    op2.created_at_ns = 1700000001;
    ASSERT_TRUE(store.append_operation(op2).has_value());

    CatalogOperation op3;
    op3.file_id = ids.c;
    op3.workflow = "organize";
    op3.status = CatalogOperationStatus::Completed;
    op3.created_at_ns = -1;
    op3.reason = "moved";
    ASSERT_TRUE(store.append_operation(op3).has_value());

    CatalogErrorRecord err1;
    err1.file_id = ids.c;
    err1.tool = "metadata_extractor";
    err1.stage = "ffprobe";
    err1.path = "/backup/dup.jpg";
    err1.message = "timeout after 30s";
    err1.created_at_ns = 1700000002;
    ASSERT_TRUE(store.append_error(err1).has_value());

    CatalogErrorRecord err2;  // Not tied to any file.
    err2.tool = "scanner";
    err2.stage = "hash";
    err2.path = "/x";
    ASSERT_TRUE(store.append_error(err2).has_value());

    ASSERT_TRUE(store.with_write_txn([](CatalogStore::WriteBatch& batch) {
        return batch.set_meta_string("last_scan_at", "2026-12-20T10:00:00Z") &&
               batch.set_meta_string("last_scan_workflow_id", "wf-1");
    }));
}

json export_document(const CatalogStore& store, const fs::path& output, CatalogRecordCounts* counts = nullptr) {
    std::string err;
    EXPECT_TRUE(export_catalog_to_json(store, output, counts, &err)) << err;
    return read_json(output);
}

// The semantic content of a document: everything except the informational export timestamp.
json semantic(json doc) {
    doc.erase("exported_at");
    return doc;
}

std::set<std::string> directory_names(const fs::path& dir) {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(dir)) names.insert(entry.path().filename().string());
    return names;
}

}  // namespace

TEST(CatalogInterchangeTest, RoundTripPreservesEveryRecordAndCounter) {
    TempDir dir("roundtrip");
    const fs::path src_path = dir.path() / "src.lmdb";
    const fs::path dst_path = dir.path() / "dst.lmdb";
    const fs::path json_path = dir.path() / "file_catalog.json";

    CatalogStore src;
    ASSERT_TRUE(open_store(src, src_path, true));
    Ids ids;
    populate(src, ids);

    CatalogRecordCounts exported;
    const json src_doc = export_document(src, json_path, &exported);
    EXPECT_EQ(exported.files, 5u);
    EXPECT_EQ(exported.metadata, 3u);
    EXPECT_EQ(exported.raw_metadata, 2u);
    EXPECT_EQ(exported.fingerprints, 1u);
    EXPECT_EQ(exported.duplicate_groups, 2u);
    EXPECT_EQ(exported.recommendations, 2u);
    EXPECT_EQ(exported.operations, 3u);
    EXPECT_EQ(exported.errors, 2u);

    CatalogRecordCounts imported;
    std::string err;
    ASSERT_TRUE(import_catalog_from_json(json_path, dst_path, &imported, &err)) << err;
    EXPECT_EQ(imported.files, exported.files);
    EXPECT_EQ(imported.errors, exported.errors);

    CatalogStore dst;
    ASSERT_TRUE(open_store(dst, dst_path, false));
    EXPECT_EQ(dst.count_files(), 5u);
    EXPECT_TRUE(dst.check_integrity().ok);

    // Same semantic content after a second export (the export timestamp is excluded).
    const json dst_doc = export_document(dst, dir.path() / "second.json");
    EXPECT_EQ(semantic(src_doc), semantic(dst_doc));

    // Spot checks through the public lookup API, which exercises the rebuilt secondary indexes.
    auto by_path = dst.find_file_by_path("/photos/фото/café 📷.jpg");
    ASSERT_TRUE(by_path.has_value());
    EXPECT_EQ(by_path->file_id, ids.a);
    EXPECT_EQ(by_path->mtime_ns, 1700000000123456789);
    EXPECT_EQ(by_path->phash, std::numeric_limits<uint64_t>::max());
    EXPECT_TRUE(dst.find_file_by_path("/archive/" + std::string(600, 'p') + "/long-path.mp4").has_value());
    EXPECT_EQ(dst.find_files_by_sha256(digest_of(0x10)).size(), 2u);

    auto meta_a = dst.get_metadata(ids.a);
    ASSERT_TRUE(meta_a.has_value());
    EXPECT_EQ(meta_a->audio_bitrate, 9007199254740993LL);
    EXPECT_TRUE(meta_a->has_duration);
    EXPECT_DOUBLE_EQ(meta_a->duration_seconds, 12.345678901234567);
    auto meta_b = dst.get_metadata(ids.b);
    ASSERT_TRUE(meta_b.has_value());
    EXPECT_FALSE(meta_b->has_duration);
    auto raw_a = dst.get_raw_metadata(ids.a);
    ASSERT_TRUE(raw_a.has_value());
    EXPECT_EQ(raw_a->exif_blob, (std::vector<uint8_t>{0x00, 0x01, 0xFF, 'a', '='}));
    auto fp = dst.get_fingerprints(ids.a);
    ASSERT_TRUE(fp.has_value());
    EXPECT_EQ(fp->frame_phashes.size(), 3u);
    EXPECT_EQ(fp->extracted_at_ns, -42);

    auto group = dst.get_duplicate_group(1);
    ASSERT_TRUE(group.has_value());
    EXPECT_EQ(group->details_json, "{\"note\":\"café\"}");
    auto rec = dst.get_recommendation(1);
    ASSERT_TRUE(rec.has_value());
    EXPECT_EQ(rec->reasons.size(), 3u);
    auto rec2 = dst.get_recommendation(2);
    ASSERT_TRUE(rec2.has_value());
    EXPECT_EQ(rec2->keep_file_id, 0u);

    EXPECT_EQ(dst.get_meta_string("last_scan_workflow_id").value_or(""), "wf-1");

    // ID counters are restored, so the next allocation continues where the source left off.
    auto next = dst.upsert_file([] {
        CatalogFileRecord r;
        r.path = "/after-import.jpg";
        return r;
    }());
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, ids.e + 1);
}

TEST(CatalogInterchangeTest, ExportIsDeterministicExceptForTimestamp) {
    TempDir dir("deterministic");
    CatalogStore store;
    ASSERT_TRUE(open_store(store, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(store, ids);

    const json first = export_document(store, dir.path() / "first.json");
    const json second = export_document(store, dir.path() / "second.json");
    EXPECT_EQ(semantic(first), semantic(second));
    EXPECT_EQ(read_text(dir.path() / "first.json").size(), read_text(dir.path() / "second.json").size());
}

TEST(CatalogInterchangeTest, EmptyCatalogRoundTrips) {
    TempDir dir("empty");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    const json src_doc = export_document(src, dir.path() / "empty.json");

    std::string err;
    ASSERT_TRUE(import_catalog_from_json(dir.path() / "empty.json", dir.path() / "dst.lmdb", nullptr, &err)) << err;
    CatalogStore dst;
    ASSERT_TRUE(open_store(dst, dir.path() / "dst.lmdb", false));
    EXPECT_EQ(dst.count_files(), 0u);
    EXPECT_EQ(semantic(export_document(dst, dir.path() / "again.json")), semantic(src_doc));
}

TEST(CatalogInterchangeTest, ImportCrossesBatchBoundaries) {
    TempDir dir("batches");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    // More than one import batch (1000 records) so flushes and cross-batch references are exercised.
    std::vector<uint64_t> ids;
    for (int i = 0; i < 2500; ++i) {
        CatalogFileRecord r;
        r.path = "/bulk/" + std::to_string(i) + ".jpg";
        r.size_bytes = static_cast<uint64_t>(i);
        r.category = FileCategory::Image;
        auto id = src.upsert_file(r);
        ASSERT_TRUE(id.has_value());
        ids.push_back(*id);
        if (i % 2 == 0) {
            CatalogMediaMetadata m;
            m.file_id = *id;
            m.width = i;
            ASSERT_TRUE(src.put_metadata(m));
        }
    }
    CatalogRecordCounts exported;
    export_document(src, dir.path() / "bulk.json", &exported);
    EXPECT_EQ(exported.files, 2500u);
    EXPECT_EQ(exported.metadata, 1250u);

    std::string err;
    ASSERT_TRUE(import_catalog_from_json(dir.path() / "bulk.json", dir.path() / "dst.lmdb", nullptr, &err)) << err;
    CatalogStore dst;
    ASSERT_TRUE(open_store(dst, dir.path() / "dst.lmdb", false));
    EXPECT_EQ(dst.count_files(), 2500u);
    EXPECT_EQ(dst.get_metadata(ids[2498])->width, 2498);
    EXPECT_TRUE(dst.check_integrity().ok);
}

TEST(CatalogInterchangeTest, ExportRefusesUnencodableDataAndPublishesNothing) {
    TempDir dir("invalid_utf8");
    CatalogStore store;
    ASSERT_TRUE(open_store(store, dir.path() / "src.lmdb", true));
    CatalogFileRecord bad;
    bad.path = std::string("/bad/\xff\xfe.jpg");  // Linux paths may be arbitrary bytes.
    ASSERT_TRUE(store.upsert_file(bad).has_value());

    std::string err;
    EXPECT_FALSE(export_catalog_to_json(store, dir.path() / "out.json", nullptr, &err));
    EXPECT_NE(err.find("file"), std::string::npos) << err;
    EXPECT_FALSE(fs::exists(dir.path() / "out.json"));
    EXPECT_EQ(directory_names(dir.path()).count("out.json.tmp-" + std::to_string(::getpid())), 0u);
}

TEST(CatalogInterchangeTest, ExplicitIdsNeverLeaveTheirAllocatorBehind) {
    TempDir dir("explicit_allocators");
    CatalogStore store;
    ASSERT_TRUE(open_store(store, dir.path() / "src.lmdb", true));
    CatalogFileRecord file;
    file.file_id = 7;
    file.path = "/data/a.jpg";
    ASSERT_TRUE(store.upsert_file(file).has_value());
    CatalogFileRecord next;
    next.path = "/data/b.jpg";
    EXPECT_EQ(store.upsert_file(next).value_or(0), 8u);

    // Mirrors duplicate_detector: clear the groups, then write explicitly numbered groups.
    std::string err;
    ASSERT_TRUE(store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
        return batch.clear_duplicate_groups(&err);
    }, &err)) << err;
    for (uint64_t id = 1; id <= 3; ++id) {
        CatalogDuplicateGroup group;
        group.group_id = id;
        group.member_file_ids = {7};
        ASSERT_TRUE(store.put_duplicate_group(group).has_value());
    }
    CatalogDuplicateGroup fresh;
    fresh.member_file_ids = {7};
    EXPECT_EQ(store.put_duplicate_group(fresh).value_or(0), 4u);
}

TEST(CatalogInterchangeTest, ExplicitIdAtMaximumIsRejectedBecauseNothingCanFollowIt) {
    TempDir dir("explicit_max");
    CatalogStore store;
    ASSERT_TRUE(open_store(store, dir.path() / "src.lmdb", true));
    CatalogFileRecord file;
    file.file_id = std::numeric_limits<uint64_t>::max();
    file.path = "/data/max.jpg";
    std::string err;
    EXPECT_FALSE(store.upsert_file(file, &err).has_value());
    EXPECT_NE(err.find("successor"), std::string::npos) << err;
}

TEST(CatalogInterchangeTest, ExportNormalizesStaleCountersAndRestoredCatalogAllocatesFreshIds) {
    TempDir dir("stale_counters");
    CatalogStore store;
    ASSERT_TRUE(open_store(store, dir.path() / "src.lmdb", true));
    CatalogFileRecord file;
    file.file_id = 7;
    file.path = "/data/a.jpg";
    ASSERT_TRUE(store.upsert_file(file).has_value());
    CatalogDuplicateGroup group;
    group.group_id = 3;
    group.member_file_ids = {7};
    ASSERT_TRUE(store.put_duplicate_group(group).has_value());
    // Simulate a catalog written before explicit IDs advanced the allocators.
    std::string err;
    ASSERT_TRUE(store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
        return batch.set_meta_u64(kCatalogMetaNextFileId, 1, &err) &&
               batch.set_meta_u64(kCatalogMetaNextGroupId, 1, &err);
    }, &err)) << err;

    CatalogRecordCounts counts;
    std::vector<std::string> notes;
    ASSERT_TRUE(export_catalog_to_json(store, dir.path() / "out.json", &counts, &err, &notes)) << err;
    EXPECT_EQ(counts.files, 1u);
    EXPECT_EQ(counts.duplicate_groups, 1u);
    EXPECT_EQ(notes.size(), 2u);
    const json doc = json::parse(read_text(dir.path() / "out.json"));
    EXPECT_EQ(doc.at("counters").at(kCatalogMetaNextFileId).get<std::string>(), "8");
    EXPECT_EQ(doc.at("counters").at(kCatalogMetaNextGroupId).get<std::string>(), "4");

    ASSERT_TRUE(import_catalog_from_json(dir.path() / "out.json", dir.path() / "restored.lmdb", nullptr, &err))
        << err;
    CatalogStore restored;
    ASSERT_TRUE(open_store(restored, dir.path() / "restored.lmdb", false));
    CatalogFileRecord fresh_file;
    fresh_file.path = "/data/fresh.jpg";
    EXPECT_EQ(restored.upsert_file(fresh_file).value_or(0), 8u);
    CatalogDuplicateGroup fresh_group;
    fresh_group.member_file_ids = {7};
    EXPECT_EQ(restored.put_duplicate_group(fresh_group).value_or(0), 4u);
}

TEST(CatalogInterchangeTest, ExportFailsOnUnopenedStoreWithoutCreatingOutput) {
    TempDir dir("unopened");
    CatalogStore closed;
    std::string err;
    EXPECT_FALSE(export_catalog_to_json(closed, dir.path() / "out.json", nullptr, &err));
    EXPECT_FALSE(fs::exists(dir.path() / "out.json"));
}

TEST(CatalogInterchangeTest, ImportRefusesExistingDestinationAndLeavesItUntouched) {
    TempDir dir("existing_dest");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    export_document(src, dir.path() / "doc.json");

    const fs::path existing = dir.path() / "existing.lmdb";
    fs::create_directories(existing);
    write_text(existing / "marker.txt", "keep me");

    std::string err;
    EXPECT_FALSE(import_catalog_from_json(dir.path() / "doc.json", existing, nullptr, &err));
    EXPECT_NE(err.find("already exists"), std::string::npos) << err;
    EXPECT_EQ(read_text(existing / "marker.txt"), "keep me");
    EXPECT_EQ(directory_names(dir.path()).count("existing.lmdb.importing-" + std::to_string(::getpid())), 0u);
}

TEST(CatalogInterchangeTest, ImportRejectsTruncatedAndMalformedDocumentsWithoutLeavingArtifacts) {
    TempDir dir("malformed");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    export_document(src, dir.path() / "good.json");
    const std::string good = read_text(dir.path() / "good.json");

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"truncated", good.substr(0, good.size() / 2)},
        {"missing_end", good.substr(0, good.size() - 3)},
        {"trailing_garbage", good + "\n{}"},
        {"not_json", "this is not json"},
        {"empty_file", ""},
    };
    for (const auto& [name, text] : cases) {
        const fs::path input = dir.path() / (name + ".json");
        write_text(input, text);
        const fs::path dest = dir.path() / (name + ".lmdb");
        std::string err;
        EXPECT_FALSE(import_catalog_from_json(input, dest, nullptr, &err)) << name;
        EXPECT_FALSE(err.empty()) << name;
        EXPECT_FALSE(fs::exists(dest)) << name;
    }
    // Only the inputs and the source catalog remain; no temporary import directories.
    for (const auto& name : directory_names(dir.path())) {
        EXPECT_EQ(name.find(".importing-"), std::string::npos) << name;
    }
}

TEST(CatalogInterchangeTest, ImportRejectsUnsupportedVersions) {
    TempDir dir("versions");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    export_document(src, dir.path() / "doc.json");

    struct Case {
        const char* field;
        json value;
        const char* expect;
    };
    const std::vector<Case> cases = {
        {"schema_version", json("2.0"), "schema_version"},
        {"catalog_schema_version", json(2), "catalog_schema_version"},
        {"format", json("something-else"), "not a filededup"},
    };
    for (const auto& c : cases) {
        json doc = read_json(dir.path() / "doc.json");
        doc[c.field] = c.value;
        write_json(dir.path() / "bad.json", doc);
        std::string err;
        EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dir.path() / "dst.lmdb", nullptr, &err))
            << c.field;
        EXPECT_NE(err.find(c.expect), std::string::npos) << c.field << ": " << err;
        EXPECT_FALSE(fs::exists(dir.path() / "dst.lmdb")) << c.field;
    }
}

TEST(CatalogInterchangeTest, ImportRejectsCountMismatch) {
    TempDir dir("counts");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    json doc = export_document(src, dir.path() / "doc.json");
    doc["counts"]["files"] = 6;
    write_json(dir.path() / "bad.json", doc);

    std::string err;
    EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dir.path() / "dst.lmdb", nullptr, &err));
    EXPECT_NE(err.find("count mismatch for files"), std::string::npos) << err;
    EXPECT_FALSE(fs::exists(dir.path() / "dst.lmdb"));
}

TEST(CatalogInterchangeTest, ImportRejectsDuplicatePrimaryIds) {
    TempDir dir("dup_ids");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    json doc = export_document(src, dir.path() / "doc.json");
    doc["records"]["files"].push_back(doc["records"]["files"][0]);
    doc["counts"]["files"] = 6;
    write_json(dir.path() / "bad.json", doc);

    std::string err;
    EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dir.path() / "dst.lmdb", nullptr, &err));
    EXPECT_NE(err.find("duplicate primary id"), std::string::npos) << err;
    EXPECT_FALSE(fs::exists(dir.path() / "dst.lmdb"));
}

TEST(CatalogInterchangeTest, ImportRejectsDanglingFileReferences) {
    TempDir dir("dangling");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    json doc = export_document(src, dir.path() / "doc.json");
    doc["records"]["metadata"][0]["file_id"] = "999";
    write_json(dir.path() / "bad.json", doc);

    std::string err;
    EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dir.path() / "dst.lmdb", nullptr, &err));
    EXPECT_NE(err.find("file_id 999"), std::string::npos) << err;
    EXPECT_FALSE(fs::exists(dir.path() / "dst.lmdb"));
}

TEST(CatalogInterchangeTest, ImportRejectsInvalidFieldValues) {
    TempDir dir("fields");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    const json base = export_document(src, dir.path() / "doc.json");

    struct Mutation {
        const char* label;
        std::function<void(json&)> apply;
        const char* expect;
    };
    const std::vector<Mutation> mutations = {
        {"unknown enum", [](json& d) { d["records"]["files"][0]["category"] = "bogus"; }, "unknown value"},
        {"unknown field", [](json& d) { d["records"]["files"][0]["extra"] = 1; }, "unknown field"},
        {"number as u64", [](json& d) { d["records"]["files"][0]["size_bytes"] = 4096; }, "must be a string"},
        {"leading zero u64", [](json& d) { d["records"]["files"][0]["size_bytes"] = "04096"; }, "decimal string"},
        {"uppercase hex", [](json& d) {
             std::string h = d["records"]["files"][0]["full_sha256"].get<std::string>();
             for (char& ch : h) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
             d["records"]["files"][0]["full_sha256"] = h;
         }, "lowercase hex"},
        {"bad base64", [](json& d) { d["records"]["raw_metadata"][0]["exif_blob"]["data"] = "a"; }, "Base64"},
        {"unsupported codec", [](json& d) { d["records"]["raw_metadata"][0]["exif_blob"]["codec"] = "gzip"; }, "base64"},
        {"empty path", [](json& d) { d["records"]["files"][0]["path"] = ""; }, "must not be empty"},
        {"zero file_id", [](json& d) { d["records"]["files"][0]["file_id"] = "0"; }, "non-zero"},
        {"non-finite duration", [](json& d) { d["records"]["metadata"][0]["duration_seconds"] = "NaN"; }, "number"},
        {"missing counters", [](json& d) { d["counters"].erase("next_op_id"); }, "next_op_id"},
        {"counter collision", [](json& d) { d["counters"]["next_file_id"] = "1"; }, "next_file_id"},
        {"reserved meta key", [](json& d) { d["meta"]["next_file_id"] = "7"; }, "reserved"},
    };
    for (const auto& m : mutations) {
        json doc = base;
        m.apply(doc);
        write_json(dir.path() / "bad.json", doc);
        const fs::path dest = dir.path() / "dst.lmdb";
        std::string err;
        EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dest, nullptr, &err)) << m.label;
        EXPECT_NE(err.find(m.expect), std::string::npos) << m.label << ": " << err;
        EXPECT_FALSE(fs::exists(dest)) << m.label;
    }
}

TEST(CatalogInterchangeTest, ImportRejectsSectionsOutOfOrder) {
    TempDir dir("order");
    CatalogStore src;
    ASSERT_TRUE(open_store(src, dir.path() / "src.lmdb", true));
    Ids ids;
    populate(src, ids);
    json doc = export_document(src, dir.path() / "doc.json");

    // Same content, but metadata is written ahead of files.
    write_text(dir.path() / "bad.json",
               canonical_text(doc, {"metadata", "files", "raw_metadata", "fingerprints", "duplicate_groups",
                                    "recommendations", "operations", "errors"}));

    std::string err;
    EXPECT_FALSE(import_catalog_from_json(dir.path() / "bad.json", dir.path() / "dst.lmdb", nullptr, &err));
    EXPECT_NE(err.find("out of order"), std::string::npos) << err;
    EXPECT_FALSE(fs::exists(dir.path() / "dst.lmdb"));
}

TEST(CatalogInterchangeTest, InterchangeSchemaFileIsWellFormed) {
    const json schema = json::parse(read_text(CATALOG_SCHEMA_PATH));
    EXPECT_EQ(schema.at("properties").at("format").at("const"), "filededup-catalog");
    EXPECT_TRUE(schema.at("properties").at("records").at("properties").contains("files"));
    EXPECT_TRUE(schema.at("properties").at("counts").contains("properties"));
}

TEST(CatalogInterchangeCliTest, DbToJsonAndJsonToDbRoundTripWithExplicitCreateRules) {
    TempDir dir("cli");
    const fs::path src = dir.path() / "src.lmdb";
    const fs::path doc = dir.path() / "file_catalog.json";
    const fs::path dst = dir.path() / "restored.lmdb";
    {
        CatalogStore store;
        ASSERT_TRUE(open_store(store, src, true));
        Ids ids;
        populate(store, ids);
    }

    const std::string export_cmd = shell_quote(DB_TO_JSON_EXECUTABLE) + " --db " + shell_quote(src.string()) +
                                   " --output " + shell_quote(doc.string()) + " >/dev/null";
    ASSERT_EQ(std::system(export_cmd.c_str()), 0);

    // Canonical import requires --create.
    const std::string no_create = shell_quote(JSON_TO_DB_EXECUTABLE) + " --db " + shell_quote(dst.string()) +
                                  " --catalog " + shell_quote(doc.string()) + " >/dev/null 2>&1";
    EXPECT_NE(std::system(no_create.c_str()), 0);
    EXPECT_FALSE(fs::exists(dst));

    // Legacy manifests cannot be mixed with the canonical path.
    const std::string mixed = shell_quote(JSON_TO_DB_EXECUTABLE) + " --db " + shell_quote(dst.string()) +
                              " --catalog " + shell_quote(doc.string()) + " --inventory " +
                              shell_quote(doc.string()) + " --create >/dev/null 2>&1";
    EXPECT_NE(std::system(mixed.c_str()), 0);
    EXPECT_FALSE(fs::exists(dst));

    const std::string import_cmd = shell_quote(JSON_TO_DB_EXECUTABLE) + " --db " + shell_quote(dst.string()) +
                                   " --catalog " + shell_quote(doc.string()) + " --create >/dev/null";
    ASSERT_EQ(std::system(import_cmd.c_str()), 0);

    CatalogStore restored;
    ASSERT_TRUE(open_store(restored, dst, false));
    EXPECT_EQ(restored.count_files(), 5u);
    EXPECT_TRUE(restored.check_integrity().ok);

    // Re-importing over an existing destination is refused.
    EXPECT_NE(std::system(import_cmd.c_str()), 0);
}

TEST(CatalogInterchangeCliTest, DbToJsonNeverCreatesMissingCatalog) {
    TempDir dir("cli_missing");
    const fs::path missing = dir.path() / "missing.lmdb";
    const std::string cmd = shell_quote(DB_TO_JSON_EXECUTABLE) + " --db " + shell_quote(missing.string()) +
                            " --output " + shell_quote((dir.path() / "out.json").string()) + " >/dev/null 2>&1";
    EXPECT_NE(std::system(cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing));
    EXPECT_FALSE(fs::exists(dir.path() / "out.json"));
}
