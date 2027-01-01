#include <gtest/gtest.h>

#include "catalog_store.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace filededup;

namespace {

class TempDir {
public:
    explicit TempDir(const std::string& label) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                ("filededup_missing_test_" + label + "_" + std::to_string(tick));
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

struct RunResult {
    int exit_code = -1;
    std::string out;
    std::string err;
};

// Runs a command with stdout/stderr redirected into files and returns both.
RunResult run_command(const fs::path& dir, const std::string& command) {
    const fs::path out = dir / "stdout.txt";
    const fs::path err = dir / "stderr.txt";
    const std::string full = command + " > " + shell_quote(out.string()) + " 2> " +
                             shell_quote(err.string());
    const int status = std::system(full.c_str());
    RunResult result;
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    {
        std::ifstream in(out, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        result.out = buffer.str();
    }
    {
        std::ifstream in(err, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        result.err = buffer.str();
    }
    return result;
}

void write_file(const fs::path& path, const std::string& contents) {
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

class ScannerMissingTest : public ::testing::Test {
protected:
    TempDir dir{"scanner_missing"};
    fs::path data_root;
    fs::path db;
    fs::path config;

    void SetUp() override {
        data_root = dir.path() / "data";
        fs::create_directories(data_root);
        db = dir.path() / "cat.lmdb";
        config = dir.path() / "settings.json";
        write_file(config, "{\"exclude_patterns\": [\".git\", \"build\"]}\n");
        const RunResult init = run_command(dir.path(),
            shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " + shell_quote(db.string()));
        ASSERT_EQ(init.exit_code, 0) << init.err;
    }

    // Scans `root` (optional; defaults to data_root) with the given extra args.
    RunResult scan(const std::string& extra_args) const {
        return run_command(dir.path(), shell_quote(FILEDEDUP_EXECUTABLE) + " " +
            shell_quote(data_root.string()) + " --db " + shell_quote(db.string()) +
            " --config " + shell_quote(config.string()) + " " + extra_args);
    }

    // Exports the catalog and returns the scan_status of the record at `path`,
    // or an empty string when no record matches.
    std::string scan_status_of(const std::string& path) const {
        const fs::path out = dir.path() / "catalog.json";
        const RunResult r = run_command(dir.path(), shell_quote(DB_TO_JSON_EXECUTABLE) +
            " --db " + shell_quote(db.string()) + " --output " + shell_quote(out.string()));
        EXPECT_EQ(r.exit_code, 0) << r.err;
        std::ifstream in(out, std::ios::binary);
        const json doc = json::parse(in);
        for (const auto& rec : doc.at("records").at("files")) {
            if (rec.at("path").get<std::string>() == path) {
                return rec.at("scan_status").get<std::string>();
            }
        }
        return "";
    }
};

TEST_F(ScannerMissingTest, DeletedFileIsMarkedMissingOnlyWhenFlagIsOn) {
    write_file(data_root / "keep.jpg", "aaaa");
    write_file(data_root / "gone.jpg", "bbbb");

    ASSERT_EQ(scan("").exit_code, 0);

    fs::remove(data_root / "gone.jpg");

    // Without the flag nothing is marked.
    const RunResult plain = scan("");
    ASSERT_EQ(plain.exit_code, 0) << plain.err;
    EXPECT_EQ(scan_status_of((data_root / "gone.jpg").string()), "active");

    // With the flag the deleted file is marked and counted.
    const RunResult tracked = scan("--track-missing");
    ASSERT_EQ(tracked.exit_code, 0) << tracked.err;
    EXPECT_EQ(scan_status_of((data_root / "gone.jpg").string()), "missing");
    EXPECT_EQ(scan_status_of((data_root / "keep.jpg").string()), "active");
    EXPECT_NE(tracked.out.find("missing=1"), std::string::npos) << tracked.out;
}

TEST_F(ScannerMissingTest, MovedFileIsNotMarkedMissing) {
    write_file(data_root / "orig.jpg", "cccc");
    ASSERT_EQ(scan("").exit_code, 0);

    fs::rename(data_root / "orig.jpg", data_root / "renamed.jpg");

    const RunResult r = scan("--track-missing");
    ASSERT_EQ(r.exit_code, 0) << r.err;
    // The move is detected (file_id preserved, path updated), not a deletion.
    EXPECT_EQ(scan_status_of((data_root / "orig.jpg").string()), "");
    EXPECT_EQ(scan_status_of((data_root / "renamed.jpg").string()), "active");
    EXPECT_NE(r.out.find("moved=1"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("missing=0"), std::string::npos) << r.out;
}

TEST_F(ScannerMissingTest, SubsetScanDoesNotMarkFilesOutsideScannedRoot) {
    write_file(data_root / "a.jpg", "aaaa");
    const fs::path other = dir.path() / "other";
    fs::create_directories(other);
    write_file(other / "b.jpg", "bbbb");

    // First scan both roots so the catalog knows about both files.
    const RunResult both = run_command(dir.path(), shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(data_root.string()) + " " + shell_quote(other.string()) +
        " --db " + shell_quote(db.string()) + " --config " + shell_quote(config.string()));
    ASSERT_EQ(both.exit_code, 0) << both.err;

    // Delete a file under "other", then scan only "data" with tracking on:
    // the file under the unscanned root must not be marked missing.
    fs::remove(other / "b.jpg");
    const RunResult r = scan("--track-missing");
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(scan_status_of((other / "b.jpg").string()), "active");
}

TEST_F(ScannerMissingTest, ReappearingFileBecomesActiveAgain) {
    write_file(data_root / "comeback.jpg", "dddd");
    ASSERT_EQ(scan("").exit_code, 0);

    fs::remove(data_root / "comeback.jpg");
    ASSERT_EQ(scan("--track-missing").exit_code, 0);
    EXPECT_EQ(scan_status_of((data_root / "comeback.jpg").string()), "missing");

    write_file(data_root / "comeback.jpg", "dddd");
    const RunResult r = scan("--track-missing");
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(scan_status_of((data_root / "comeback.jpg").string()), "active");
    EXPECT_NE(r.out.find("missing=0"), std::string::npos) << r.out;
}

TEST_F(ScannerMissingTest, TrackMissingWithJsonStorageIsAUsageError) {
    write_file(data_root / "a.jpg", "aaaa");
    const RunResult r = run_command(dir.path(), shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(data_root.string()) + " --storage json --track-missing" +
        " --config " + shell_quote(config.string()));
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(r.err.find("--track-missing requires --storage lmdb"), std::string::npos) << r.err;
}

TEST_F(ScannerMissingTest, FirstScanWithFlagMarksNothingMissing) {
    write_file(data_root / "a.jpg", "aaaa");
    write_file(data_root / "b.jpg", "bbbb");

    // Files added by this very run must never be marked missing by it.
    const RunResult r = scan("--track-missing");
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(scan_status_of((data_root / "a.jpg").string()), "active");
    EXPECT_EQ(scan_status_of((data_root / "b.jpg").string()), "active");
    EXPECT_NE(r.out.find("missing=0"), std::string::npos) << r.out;
}

TEST_F(ScannerMissingTest, UnchangedFileWithMissingStatusIsReactivated) {
    write_file(data_root / "stale.jpg", "dddd");
    ASSERT_EQ(scan("").exit_code, 0);

    // Simulate a previous --track-missing run that marked the file missing,
    // then re-scan: the byte-identical file must be reactivated even though
    // the unchanged path normally skips the record.
    {
        CatalogStore store;
        CatalogConfig cfg;
        cfg.open_mode = CatalogOpenMode::OpenExisting;
        std::string err;
        ASSERT_TRUE(store.open(db, cfg, &err)) << err;
        auto rec = store.find_file_by_path((data_root / "stale.jpg").string());
        ASSERT_TRUE(rec.has_value());
        rec->scan_status = ScanStatus::Missing;
        const bool ok = store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
            std::string e;
            return batch.upsert_file(*rec, &e) != 0;
        }, &err);
        ASSERT_TRUE(ok) << err;
    }
    EXPECT_EQ(scan_status_of((data_root / "stale.jpg").string()), "missing");

    const RunResult r = scan("--track-missing");
    ASSERT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(scan_status_of((data_root / "stale.jpg").string()), "active");
    EXPECT_NE(r.out.find("missing=0"), std::string::npos) << r.out;
}

TEST_F(ScannerMissingTest, IncompleteRootSkipsMissingTracking) {
    write_file(data_root / "a.jpg", "aaaa");
    ASSERT_EQ(scan("").exit_code, 0);

    // Scanning a nonexistent root must not mark the existing file as missing.
    const fs::path ghost = dir.path() / "does-not-exist";
    const RunResult r = run_command(dir.path(), shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(ghost.string()) + " --db " + shell_quote(db.string()) +
        " --config " + shell_quote(config.string()) + " --track-missing");
    EXPECT_EQ(r.exit_code, 0) << r.err;
    EXPECT_EQ(scan_status_of((data_root / "a.jpg").string()), "active");
    EXPECT_NE(r.err.find("Missing-file tracking skipped"), std::string::npos) << r.err;
}

}  // namespace
