// Unit and integration tests for filename-derived capture-date backfill in
// file_renamer (--fill-date-from-filename / --no-rename).
//
// Integration tests require the `exiftool` binary and skip cleanly when it is
// unavailable.

#include "catalog_store.hpp"
#include "filename_date.hpp"
#include "hashing.hpp"
#include <nlohmann/json.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace {

// A tiny valid 16x16 JPEG produced with ffmpeg (embedded as fixture bytes so
// tests do not depend on ffmpeg or Pillow at runtime).
const unsigned char kTinyJpeg[] = {
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x02, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xfe, 0x00, 0x10,
    0x4c, 0x61, 0x76, 0x63, 0x36, 0x32, 0x2e, 0x31, 0x31, 0x2e, 0x31, 0x30,
    0x30, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x08, 0x04, 0x04, 0x04, 0x04,
    0x04, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x06, 0x06, 0x06, 0x06, 0x06,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x07, 0x07, 0x07, 0x08,
    0x08, 0x08, 0x07, 0x07, 0x07, 0x06, 0x06, 0x07, 0x07, 0x08, 0x08, 0x08,
    0x08, 0x09, 0x09, 0x09, 0x08, 0x08, 0x08, 0x08, 0x09, 0x0a, 0x0a, 0x0a,
    0x0c, 0x0c, 0x0b, 0x0b, 0x0e, 0x0e, 0x0e, 0x11, 0x11, 0x14, 0xff,
    0xc4, 0x00, 0x4c, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x06, 0x07, 0x10, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x10,
    0x00, 0x10, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x00, 0x03, 0x11, 0x00,
    0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00,
    0x3f, 0x00, 0x8b, 0x00, 0x4d, 0x7f, 0x7f, 0xff, 0xd9,
};

bool exiftool_available() {
    return filededup::run_process_binary({"exiftool", "-ver"}).exit_code == 0;
}

bool ffmpeg_available() {
    return filededup::run_process_binary({"ffmpeg", "-version"}).exit_code == 0;
}

std::string hex_sha256(const fs::path& path) {
    auto hex = filededup::sha256_file_full(path);
    return hex.has_value() ? *hex : "";
}

uint64_t size_of(const fs::path& path) {
    std::error_code ec;
    return static_cast<uint64_t>(fs::file_size(path, ec));
}

void write_bytes(const fs::path& path, const unsigned char* data, std::size_t len) {
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
}

void expect_date(const filededup::FilenameDate& d, int Y, int M, int D, int h, int m, int s) {
    EXPECT_EQ(d.year, Y);
    EXPECT_EQ(d.month, M);
    EXPECT_EQ(d.day, D);
    EXPECT_EQ(d.hour, h);
    EXPECT_EQ(d.minute, m);
    EXPECT_EQ(d.second, s);
}

}  // namespace

// ---------------------------------------------------------------------------
// Unit tests: parse_filename_date
// ---------------------------------------------------------------------------

TEST(FilenameDateParseTest, CompactUnderscoreSeparated) {
    auto d = filededup::parse_filename_date("IMG_20261227_203801000");
    ASSERT_TRUE(d.has_value());
    expect_date(*d, 2026, 12, 27, 20, 38, 1);
    EXPECT_EQ(d->to_exif(), "2026:12:27 20:38:01");
    EXPECT_EQ(d->to_rename_prefix(), "2026-12-27_20-38-01");
}

TEST(FilenameDateParseTest, ArbitraryPrefixAndSuffixIgnored) {
    auto d = filededup::parse_filename_date("prefix_20261227_203801000_suffix");
    ASSERT_TRUE(d.has_value());
    expect_date(*d, 2026, 12, 27, 20, 38, 1);
}

TEST(FilenameDateParseTest, NoSubseconds) {
    auto d = filededup::parse_filename_date("20261227_203801");
    ASSERT_TRUE(d.has_value());
    expect_date(*d, 2026, 12, 27, 20, 38, 1);
}

TEST(FilenameDateParseTest, PixelAndScreenshotConventions) {
    auto px = filededup::parse_filename_date("PXL_20261227_203801123.MP");
    ASSERT_TRUE(px.has_value());
    expect_date(*px, 2026, 12, 27, 20, 38, 1);
    auto sc = filededup::parse_filename_date("Screenshot_20261227-203801");
    ASSERT_TRUE(sc.has_value());
    expect_date(*sc, 2026, 12, 27, 20, 38, 1);
    auto vid = filededup::parse_filename_date("VID_20261227_203801");
    ASSERT_TRUE(vid.has_value());
    expect_date(*vid, 2026, 12, 27, 20, 38, 1);
}

TEST(FilenameDateParseTest, DelimitedDateAndTime) {
    auto a = filededup::parse_filename_date("2026-12-27_20-38-01_IMG_1234");
    ASSERT_TRUE(a.has_value());
    expect_date(*a, 2026, 12, 27, 20, 38, 1);
    auto b = filededup::parse_filename_date("Photo 2026-12-27 20.38.01");
    ASSERT_TRUE(b.has_value());
    expect_date(*b, 2026, 12, 27, 20, 38, 1);
    auto c = filededup::parse_filename_date("signal-2026-12-27-20-38-01-123");
    ASSERT_TRUE(c.has_value());
    expect_date(*c, 2026, 12, 27, 20, 38, 1);
}

