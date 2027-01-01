#include <gtest/gtest.h>

#include "catalog_store.hpp"

#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace filededup;

namespace {

constexpr int64_t kSecond = 1000000000LL;
constexpr int64_t kTime0 = 1700000000LL * kSecond;  // 2023-11-14T22:13:20Z
constexpr int64_t kTime1 = kTime0 + kSecond;        // 2023-11-14T22:13:21Z

class TempDir {
public:
    explicit TempDir(const std::string& label) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() / ("filededup_listing_test_" + label + "_" + std::to_string(tick));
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

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

struct RunResult {
    int exit_code = -1;
    std::string out;
    std::string err;
};

// Runs the reporter with `args` and captures stdout and stderr.
RunResult run_reporter(const TempDir& dir, const std::string& args) {
    const fs::path out = dir.path() / "stdout.txt";
    const fs::path err = dir.path() / "stderr.txt";
    const std::string cmd = shell_quote(REPORTER_EXECUTABLE) + " " + args + " > " + shell_quote(out.string()) +
                            " 2> " + shell_quote(err.string());
    const int status = std::system(cmd.c_str());
    RunResult result;
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    result.out = read_text(out);
    result.err = read_text(err);
    return result;
}

std::string db_arg(const fs::path& db) { return " --db " + shell_quote(db.string()); }

Sha256Digest digest_of(uint8_t seed) {
    Sha256Digest digest{};
    for (std::size_t i = 0; i < digest.size(); ++i) digest[i] = static_cast<uint8_t>(seed + i);
    return digest;
}

std::string short_hash(const Sha256Digest& digest) { return sha256_raw_to_hex(digest).substr(0, 12); }

CatalogFileRecord record(const std::string& path, int64_t ctime_ns) {
    CatalogFileRecord r;
    r.path = path;
    r.size_bytes = 10;
    r.ctime_ns = ctime_ns;
    return r;
}

CatalogFileRecord with_full_hash(CatalogFileRecord r, const Sha256Digest& digest) {
    r.has_full_sha256 = true;
    r.full_sha256 = digest;
    return r;
}

// Creates a catalog holding `records`; file_ids are assigned in insertion order starting at 1.
void create_catalog(const fs::path& db, const std::vector<CatalogFileRecord>& records) {
    CatalogStore store;
    CatalogConfig cfg;
    cfg.open_mode = CatalogOpenMode::CreateIfMissing;
    std::string err;
    ASSERT_TRUE(store.open(db, cfg, &err)) << err;
    for (const auto& r : records) {
        ASSERT_TRUE(store.upsert_file(r, &err).has_value()) << err;
    }
}

std::string line_containing(const std::string& text, const std::string& needle) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.find(needle) != std::string::npos) return line;
    }
    return {};
}