TEST(FilenameDateParseTest, UnbrokenFourteenDigits) {
    auto a = filededup::parse_filename_date("IMG20261227203801");
    ASSERT_TRUE(a.has_value());
    expect_date(*a, 2026, 12, 27, 20, 38, 1);
    auto b = filededup::parse_filename_date("20261227203801000");
    ASSERT_TRUE(b.has_value());
    expect_date(*b, 2026, 12, 27, 20, 38, 1);
}

TEST(FilenameDateParseTest, NoTimestampRejected) {
    EXPECT_FALSE(filededup::parse_filename_date("IMG_1234").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("IMG_12345").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("photo").has_value());
}

TEST(FilenameDateParseTest, LongNumericIdsDoNotFalseMatch) {
    EXPECT_FALSE(filededup::parse_filename_date("123456789012345678").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("img_198601011234567890").has_value());
}

TEST(FilenameDateParseTest, CalendarValidation) {
    EXPECT_FALSE(filededup::parse_filename_date("20260230_120000").has_value());   // 30 Feb
    EXPECT_FALSE(filededup::parse_filename_date("20260229_120000").has_value());   // 2026 no leap
    EXPECT_TRUE(filededup::parse_filename_date("20240229_120000").has_value());    // 2024 leap
    EXPECT_FALSE(filededup::parse_filename_date("20260431_120000").has_value());   // 31 Apr
    EXPECT_FALSE(filededup::parse_filename_date("20261301_120000").has_value());   // month 13
    EXPECT_FALSE(filededup::parse_filename_date("20261227_246100").has_value());   // hour 24
    EXPECT_FALSE(filededup::parse_filename_date("20261227_236000").has_value());   // min 60
}

TEST(FilenameDateParseTest, YearRangeValidation) {
    EXPECT_FALSE(filededup::parse_filename_date("19001231_120000").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("19691231_235959").has_value());
    EXPECT_TRUE(filededup::parse_filename_date("19700101_000000").has_value());
    EXPECT_TRUE(filededup::parse_filename_date("20991231_235959").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("21000101_000000").has_value());
}

TEST(FilenameDateParseTest, LaterValidTokenWinsOverEarlierInvalidToken) {
    // An invalid calendar token must not hide a later valid timestamp, in
    // the same tier or a later tier.
    auto same_tier = filededup::find_filename_date_token("20260431_120000_20261227_203801");
    ASSERT_TRUE(same_tier.has_value());
    expect_date(same_tier->date, 2026, 12, 27, 20, 38, 1);
    EXPECT_EQ(same_tier->start, std::string("20260431_120000_").size());
    EXPECT_EQ(same_tier->length, std::string("20261227_203801").size());

    auto year_range = filededup::parse_filename_date("19691231_235959_20261227_203801");
    ASSERT_TRUE(year_range.has_value());
    expect_date(*year_range, 2026, 12, 27, 20, 38, 1);

    // Invalid Tier-1 token, then a valid Tier-2 token.
    auto cross_tier = filededup::parse_filename_date("X_20260431_120000_2026-12-27_20-38-01");
    ASSERT_TRUE(cross_tier.has_value());
    expect_date(*cross_tier, 2026, 12, 27, 20, 38, 1);

    // No valid token remains: still rejected, and the search terminates.
    EXPECT_FALSE(filededup::parse_filename_date("20260431_120000_20260230_120000").has_value());
    EXPECT_FALSE(filededup::find_filename_date_token("19691231_235959").has_value());
}

TEST(FilenameDateParseTest, TokenPositionsAndFraction) {
    auto tok = filededup::find_filename_date_token("ABC_20261227_203801000_iOS");
    ASSERT_TRUE(tok.has_value());
    expect_date(tok->date, 2026, 12, 27, 20, 38, 1);
    EXPECT_EQ(tok->start, 4u);
    EXPECT_EQ(tok->length, 18u);  // "20261227_203801000"
    EXPECT_EQ(tok->fraction, "000");

    auto nofrac = filededup::find_filename_date_token("VID_20261227_203801");
    ASSERT_TRUE(nofrac.has_value());
    EXPECT_EQ(nofrac->fraction, "");

    auto delimited = filededup::find_filename_date_token("signal-2026-12-27-20-38-01-123");
    ASSERT_TRUE(delimited.has_value());
    EXPECT_EQ(delimited->date.to_rename_prefix(), "2026-12-27_20-38-01");
    EXPECT_EQ(delimited->fraction, "123");
    EXPECT_EQ(delimited->start, 7u);
    EXPECT_EQ(delimited->length, 23u);

    auto already = filededup::find_filename_date_token("2026-12-27_20-38-01-00_ABC_iOS");
    ASSERT_TRUE(already.has_value());
    EXPECT_EQ(already->start, 0u);
    EXPECT_EQ(already->length, 22u);
    EXPECT_EQ(already->fraction, "00");
}