// Counts code points, so multi-byte characters count once.
std::size_t code_points(const std::string& s) {
    std::size_t n = 0;
    for (char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

}  // namespace

TEST(ReporterListingTest, TableIsTheDefaultAndShowsOnlyTheShortHash) {
    TempDir dir("table");
    const fs::path db = dir.path() / "cat.lmdb";
    const Sha256Digest digest = digest_of(0x10);
    create_catalog(db, {with_full_hash(record("/photos/a.jpg", kTime0), digest), record("/photos/b.jpg", 0)});

    const RunResult r = run_reporter(dir, "--list-files" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_NE(r.out.find("| file_id | path"), std::string::npos) << r.out;
    EXPECT_EQ(r.out.find(sha256_raw_to_hex(digest)), std::string::npos) << "the full hash must not be printed";

    const std::string row_a = line_containing(r.out, "/photos/a.jpg");
    EXPECT_NE(row_a.find("2023-11-14T22:13:20Z"), std::string::npos) << row_a;
    EXPECT_NE(row_a.find(short_hash(digest) + " |"), std::string::npos) << row_a;

    const std::string row_b = line_containing(r.out, "/photos/b.jpg");
    EXPECT_EQ(row_b.find("2023"), std::string::npos) << "unknown timestamp must stay blank: " << row_b;
    EXPECT_EQ(code_points(row_b), code_points(row_a)) << row_b;
}

TEST(ReporterListingTest, CsvQuotesSpecialCharactersKeepsLongPathsAndLeavesMissingValuesEmpty) {
    TempDir dir("csv");
    const fs::path db = dir.path() / "cat.lmdb";
    const std::string tricky = "/data/a,\"b\".jpg";
    const std::string long_path = "/data/" + std::string(600, 'x') + ".jpg";
    CatalogFileRecord partial_only = record(long_path, 0);
    partial_only.has_partial_sha256 = true;  // a partial digest must never appear in the sha256 column
    partial_only.partial_sha256 = digest_of(0x55);
    create_catalog(db, {with_full_hash(record(tricky, kTime0), digest_of(0x10)), partial_only,
                        with_full_hash(record("/data/plain.png", kTime1), digest_of(0x20))});

    const RunResult r = run_reporter(dir, "--list-files --format csv" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    const std::string expected =
        "file_id,path,created,sha256\n" +
        std::string("1,\"/data/a,\"\"b\"\".jpg\",2023-11-14T22:13:20Z,") + short_hash(digest_of(0x10)) + "\n" +
        "2," + long_path + ",,\n" +
        "3,/data/plain.png,2023-11-14T22:13:21Z," + short_hash(digest_of(0x20)) + "\n";
    EXPECT_EQ(r.out, expected);
}

TEST(ReporterListingTest, RelativePathsAreDisplayedAsAbsolute) {
    TempDir dir("relative_paths");
    const fs::path db = dir.path() / "cat.lmdb";
    create_catalog(db, {record("File_Review/duplicates/images/IMG_4070_1_1.jpg", kTime0),
                        record("/photos/a.jpg", kTime0)});

    const RunResult r = run_reporter(dir, "--list-files --format csv" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;

    const std::string expected =
        (fs::current_path() / "File_Review/duplicates/images/IMG_4070_1_1.jpg")
            .lexically_normal()
            .string();
    EXPECT_NE(r.out.find("1," + expected + ","), std::string::npos) << r.out;
    EXPECT_EQ(r.out.find(",File_Review/"), std::string::npos) << r.out;
    // Already-absolute paths are unchanged.
    EXPECT_NE(r.out.find("2,/photos/a.jpg,"), std::string::npos) << r.out;
}

TEST(ReporterListingTest, TableKeepsEachFileOnOneLineAndAlignsMultibyteText) {
    TempDir dir("unicode");
    const fs::path db = dir.path() / "cat.lmdb";
    const std::string control = std::string("/tmp/line\nbreak\tand") + '\x01' + "ctrl.txt";
    create_catalog(db, {record("/photos/фото/café 📷.jpg", kTime0), record(control, 0),
                        record("/x/日本語.png", kTime1)});

    const RunResult r = run_reporter(dir, "--list-files" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_NE(r.out.find("/photos/фото/café 📷.jpg"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("/x/日本語.png"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("/tmp/line?break?and?ctrl.txt"), std::string::npos) << r.out;

    // Top rule, header, rule, three rows, bottom rule: seven lines, all equally wide in code points.
    std::istringstream lines(r.out);
    std::string line;
    std::size_t count = 0, width = 0;
    while (std::getline(lines, line)) {
        if (count == 0) width = code_points(line);
        EXPECT_EQ(code_points(line), width) << line;
        ++count;
    }
    EXPECT_EQ(count, 7u) << r.out;
}

TEST(ReporterListingTest, RowsFollowFileIdOrderAndEmptyCatalogPrintsOnlyTheHeader) {
    TempDir dir("order");
    const fs::path db = dir.path() / "cat.lmdb";
    create_catalog(db, {record("/c.jpg", 0), record("/a.jpg", 0), record("/b.jpg", 0)});

    const RunResult r = run_reporter(dir, "--list-files --format csv" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(r.out, "file_id,path,created,sha256\n1,/c.jpg,,\n2,/a.jpg,,\n3,/b.jpg,,\n");

    const fs::path empty = dir.path() / "empty.lmdb";
    create_catalog(empty, {});
    const RunResult none = run_reporter(dir, "--list-files --format csv" + db_arg(empty));
    ASSERT_EQ(none.exit_code, 0) << none.err;
    EXPECT_EQ(none.out, "file_id,path,created,sha256\n");

    const RunResult table = run_reporter(dir, "--list-files" + db_arg(empty));
    ASSERT_EQ(table.exit_code, 0) << table.err;
    EXPECT_EQ(std::count(table.out.begin(), table.out.end(), '\n'), 4) << table.out;  // rule, header, rule, rule
}

TEST(ReporterListingTest, DefaultOutputStaysTheSummary) {
    TempDir dir("summary");
    const fs::path db = dir.path() / "cat.lmdb";
    create_catalog(db, {record("/a.jpg", kTime0)});

    const RunResult r = run_reporter(dir, db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_NE(r.out.find("FILE MANAGEMENT SUMMARY"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("Total files scanned:"), std::string::npos) << r.out;
    EXPECT_EQ(r.out.find("file_id"), std::string::npos) << r.out;
}

TEST(ReporterListingTest, ListingOptionsAreValidatedBeforeAnyOutput) {
    TempDir dir("usage");
    const fs::path db = dir.path() / "cat.lmdb";
    create_catalog(db, {record("/a.jpg", 0)});

    const RunResult format_alone = run_reporter(dir, "--format csv" + db_arg(db));
    EXPECT_EQ(format_alone.exit_code, 2) << format_alone.err;
    EXPECT_TRUE(format_alone.out.empty());

    const RunResult bad_format = run_reporter(dir, "--list-files --format xml" + db_arg(db));
    EXPECT_EQ(bad_format.exit_code, 2) << bad_format.err;
    EXPECT_TRUE(bad_format.out.empty());

    const RunResult json_mode = run_reporter(dir, "--list-files --storage json");
    EXPECT_EQ(json_mode.exit_code, 2) << json_mode.err;
    EXPECT_TRUE(json_mode.out.empty());
}

TEST(ReporterListingTest, MissingCatalogFailsWithoutCreatingIt) {
    TempDir dir("missing");
    const fs::path db = dir.path() / "missing.lmdb";

    const RunResult r = run_reporter(dir, "--list-files" + db_arg(db));
    EXPECT_EQ(r.exit_code, 1) << r.err;
    EXPECT_TRUE(r.out.empty());
    EXPECT_NE(r.err.find("Cannot open LMDB catalog"), std::string::npos) << r.err;
    EXPECT_FALSE(fs::exists(db));
}

TEST(ReporterListingTest, MissingFilterListsOnlyMissingRecordsAndRequiresListFiles) {
    TempDir dir("missing_filter");
    const fs::path db = dir.path() / "cat.lmdb";
    CatalogFileRecord active = with_full_hash(record("/data/kept.jpg", kTime0), digest_of(0x10));
    CatalogFileRecord gone = with_full_hash(record("/data/gone.jpg", kTime1), digest_of(0x20));
    gone.scan_status = ScanStatus::Missing;
    create_catalog(db, {active, gone});

    const RunResult r = run_reporter(dir, "--list-files --format csv --missing" + db_arg(db));
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(r.out, "file_id,path,created,sha256\n2,/data/gone.jpg,2023-11-14T22:13:21Z," +
                         short_hash(digest_of(0x20)) + "\n");

    // --missing without --list-files is a usage error.
    const RunResult usage = run_reporter(dir, "--missing" + db_arg(db));
    EXPECT_EQ(usage.exit_code, 2) << usage.err;
    EXPECT_NE(usage.err.find("--missing requires --list-files"), std::string::npos) << usage.err;
}