TEST(FilenameDateParseTest, PartialTimestampsRejected) {
    // Year-only / 4-digit camera sequence numbers must never match.
    EXPECT_FALSE(filededup::parse_filename_date("IMG_2024_ISO").has_value());
    EXPECT_FALSE(filededup::find_filename_date_token("IMG_2024_ISO").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("2024").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("DSC_1985").has_value());

    // Date-only (no HH:MM:SS) must never match either.
    EXPECT_FALSE(filededup::parse_filename_date("2026-12-27").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("20261227").has_value());
    EXPECT_FALSE(filededup::parse_filename_date("IMG-20261227-WA0001").has_value());
    EXPECT_FALSE(filededup::find_filename_date_token("IMG-20261227-WA0001").has_value());
}

// ---------------------------------------------------------------------------
// Integration tests: file_renamer --fill-date-from-filename (exiftool-gated)
// ---------------------------------------------------------------------------

class FilenameDateBackfillTest : public ::testing::Test {
protected:
    static std::atomic<unsigned> counter_;

    fs::path dir_;
    fs::path db_;
    filededup::CatalogStore store_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("filededup_backfill_test_" + std::to_string(::getpid()) + "_" +
                std::to_string(counter_.fetch_add(1)));
        fs::create_directories(dir_);
        db_ = dir_ / "test.lmdb";
        filededup::CatalogConfig cfg;
        cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        ASSERT_TRUE(store_.open(db_, cfg));
    }

    void TearDown() override {
        store_.close();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // Adds the tiny JPEG fixture to the catalog with a correct identity, and
    // optionally a metadata record. Returns nullopt when setup fails.
    std::optional<uint64_t> add_jpeg(const std::string& name,
                                     const std::optional<std::string>& existing_date) {
        const fs::path path = dir_ / name;
        write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
        filededup::CatalogFileRecord rec;
        rec.path = path.string();
        rec.size_bytes = size_of(path);
        rec.category = filededup::FileCategory::Image;
        rec.metadata_state = filededup::MetadataState::Done;
        rec.hash_state = filededup::HashState::Full;
        auto digest = filededup::sha256_hex_to_raw(hex_sha256(path));
        if (!digest.has_value()) return std::nullopt;
        rec.has_full_sha256 = true;
        rec.full_sha256 = *digest;
        const auto id = store_.upsert_file(rec);
        if (!id.has_value()) return std::nullopt;
        if (existing_date.has_value()) {
            filededup::CatalogMediaMetadata meta;
            meta.file_id = *id;
            meta.date_time_original = *existing_date;
            meta.date_timezone_status = "unknown";
            meta.non_null_field_count = 1;
            meta.total_field_count = 15;
            std::string err;
            const bool ok = store_.with_write_txn(
                [&](filededup::CatalogStore::WriteBatch& b) {
                    std::string e;
                    return b.put_metadata(meta, &e);
                },
                &err);
            if (!ok) return std::nullopt;
        }
        return *id;
    }

    int run(const std::string& extra_args) {
        return std::system((std::string(FILE_RENAMER_EXECUTABLE) + " --db " + db_.string() +
                            " " + extra_args)
                               .c_str());
    }

    int run_json(const fs::path& inv, const fs::path& meta, const fs::path& ops,
                 const fs::path& sugg, const std::string& extra_args) {
        return std::system((std::string(FILE_RENAMER_EXECUTABLE) +
                            " --storage json --input " + inv.string() + " --metadata " +
                            meta.string() + " --output " + ops.string() + " --suggestions " +
                            sugg.string() + " " + extra_args)
                               .c_str());
    }

    // Registers an existing file (already written to disk with its final
    // bytes) under the given category, without any metadata record.
    std::optional<uint64_t> add_existing_file(const fs::path& path,
                                              filededup::FileCategory category) {
        filededup::CatalogFileRecord rec;
        rec.path = path.string();
        rec.size_bytes = size_of(path);
        rec.category = category;
        rec.metadata_state = filededup::MetadataState::Done;
        rec.hash_state = filededup::HashState::Full;
        auto digest = filededup::sha256_hex_to_raw(hex_sha256(path));
        if (!digest.has_value()) return std::nullopt;
        rec.has_full_sha256 = true;
        rec.full_sha256 = *digest;
        return store_.upsert_file(rec);
    }
};

std::atomic<unsigned> FilenameDateBackfillTest::counter_{0};

TEST_F(FilenameDateBackfillTest, BackfillNoRenameWritesExifAndUpdatesCatalog) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    // Embedded metadata on disk now carries the inferred capture date.
    const auto chk = filededup::run_process_binary(
        {"exiftool", "-j", "-n", "-DateTimeOriginal", path.string()});
    ASSERT_EQ(chk.exit_code, 0);
    std::string chk_text(reinterpret_cast<const char*>(chk.stdout_data.data()),
                         chk.stdout_data.size());
    EXPECT_NE(chk_text.find("2026:12:27 20:38:01"), std::string::npos);

    // Catalog metadata and identity were updated atomically.
    auto meta_rec = store_.get_metadata(id);
    ASSERT_TRUE(meta_rec.has_value());
    EXPECT_EQ(meta_rec->date_time_original, "2026:12:27 20:38:01");
    EXPECT_EQ(meta_rec->raw_source, "exiftool");
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->size_bytes, size_of(path));
    EXPECT_GT(file_rec->size_bytes, static_cast<uint64_t>(sizeof(kTinyJpeg)));
    ASSERT_TRUE(file_rec->has_full_sha256);
    EXPECT_EQ(filededup::sha256_raw_to_hex(file_rec->full_sha256), hex_sha256(path));
    EXPECT_NE(hex_sha256(path), before_hash);

    // The file was NOT renamed.
    EXPECT_TRUE(fs::exists(path));
    EXPECT_TRUE(store_.check_integrity().ok);

    // The pre-replace backup was removed once the catalog update committed.
    for (const auto& de : fs::directory_iterator(dir_)) {
        EXPECT_EQ(de.path().filename().string().find(".filededup_backup."), std::string::npos)
            << "leftover backup file: " << de.path();
        EXPECT_EQ(de.path().filename().string().find(".filededup_meta."), std::string::npos)
            << "leftover temp file: " << de.path();
    }

    // A second run is a no-op (date already present, not overwritten).
    const std::string after_hash = hex_sha256(path);
    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);
    EXPECT_EQ(hex_sha256(path), after_hash);
    EXPECT_EQ(store_.get_metadata(id)->date_time_original, "2026:12:27 20:38:01");
}

TEST_F(FilenameDateBackfillTest, JsonModeTimezoneSuffixAndInvalidCalendarRejected) {
    struct Case {
        const char* name;
        const char* date;
        const char* expected_new_name;  // empty => must be skipped
    };
    const Case cases[] = {
        {"IMG_1.jpg", "2026:12:13 23:25:59+07:00", "2026-12-13_23-25-59_P7_IMG_1.jpg"},
        {"IMG_2.jpg", "2026:12:13 23:25:59-05:30", "2026-12-13_23-25-59_N5-30_IMG_2.jpg"},
        {"IMG_3.jpg", "2026:12:13 23:25:59Z", "2026-12-13_23-25-59_P0_IMG_3.jpg"},
        {"IMG_4.jpg", "2026:02:29 10:00:00", ""},  // 2026 is not a leap year
        {"IMG_5.jpg", "2024:02:29 10:00:00+14:00", "2024-02-29_10-00-00_P14_IMG_5.jpg"},
        {"IMG_6.jpg", "2026:12:13 24:00:00", ""},  // hour 24 does not exist
        {"IMG_7.jpg", "2026:12:13 10:00:00+14:01", ""},  // offset beyond +14:00
        {"IMG_8.jpg", "2026:04:31 10:00:00", ""},  // April has 30 days
        {"IMG_9.jpg", "2026:12:13 10:00:00-13:00", ""},  // offset below -12:00
        {"IMG_10.jpg", "2026:12:13 10:00:00-12:00", "2026-12-13_10-00-00_N12_IMG_10.jpg"},
    };
    nlohmann::json inv{{"files", nlohmann::json::array()}};
    nlohmann::json meta{{"files", nlohmann::json::array()}};
    int index = 0;
    for (const auto& c : cases) {
        ++index;
        const fs::path path = dir_ / c.name;
        { std::ofstream ofs(path); ofs << "x"; }
        const std::string fid = "file_" + std::to_string(index);
        inv["files"].push_back({{"file_id", fid}, {"path", path.string()}});
        meta["files"].push_back({{"file_id", fid},
                                 {"path", path.string()},
                                 {"metadata", {{"date_time_original", c.date}}}});
    }
    const fs::path inv_path = dir_ / "inv.json";
    const fs::path meta_path = dir_ / "meta.json";
    const fs::path ops_path = dir_ / "ops.json";
    const fs::path sugg_path = dir_ / "sugg.json";
    { std::ofstream ofs(inv_path); ofs << inv.dump(2); }
    { std::ofstream ofs(meta_path); ofs << meta.dump(2); }

    EXPECT_EQ(run_json(inv_path, meta_path, ops_path, sugg_path, "--dry-run"), 0);

    nlohmann::json ops;
    { std::ifstream ifs(ops_path); ifs >> ops; }
    ASSERT_EQ(ops.at("operations").size(), 10u);
    index = 0;
    for (const auto& c : cases) {
        ++index;
        const auto& op = ops.at("operations")[index - 1];
        if (std::string(c.expected_new_name).empty()) {
            EXPECT_EQ(op.at("status"), "skipped") << c.name;
        } else {
            EXPECT_EQ(op.at("status"), "planned") << c.name;
            EXPECT_EQ(op.at("new_path").get<std::string>(),
                      (dir_ / c.expected_new_name).string()) << c.name;
        }
    }
    nlohmann::json sugg;
    { std::ifstream ifs(sugg_path); ifs >> sugg; }
    EXPECT_EQ(sugg.at("suggestions").size(), 5u);
}

TEST_F(FilenameDateBackfillTest, BackfillThenRenameUsesUpdatedIdentity) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path old_path = dir_ / "IMG_20261227_203801000.jpg";
    const fs::path new_path = dir_ / "2026-12-27_20-38-01-00_IMG.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;

    EXPECT_EQ(run("--fill-date-from-filename"), 0);

    EXPECT_FALSE(fs::exists(old_path));
    EXPECT_TRUE(fs::exists(new_path));
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->path, new_path.string());
    ASSERT_TRUE(file_rec->has_full_sha256);
    EXPECT_EQ(filededup::sha256_raw_to_hex(file_rec->full_sha256), hex_sha256(new_path));
    auto meta_rec = store_.get_metadata(id);
    ASSERT_TRUE(meta_rec.has_value());
    EXPECT_EQ(meta_rec->date_time_original, "2026:12:27 20:38:01");
    EXPECT_TRUE(store_.check_integrity().ok);

    // Re-running does not double-prefix.
    EXPECT_EQ(run("--fill-date-from-filename"), 0);
    EXPECT_TRUE(fs::exists(new_path));
}

TEST_F(FilenameDateBackfillTest, DryRunModifiesNeitherFileNorCatalog) {
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --dry-run"), 0);

    EXPECT_EQ(hex_sha256(path), before_hash);
    EXPECT_EQ(size_of(path), static_cast<uint64_t>(sizeof(kTinyJpeg)));
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
    EXPECT_TRUE(fs::exists(path));
}

TEST_F(FilenameDateBackfillTest, DefaultRunWithoutFlagLeavesEmbeddedMetadataAlone) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_1234.jpg";
    const auto id_opt = add_jpeg("IMG_1234.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--suggestions " + (dir_ / "sug.json").string()), 0);

    EXPECT_EQ(hex_sha256(path), before_hash);
    EXPECT_TRUE(fs::exists(path));  // no embedded date, no filename date: not renamed
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
}

TEST_F(FilenameDateBackfillTest, RenameUsesFilenameDateWhenMetadataMissing) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path old_path = dir_ / "ABC_20261227_203801000_iOS.jpg";
    const fs::path new_path = dir_ / "2026-12-27_20-38-01-00_ABC_iOS.jpg";
    const auto id_opt = add_jpeg("ABC_20261227_203801000_iOS.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(old_path);

    // No fill flag: metadata must NOT be written, but the rename still uses
    // the filename-derived timestamp.
    EXPECT_EQ(run(""), 0);

    EXPECT_FALSE(fs::exists(old_path));
    EXPECT_TRUE(fs::exists(new_path));
    EXPECT_EQ(hex_sha256(new_path), before_hash);
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->path, new_path.string());
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, PartialTimestampWithoutMetadataIsNotRenamed) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    // "2024" may be a 4-digit camera sequence number; without embedded timestamp
    // metadata it must NOT be treated as a date, backfilled, or renamed.
    const fs::path path = dir_ / "IMG_2024_ISO.JPG";
    const fs::path sugg = dir_ / "sug.json";
    const auto id_opt = add_jpeg("IMG_2024_ISO.JPG", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --suggestions " + sugg.string()), 0);

    EXPECT_TRUE(fs::exists(path));
    EXPECT_EQ(hex_sha256(path), before_hash);
    EXPECT_EQ(store_.get_file_by_id(id)->path, path.string());
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
    EXPECT_TRUE(fs::exists(sugg));
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, MetadataDatePreservesFourDigitSequenceNumber) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path old_path = dir_ / "IMG_2024_ISO.JPG";
    const fs::path new_path = dir_ / "2025-11-30_12-30-00_IMG_2024_ISO.JPG";
    const auto id_opt = add_jpeg("IMG_2024_ISO.JPG", std::string("2025:11:30 12:30:00"));
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;

    EXPECT_EQ(run(""), 0);

    EXPECT_FALSE(fs::exists(old_path));
    EXPECT_TRUE(fs::exists(new_path));
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->path, new_path.string());
    EXPECT_TRUE(store_.check_integrity().ok);

    // Re-running with --lowercase converts the already-dated filename in place
    // without double-prefixing.
    const fs::path lower_path = dir_ / "2025-11-30_12-30-00_img_2024_iso.jpg";
    EXPECT_EQ(run("--lowercase"), 0);
    EXPECT_FALSE(fs::exists(new_path));
    EXPECT_TRUE(fs::exists(lower_path));
    EXPECT_EQ(store_.get_file_by_id(id)->path, lower_path.string());
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, PrefixAndSuffixMoveAfterTimestampWithLowercase) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path old_path = dir_ / "ABC_20261227_203801000_iOS.jpg";
    const fs::path new_path = dir_ / "2026-12-27_20-38-01-00_abc_ios.jpg";
    const auto id_opt = add_jpeg("ABC_20261227_203801000_iOS.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;

    EXPECT_EQ(run("--fill-date-from-filename --lowercase"), 0);

    EXPECT_FALSE(fs::exists(old_path));
    EXPECT_TRUE(fs::exists(new_path));
    EXPECT_EQ(store_.get_file_by_id(id)->path, new_path.string());
    EXPECT_EQ(store_.get_metadata(id)->date_time_original, "2026:12:27 20:38:01");
    EXPECT_TRUE(store_.check_integrity().ok);

    // Idempotent on second run.
    EXPECT_EQ(run("--fill-date-from-filename --lowercase"), 0);
    EXPECT_TRUE(fs::exists(new_path));
}

TEST_F(FilenameDateBackfillTest, ExistingMetadataDateReplacesFilenameTimestampAndKeepsNonDateTokens) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path old_path = dir_ / "ABC_20261227_203801000_iOS.jpg";
    const fs::path new_path = dir_ / "2024-05-06_07-08-09_ABC_iOS.jpg";
    const auto id_opt =
        add_jpeg("ABC_20261227_203801000_iOS.jpg", std::string("2024:05:06 07:08:09"));
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(old_path);

    EXPECT_EQ(run("--fill-date-from-filename"), 0);

    EXPECT_FALSE(fs::exists(old_path));
    EXPECT_TRUE(fs::exists(new_path));
    // File bytes and metadata date were NOT modified because metadata already existed.
    EXPECT_EQ(hex_sha256(new_path), before_hash);
    EXPECT_EQ(store_.get_metadata(id)->date_time_original, "2024:05:06 07:08:09");
    EXPECT_EQ(store_.get_file_by_id(id)->path, new_path.string());
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, ExistingCatalogDateIsNeverOverwritten) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg",
                                 std::string("2024:01:02 03:04:05"));
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    EXPECT_EQ(store_.get_metadata(id)->date_time_original, "2024:01:02 03:04:05");
    EXPECT_EQ(hex_sha256(path), before_hash);
}

TEST_F(FilenameDateBackfillTest, NonMediaFilesAreSkipped) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.txt";
    {
        std::ofstream ofs(path);
        ofs << "not media at all\n";
    }
    filededup::CatalogFileRecord rec;
    rec.path = path.string();
    rec.size_bytes = size_of(path);
    rec.category = filededup::FileCategory::Other;
    auto digest = filededup::sha256_hex_to_raw(hex_sha256(path));
    ASSERT_TRUE(digest.has_value());
    rec.has_full_sha256 = true;
    rec.full_sha256 = *digest;
    rec.hash_state = filededup::HashState::Full;
    ASSERT_TRUE(store_.upsert_file(rec).has_value());
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    EXPECT_EQ(hex_sha256(path), before_hash);
}

TEST_F(FilenameDateBackfillTest, ParentDirectoryTimestampIsIgnored) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path sub = dir_ / "20261227_203801000";
    fs::create_directories(sub);
    const fs::path path = sub / "IMG_1234.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Image);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename"), 0);

    // The stem has no timestamp; the parent directory's must not be parsed,
    // written into the file, or used for renaming.
    EXPECT_TRUE(fs::exists(path));
    EXPECT_EQ(hex_sha256(path), before_hash);
    EXPECT_EQ(store_.get_file_by_id(id)->path, path.string());
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
}

TEST_F(FilenameDateBackfillTest, OnDiskDatePresentIsNotOverwritten) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    // Give the file a real embedded date on disk first, then catalog it with
    // NO metadata record (catalog date empty, on-disk date present).
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2024:01:02 03:04:05",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Image);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    EXPECT_EQ(hex_sha256(path), before_hash);
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
}

TEST_F(FilenameDateBackfillTest, StaleCatalogAdoptsMatchingOnDiskDate) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    // Simulate an earlier backfill that replaced the file on disk but stopped
    // before updating the catalog: the embedded date now matches the filename
    // timestamp while the catalog identity is stale.
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2026:12:27 20:38:01",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const std::string disk_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    // The catalog adopts the on-disk date and refreshes size/SHA-256.
    auto meta_rec = store_.get_metadata(id);
    ASSERT_TRUE(meta_rec.has_value());
    EXPECT_EQ(meta_rec->date_time_original, "2026:12:27 20:38:01");
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->size_bytes, size_of(path));
    ASSERT_TRUE(file_rec->has_full_sha256);
    EXPECT_EQ(filededup::sha256_raw_to_hex(file_rec->full_sha256), disk_hash);
    EXPECT_EQ(hex_sha256(path), disk_hash);  // file itself untouched by adoption
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, PendingBackfillIntentIsReconciledOnNextRun) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const auto id_opt = add_jpeg("IMG_20261227_203801000.jpg", std::nullopt);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const auto before = store_.get_file_by_id(id);
    ASSERT_TRUE(before.has_value() && before->has_full_sha256);
    // Leave a durable intent as an interrupted backfill would, then simulate
    // the file replace having happened before the crash.
    filededup::CatalogOperation intent;
    intent.file_id = id;
    intent.workflow = "metadata_backfill";
    intent.status = filededup::CatalogOperationStatus::Intent;
    intent.old_path = path.string();
    intent.new_path = path.string();
    intent.expected_size_bytes = before->size_bytes;
    intent.has_expected_sha256 = true;
    intent.expected_sha256 = before->full_sha256;
    intent.reason = "date_from_filename:2026:12:27 20:38:01";
    ASSERT_TRUE(store_.append_operation(intent).has_value());
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2026:12:27 20:38:01",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const std::string disk_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    EXPECT_TRUE(store_.get_operations_requiring_recovery().empty());
    auto meta_rec = store_.get_metadata(id);
    ASSERT_TRUE(meta_rec.has_value());
    EXPECT_EQ(meta_rec->date_time_original, "2026:12:27 20:38:01");
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->size_bytes, size_of(path));
    ASSERT_TRUE(file_rec->has_full_sha256);
    EXPECT_EQ(filededup::sha256_raw_to_hex(file_rec->full_sha256), disk_hash);
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, JsonModeAdoptsMatchingOnDiskDate) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    // A prior run wrote the embedded date but stopped before the manifest:
    // metadata input is still empty while the date is already on disk.
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2026:12:27 20:38:01",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const std::string disk_hash = hex_sha256(path);
    const fs::path inv = dir_ / "inventory.json";
    const fs::path meta = dir_ / "metadata.json";
    const fs::path ops = dir_ / "ops.json";
    const fs::path sugg = dir_ / "sugg.json";
    {
        std::ofstream ofs(inv);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"file_scanner\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"size_bytes\":" << size_of(path) << "}]}";
    }
    {
        std::ofstream ofs(meta);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"metadata_extractor\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"category\":\"image\",\"metadata\":{}}]}";
    }

    EXPECT_EQ(run_json(inv, meta, ops, sugg, "--fill-date-from-filename --no-rename"), 0);

    EXPECT_EQ(hex_sha256(path), disk_hash);
    std::ifstream ifs(ops);
    nlohmann::json man;
    ASSERT_TRUE(ifs >> man);
    EXPECT_EQ(man.value("backfilled", 0u), 1u);
    bool saw_recovered = false;
    for (const auto& op : man.at("operations")) {
        if (op.value("status", "") == "backfilled") {
            saw_recovered = op.value("recovered", false);
            EXPECT_EQ(op.value("sha256", ""), disk_hash);
        }
    }
    EXPECT_TRUE(saw_recovered);
}

TEST_F(FilenameDateBackfillTest, OnDiskDateIsEffectiveRenameDateWhenCatalogEmpty) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    // The file already carries a real capture date that differs from the
    // filename timestamp; catalog it (identity valid) with no metadata record.
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2024:01:02 03:04:05",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Image);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string disk_hash = hex_sha256(path);
    const fs::path new_path = dir_ / "2024-01-02_03-04-05_IMG.jpg";

    EXPECT_EQ(run("--fill-date-from-filename"), 0);

    // Renamed by the embedded date (not the filename timestamp); bytes and
    // the embedded date itself are untouched, and nothing is backfilled
    // into the catalog (the on-disk date is only the effective rename date).
    EXPECT_FALSE(fs::exists(path));
    EXPECT_TRUE(fs::exists(new_path));
    EXPECT_EQ(hex_sha256(new_path), disk_hash);
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->path, new_path.string());
    auto meta_rec = store_.get_metadata(id);
    EXPECT_TRUE(!meta_rec.has_value() || meta_rec->date_time_original.empty());
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, OnDiskDateRenamesFileWithoutFilenameTimestamp) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_1234.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2024:01:02 03:04:05",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Image);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;
    const std::string disk_hash = hex_sha256(path);
    const fs::path new_path = dir_ / "2024-01-02_03-04-05_IMG_1234.jpg";

    EXPECT_EQ(run("--fill-date-from-filename"), 0);

    // No filename timestamp: previously skipped, now renamed by the embedded date.
    EXPECT_FALSE(fs::exists(path));
    EXPECT_TRUE(fs::exists(new_path));
    EXPECT_EQ(hex_sha256(new_path), disk_hash);
    auto file_rec = store_.get_file_by_id(id);
    ASSERT_TRUE(file_rec.has_value());
    EXPECT_EQ(file_rec->path, new_path.string());
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, JsonModeUsesOnDiskDateWhenMetadataEmpty) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    const auto w = filededup::run_process_binary(
        {"exiftool", "-overwrite_original", "-DateTimeOriginal=2024:01:02 03:04:05",
         path.string()});
    ASSERT_EQ(w.exit_code, 0);
    const std::string disk_hash = hex_sha256(path);
    const fs::path new_path = dir_ / "2024-01-02_03-04-05_IMG.jpg";
    const fs::path inv = dir_ / "inventory.json";
    const fs::path meta = dir_ / "metadata.json";
    const fs::path ops = dir_ / "ops.json";
    const fs::path sugg = dir_ / "sugg.json";
    {
        std::ofstream ofs(inv);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"file_scanner\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"size_bytes\":" << size_of(path) << "}]}";
    }
    {
        std::ofstream ofs(meta);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"metadata_extractor\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"category\":\"image\",\"metadata\":{}}]}";
    }

    EXPECT_EQ(run_json(inv, meta, ops, sugg, "--fill-date-from-filename"), 0);

    EXPECT_FALSE(fs::exists(path));
    EXPECT_TRUE(fs::exists(new_path));
    EXPECT_EQ(hex_sha256(new_path), disk_hash);
    std::ifstream ifs(ops);
    nlohmann::json man;
    ASSERT_TRUE(ifs >> man);
    EXPECT_EQ(man.value("backfilled", 0u), 0u);
    bool saw_ondisk_rename = false;
    for (const auto& op : man.at("operations")) {
        if (op.value("status", "") == "renamed") {
            saw_ondisk_rename = op.value("new_path", "") == new_path.string();
        }
    }
    EXPECT_TRUE(saw_ondisk_rename);
}

TEST_F(FilenameDateBackfillTest, CorruptMediaFailsGracefullyWithoutTempLeftovers) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    {
        std::ofstream ofs(path, std::ios::binary);
        ofs << "this is not a jpeg file at all, just garbage bytes for exiftool to reject........";
    }
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Image);
    ASSERT_TRUE(id_opt.has_value());
    const std::string before_hash = hex_sha256(path);

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    EXPECT_TRUE(fs::exists(path));
    EXPECT_EQ(hex_sha256(path), before_hash);
    for (const auto& de : fs::directory_iterator(dir_)) {
        EXPECT_EQ(de.path().filename().string().find(".filededup_meta."), std::string::npos)
            << "leftover temp file: " << de.path();
    }
}

TEST_F(FilenameDateBackfillTest, JsonModeBackfillThenRename) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    const fs::path path = dir_ / "IMG_20261227_203801000.jpg";
    const fs::path new_path = dir_ / "2026-12-27_20-38-01-00_IMG.jpg";
    write_bytes(path, kTinyJpeg, sizeof(kTinyJpeg));
    const fs::path inv = dir_ / "inventory.json";
    const fs::path meta = dir_ / "metadata.json";
    const fs::path ops = dir_ / "ops.json";
    const fs::path sugg = dir_ / "sugg.json";
    {
        std::ofstream ofs(inv);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"file_scanner\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"size_bytes\":" << size_of(path) << "}]}";
    }
    {
        std::ofstream ofs(meta);
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"metadata_extractor\",\"files\":[{"
               "\"file_id\":\"1\",\"path\":\""
            << path.string() << "\",\"category\":\"image\",\"metadata\":{}}]}";
    }
    const std::string before_hash = hex_sha256(path);

    // Dry run: file untouched, ops contain a planned backfill and a planned rename.
    EXPECT_EQ(run_json(inv, meta, ops, sugg, "--fill-date-from-filename --dry-run"), 0);
    EXPECT_TRUE(fs::exists(path));
    EXPECT_EQ(hex_sha256(path), before_hash);
    {
        std::ifstream ifs(ops);
        nlohmann::json man;
        ASSERT_TRUE(ifs >> man);
        ASSERT_TRUE(man.contains("operations"));
        std::size_t planned_backfill = 0, planned_rename = 0;
        for (const auto& op : man.at("operations")) {
            if (op.value("status", "") == "planned" && op.value("metadata_backfill", false)) {
                ++planned_backfill;
                EXPECT_EQ(op.value("inferred_date", ""), "2026:12:27 20:38:01");
            } else if (op.value("status", "") == "planned") {
                ++planned_rename;
            }
        }
        EXPECT_EQ(planned_backfill, 1u);
        EXPECT_EQ(planned_rename, 1u);
    }

    // Real run: EXIF written, file renamed, ops record the backfill.
    EXPECT_EQ(run_json(inv, meta, ops, sugg, "--fill-date-from-filename"), 0);
    EXPECT_FALSE(fs::exists(path));
    EXPECT_TRUE(fs::exists(new_path));
    const auto chk = filededup::run_process_binary(
        {"exiftool", "-j", "-n", "-DateTimeOriginal", new_path.string()});
    std::string chk_text(reinterpret_cast<const char*>(chk.stdout_data.data()),
                         chk.stdout_data.size());
    EXPECT_NE(chk_text.find("2026:12:27 20:38:01"), std::string::npos);
    {
        std::ifstream ifs(ops);
        nlohmann::json man;
        ASSERT_TRUE(ifs >> man);
        EXPECT_EQ(man.value("backfilled", 0u), 1u);
        bool saw_backfilled = false;
        for (const auto& op : man.at("operations")) {
            if (op.value("status", "") == "backfilled") saw_backfilled = true;
            if (op.value("status", "") == "renamed") {
                EXPECT_EQ(op.value("new_path", ""), new_path.string());
            }
        }
        EXPECT_TRUE(saw_backfilled);
    }
}

TEST_F(FilenameDateBackfillTest, VideoMp4Backfill) {
    if (!exiftool_available()) GTEST_SKIP() << "exiftool not available";
    if (!ffmpeg_available()) GTEST_SKIP() << "ffmpeg not available";
    const fs::path path = dir_ / "VID_20261227_203801.mp4";
    const auto gen = filededup::run_process_binary(
        {"ffmpeg", "-y", "-v", "quiet", "-f", "lavfi", "-i", "color=blue:s=16x16:d=0.1",
         "-frames:v", "1", path.string()});
    if (gen.exit_code != 0 || !fs::exists(path)) GTEST_SKIP() << "ffmpeg could not create mp4";
    const auto id_opt = add_existing_file(path, filededup::FileCategory::Video);
    ASSERT_TRUE(id_opt.has_value());
    const uint64_t id = *id_opt;

    EXPECT_EQ(run("--fill-date-from-filename --no-rename"), 0);

    auto meta_rec = store_.get_metadata(id);
    ASSERT_TRUE(meta_rec.has_value());
    EXPECT_EQ(meta_rec->date_time_original, "2026:12:27 20:38:01");
    const auto chk = filededup::run_process_binary(
        {"exiftool", "-j", "-n", "-CreateDate", path.string()});
    std::string chk_text(reinterpret_cast<const char*>(chk.stdout_data.data()),
                         chk.stdout_data.size());
    EXPECT_NE(chk_text.find("2026:12:27 20:38:01"), std::string::npos);
    EXPECT_TRUE(store_.check_integrity().ok);
}

TEST_F(FilenameDateBackfillTest, NoRenameWithoutFillFlagIsAUsageError) {
    EXPECT_EQ(run("--no-rename"), 2 << 8);  // std::system encodes exit code << 8
}
