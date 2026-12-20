#include <gtest/gtest.h>
#include "config.hpp"
#include "json.hpp"
#include "json_interface.hpp"
#include "logger.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char ch : value) {
        if (ch == '\'') quoted += "'\\''";
        else quoted += ch;
    }
    quoted += "'";
    return quoted;
}

class FileDedupCliTest : public ::testing::Test {
protected:
    fs::path temp_dir;

    void SetUp() override {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_dir = fs::temp_directory_path() / ("filededup_test_" + std::to_string(stamp));
        fs::create_directories(temp_dir);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(temp_dir, ec);
    }

    int run_scanner(const fs::path& root, const fs::path& output) const {
        const std::string command = shell_quote(FILEDEDUP_EXECUTABLE) + " " +
            shell_quote(root.string()) + " --storage json --output " + shell_quote(output.string());
        return std::system(command.c_str());
    }

    void write_executable(const fs::path& path, const std::string& contents) const {
        std::ofstream script(path);
        script << contents;
        script.close();
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write |
                        fs::perms::owner_exec | fs::perms::group_read |
                        fs::perms::group_exec | fs::perms::others_read |
                        fs::perms::others_exec);
    }
};

TEST_F(FileDedupCliTest, HelpPrintsUsage) {
    const std::string command = shell_quote(FILEDEDUP_EXECUTABLE) + " --help > " +
        shell_quote((temp_dir / "help.txt").string());
    ASSERT_EQ(std::system(command.c_str()), 0);

    std::ifstream help(temp_dir / "help.txt");
    const std::string text((std::istreambuf_iterator<char>(help)), {});
    EXPECT_NE(text.find("Usage: filededup"), std::string::npos);
}

TEST_F(FileDedupCliTest, ScansNestedFilesIntoInventoryManifest) {
    const fs::path root = temp_dir / "input files";
    fs::create_directories(root / "nested");
    {
        std::ofstream(root / "photo.JPG", std::ios::binary) << "abc";
        std::ofstream(root / "nested" / "notes.txt") << "hello";
    }
    const fs::path output = temp_dir / "inventory.json";

    ASSERT_EQ(run_scanner(root, output), 0);
    ASSERT_TRUE(fs::exists(output));

    std::ifstream manifest_file(output);
    const json manifest = json::parse(manifest_file);
    ASSERT_EQ(manifest.at("tool"), "file_scanner");
    ASSERT_EQ(manifest.at("schema_version"), "1.0");
    ASSERT_EQ(manifest.at("files").size(), 2);

    bool saw_photo = false;
    bool saw_notes = false;
    for (const auto& file : manifest.at("files")) {
        EXPECT_TRUE(fs::path(file.at("path").get<std::string>()).is_absolute());
        EXPECT_TRUE(file.at("file_id").get<std::string>().starts_with("file_"));
        EXPECT_TRUE(file.at("filesystem").contains("created_time"));
        EXPECT_TRUE(file.at("filesystem").contains("modified_time"));

        if (file.at("filename") == "photo.JPG") {
            saw_photo = true;
            EXPECT_EQ(file.at("extension"), ".JPG");
            EXPECT_EQ(file.at("size_bytes"), 3);
        } else if (file.at("filename") == "notes.txt") {
            saw_notes = true;
            EXPECT_EQ(file.at("extension"), ".txt");
            EXPECT_EQ(file.at("size_bytes"), 5);
        }
    }
    EXPECT_TRUE(saw_photo);
    EXPECT_TRUE(saw_notes);
}

TEST_F(FileDedupCliTest, SkipsSymbolicLinks) {
    const fs::path root = temp_dir / "root";
    fs::create_directories(root);
    const fs::path target = root / "target.txt";
    std::ofstream(target) << "target";
    std::error_code ec;
    fs::create_symlink(target, root / "link.txt", ec);
    if (ec) GTEST_SKIP() << "Symbolic links are unavailable: " << ec.message();

    const fs::path output = temp_dir / "inventory.json";
    ASSERT_EQ(run_scanner(root, output), 0);
    std::ifstream manifest_file(output);
    const json manifest = json::parse(manifest_file);
    ASSERT_EQ(manifest.at("files").size(), 1);
    EXPECT_EQ(manifest.at("files").front().at("filename"), "target.txt");
}

TEST_F(FileDedupCliTest, CatalogInitExplicitlyCreatesReopenableCatalog) {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
    GTEST_SKIP() << "catalog support is disabled (LMDB not found)";
#else
    const fs::path db = temp_dir / "catalog files" / "archive.lmdb";
    const std::string command = shell_quote(FILEDEDUP_EXECUTABLE) +
        " catalog init --db " + shell_quote(db.string());
    ASSERT_EQ(std::system(command.c_str()), 0);
    EXPECT_TRUE(fs::is_regular_file(db / "data.mdb"));
    EXPECT_TRUE(fs::is_regular_file(db / "lock.mdb"));

    // Explicit initialization is idempotent and does not clear an existing catalog.
    ASSERT_EQ(std::system(command.c_str()), 0);
    const std::string invalid = shell_quote(FILEDEDUP_EXECUTABLE) +
        " catalog init --db " + shell_quote((temp_dir / "invalid.lmdb").string()) +
        " --unexpected >/dev/null 2>&1";
    EXPECT_NE(std::system(invalid.c_str()), 0);
    EXPECT_FALSE(fs::exists(temp_dir / "invalid.lmdb"));
#endif
}

TEST_F(FileDedupCliTest, ExtractsImageAndVideoMetadata) {
#ifndef METADATA_EXTRACTOR_EXECUTABLE
    GTEST_SKIP() << "metadata_extractor target is disabled (third_party/cpp_exiftool not present)";
#else
    const fs::path input_dir = temp_dir / "media";
    const fs::path mock_bin = temp_dir / "mock-bin";
    fs::create_directories(input_dir);
    fs::create_directories(mock_bin);
    std::ofstream(input_dir / "picture.JPG") << "image";
    std::ofstream(input_dir / "clip.mp4") << "video";

    write_executable(mock_bin / "ffprobe",
        "#!/bin/sh\n"
        "printf '%s\\n' '{\"format\":{\"duration\":\"12.5\"},"
        "\"streams\":[{\"codec_type\":\"video\",\"width\":1920,"
        "\"height\":1080,\"codec_name\":\"h264\","
        "\"r_frame_rate\":\"30/1\"}]}'\n");

    const fs::path inventory = temp_dir / "inventory.json";
    const fs::path output = temp_dir / "metadata.json";
    {
        std::ofstream manifest(inventory);
        manifest << json{
            {"schema_version", "1.0"},
            {"files", json::array({
                {{"file_id", "file_000001"}, {"path", (input_dir / "picture.JPG").string()}},
                {{"file_id", "file_000002"}, {"path", (input_dir / "clip.mp4").string()}}
            })}
        }.dump(2);
    }

    const std::string command = "env PATH=" + shell_quote(mock_bin.string()) +
        ":\"$PATH\" " + shell_quote(METADATA_EXTRACTOR_EXECUTABLE) +
        " --storage json" +
        " --input " + shell_quote(inventory.string()) +
        " --output " + shell_quote(output.string());
    ASSERT_EQ(std::system(command.c_str()), 0);

    std::ifstream metadata_file(output);
    const json metadata = json::parse(metadata_file);
    ASSERT_EQ(metadata.at("tool"), "metadata_extractor");
    ASSERT_EQ(metadata.at("files").size(), 2);

    const auto& image = metadata.at("files")[0];
    EXPECT_EQ(image.at("category"), "image");
    EXPECT_TRUE(image.at("exif").is_object() || image.at("exif").is_null());
    EXPECT_EQ(image.at("metadata_status"), "done");
    ASSERT_TRUE(image.at("sha256").is_string());
    EXPECT_EQ(image.at("sha256").get<std::string>().size(), 64u);

    const auto& video = metadata.at("files")[1];
    EXPECT_EQ(video.at("category"), "video");
    EXPECT_EQ(video.at("metadata_status"), "done");
    ASSERT_TRUE(video.at("sha256").is_string());
    EXPECT_EQ(video.at("sha256").get<std::string>().size(), 64u);
    EXPECT_EQ(video.at("metadata").at("duration_seconds"), "12.5");
    EXPECT_EQ(video.at("metadata").at("width"), 1920);
    EXPECT_EQ(video.at("metadata").at("height"), 1080);
    EXPECT_EQ(video.at("metadata").at("video_codec"), "h264");
    EXPECT_EQ(video.at("metadata").at("frame_rate"), "30/1");
#endif
}

TEST_F(FileDedupCliTest, ConfigAndSchemaFilesAreValidJson) {
    const fs::path src_dir(FILEDEDUP_SOURCE_DIR);
    for (const auto& rel : {"config/settings.json", "config/file_types.json", "schemas/inventory.schema.json"}) {
        json parsed;
        std::string error;
        ASSERT_TRUE(filededup::read_json_manifest(src_dir / rel, parsed, &error)) << rel << ": " << error;
        EXPECT_TRUE(parsed.is_object()) << rel;
    }

    json settings;
    ASSERT_TRUE(filededup::read_json_manifest(src_dir / "config/settings.json", settings));
    EXPECT_TRUE(settings.contains("exclude_patterns"));
    EXPECT_TRUE(settings.contains("include_patterns"));
    EXPECT_EQ(settings.at("follow_symlinks"), false);
    EXPECT_EQ(settings.at("compute_hash"), false);

    json types;
    ASSERT_TRUE(filededup::read_json_manifest(src_dir / "config/file_types.json", types));
    for (const char* cat : {"images", "videos", "audio", "documents"}) {
        ASSERT_TRUE(types.contains(cat));
        EXPECT_TRUE(types.at(cat).is_array());
        EXPECT_FALSE(types.at(cat).empty());
    }
}

TEST_F(FileDedupCliTest, LoggerFiltersLevelsAndWritesFile) {
    const fs::path log_path = temp_dir / "logs" / "scanner.log";
    filededup::Logger logger;
    logger.set_stderr_enabled(false);
    logger.set_level(filededup::LogLevel::Warn);
    std::string error;
    ASSERT_TRUE(logger.set_file(log_path, &error)) << error;

    logger.debug("test", "debug hidden");
    logger.info("test", "info hidden");
    logger.warn("test", "warn visible");
    logger.error("test", "error visible");
    logger.flush();

    std::ifstream ifs(log_path);
    const std::string text((std::istreambuf_iterator<char>(ifs)), {});
    EXPECT_EQ(text.find("debug hidden"), std::string::npos);
    EXPECT_EQ(text.find("info hidden"), std::string::npos);
    EXPECT_NE(text.find("[WARN] [test] warn visible"), std::string::npos);
    EXPECT_NE(text.find("[ERROR] [test] error visible"), std::string::npos);

    EXPECT_EQ(filededup::parse_log_level("DEBUG"), filededup::LogLevel::Debug);
    EXPECT_EQ(filededup::parse_log_level("warning"), filededup::LogLevel::Warn);
    EXPECT_FALSE(filededup::parse_log_level("verbose").has_value());
}

TEST_F(FileDedupCliTest, GlobMatchingAndConfigLoading) {
    EXPECT_TRUE(filededup::matches_glob("*.JPG", "IMG_1234.JPG"));
    EXPECT_FALSE(filededup::matches_glob("*.JPG", "IMG_1234.png"));
    EXPECT_TRUE(filededup::matches_glob("file_00?.txt", "file_001.txt"));
    EXPECT_FALSE(filededup::matches_glob("file_00?.txt", "file_0012.txt"));
    EXPECT_TRUE(filededup::matches_any_pattern({".git", "*.tmp"}, "cache.tmp", "sub/cache.tmp"));
    EXPECT_TRUE(filededup::matches_any_pattern({"sub/*.jpg"}, "a.jpg", "sub/a.jpg"));
    EXPECT_FALSE(filededup::matches_any_pattern({".git", "*.tmp"}, "photo.jpg", "sub/photo.jpg"));

    const fs::path cfg_path = temp_dir / "settings.json";
    {
        std::ofstream ofs(cfg_path);
        ofs << json{
            {"roots", {"/tmp/a"}},
            {"exclude_patterns", {"*.tmp", "ignored_dir"}},
            {"include_patterns", {"*.txt"}},
            {"follow_symlinks", false},
            {"compute_hash", true},
            {"threads", 2},
            {"log_level", "debug"},
            {"log_file", (temp_dir / "cfg.log").string()}
        }.dump(2);
    }

    filededup::ScannerConfig cfg;
    std::string error;
    ASSERT_TRUE(filededup::load_scanner_config(cfg_path, cfg, &error)) << error;
    ASSERT_EQ(cfg.roots.size(), 1u);
    EXPECT_EQ(cfg.roots[0], "/tmp/a");
    ASSERT_EQ(cfg.exclude_patterns.size(), 2u);
    ASSERT_EQ(cfg.include_patterns.size(), 1u);
    EXPECT_TRUE(cfg.compute_hash);
    EXPECT_EQ(cfg.threads, 2u);
    EXPECT_EQ(cfg.log_level, filededup::LogLevel::Debug);
}

TEST_F(FileDedupCliTest, ValidateInventoryManifestChecksRequiredFieldsAndFormats) {
    json valid = {
        {"schema_version", "1.0"},
        {"workflow_id", "wf-001"},
        {"tool", "file_scanner"},
        {"created_at", "2026-12-19T00:00:00Z"},
        {"status", "completed"},
        {"roots", {"/photos"}},
        {"files", json::array({
            {
                {"file_id", "file_000001"},
                {"path", "/photos/a.jpg"},
                {"filename", "a.jpg"},
                {"extension", ".jpg"},
                {"size_bytes", 3},
                {"filesystem", {
                    {"created_time", nullptr},
                    {"modified_time", {{"value", "2026-12-19T00:00:00Z"}, {"timezone_status", "utc"}}}
                }},
                {"permissions", 420},
                {"inode", 12345},
                {"device_id", 2049},
                {"sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
                {"metadata_status", "pending"}
            }
        })},
        {"errors", json::array()}
    };

    std::vector<std::string> errors;
    EXPECT_TRUE(filededup::validate_inventory_manifest(valid, &errors))
        << (errors.empty() ? "" : errors.front());

    json bad_id = valid;
    bad_id["files"][0]["file_id"] = "bad_1";
    errors.clear();
    EXPECT_FALSE(filededup::validate_inventory_manifest(bad_id, &errors));
    EXPECT_FALSE(errors.empty());

    json bad_hash = valid;
    bad_hash["files"][0]["sha256"] = "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD";
    errors.clear();
    EXPECT_FALSE(filededup::validate_inventory_manifest(bad_hash, &errors));

    json missing_workflow = valid;
    missing_workflow.erase("workflow_id");
    errors.clear();
    EXPECT_FALSE(filededup::validate_inventory_manifest(missing_workflow, &errors));
}

TEST_F(FileDedupCliTest, ScannerEmitsValidatedInventoryWithMetadataExcludeIncludeHashAndLogs) {
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(root / "keep");
    fs::create_directories(root / "skip_dir");
    {
        std::ofstream(root / "keep" / "abc.txt", std::ios::binary) << "abc";
        std::ofstream(root / "keep" / "temp.tmp", std::ios::binary) << "tmp";
        std::ofstream(root / "keep" / "photo.jpg", std::ios::binary) << "img";
        std::ofstream(root / "skip_dir" / "secret.txt", std::ios::binary) << "sec";
    }

    const fs::path cfg = temp_dir / "scan.json";
    {
        std::ofstream ofs(cfg);
        ofs << json{
            {"exclude_patterns", {"skip_dir", "*.tmp"}},
            {"include_patterns", {"*.txt"}},
            {"compute_hash", false},
            {"log_level", "debug"}
        }.dump(2);
    }

    const fs::path output = temp_dir / "inventory.json";
    const fs::path log_file = temp_dir / "scan.log";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json" +
        " --config " + shell_quote(cfg.string()) +
        " --output " + shell_quote(output.string()) +
        " --hash --threads 2" +
        " --workflow-id wf-phase1" +
        " --log-file " + shell_quote(log_file.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    std::vector<std::string> validation_errors;
    EXPECT_TRUE(filededup::validate_inventory_manifest(manifest, &validation_errors))
        << (validation_errors.empty() ? "" : validation_errors.front());

    EXPECT_EQ(manifest.at("workflow_id"), "wf-phase1");
    EXPECT_EQ(manifest.at("status"), "completed");
    EXPECT_TRUE(manifest.at("errors").empty());
    ASSERT_EQ(manifest.at("files").size(), 1u);

    const auto& file = manifest.at("files")[0];
    EXPECT_EQ(file.at("filename"), "abc.txt");
    EXPECT_EQ(file.at("size_bytes"), 3);
    EXPECT_FALSE(file.at("inode").is_null());
    EXPECT_FALSE(file.at("device_id").is_null());
    EXPECT_EQ(file.at("sha256"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    ASSERT_TRUE(fs::exists(log_file));
    std::ifstream lfs(log_file);
    const std::string log_text((std::istreambuf_iterator<char>(lfs)), {});
    EXPECT_NE(log_text.find("workflow_id=wf-phase1"), std::string::npos);
    EXPECT_NE(log_text.find("Scanned 1 files"), std::string::npos);
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
TEST_F(FileDedupCliTest, DefaultLmdbModeFailsClearlyWhenCatalogMissingWithoutCreatingIt) {
    const fs::path root = temp_dir / "src";
    fs::create_directories(root);
    std::ofstream(root / "hello.txt") << "hello";
    const fs::path missing_db = temp_dir / "missing.lmdb";

    const std::string scan_cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --db " + shell_quote(missing_db.string()) +
        " >/dev/null 2>&1";
    EXPECT_NE(std::system(scan_cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing_db));

    const std::string meta_cmd = shell_quote(METADATA_EXTRACTOR_EXECUTABLE) +
        " --db " + shell_quote(missing_db.string()) +
        " >/dev/null 2>&1";
    EXPECT_NE(std::system(meta_cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing_db));
}

TEST_F(FileDedupCliTest, LmdbScannerIncrementalDiffHandlesUnchangedModifiedAndMovedFiles) {
    const fs::path root = temp_dir / "archive";
    const fs::path db = temp_dir / "catalog.lmdb";
    fs::create_directories(root);

    const fs::path f_same = root / "same.txt";
    const fs::path f_mod = root / "mod.txt";
    const fs::path f_orig = root / "orig.txt";
    const fs::path f_moved = root / "moved.txt";
    {
        std::ofstream(f_same, std::ios::binary) << "abc";
        std::ofstream(f_mod, std::ios::binary) << "v1";
        std::ofstream(f_orig, std::ios::binary) << "move-me";
    }

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);

    // Initial scan (default LMDB mode, with --hash).
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --hash").c_str()), 0);

    uint64_t same_id = 0, mod_id = 0, orig_id = 0;
    {
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db));
        EXPECT_EQ(store.count_files(), 3u);
        auto r_same = store.find_file_by_path(f_same.string());
        auto r_mod = store.find_file_by_path(f_mod.string());
        auto r_orig = store.find_file_by_path(f_orig.string());
        ASSERT_TRUE(r_same.has_value());
        ASSERT_TRUE(r_mod.has_value());
        ASSERT_TRUE(r_orig.has_value());
        same_id = r_same->file_id;
        mod_id = r_mod->file_id;
        orig_id = r_orig->file_id;
        EXPECT_TRUE(r_same->has_full_sha256);
        EXPECT_EQ(filededup::sha256_raw_to_hex(r_same->full_sha256),
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

        // Mark same & orig as metadata Done so we can verify incremental scan preserves them.
        ASSERT_TRUE(store.set_meta_state(same_id, filededup::MetadataState::Done));
        ASSERT_TRUE(store.set_meta_state(mod_id, filededup::MetadataState::Done));
        ASSERT_TRUE(store.set_meta_state(orig_id, filededup::MetadataState::Done));
    }

    // Modify mod.txt (size changes) and rename orig.txt -> moved.txt.
    std::ofstream(f_mod, std::ios::binary) << "v2-modified";
    fs::rename(f_orig, f_moved);

    // Second scan without --hash: unchanged & moved stay Done; modified resets to Pending & clears hash.
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string())).c_str()), 0);

    {
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db));
        EXPECT_EQ(store.count_files(), 3u);

        auto r_same = store.find_file_by_path(f_same.string());
        ASSERT_TRUE(r_same.has_value());
        EXPECT_EQ(r_same->file_id, same_id);
        EXPECT_EQ(r_same->metadata_state, filededup::MetadataState::Done);
        EXPECT_TRUE(r_same->has_full_sha256);

        auto r_mod = store.find_file_by_path(f_mod.string());
        ASSERT_TRUE(r_mod.has_value());
        EXPECT_EQ(r_mod->file_id, mod_id);
        EXPECT_EQ(r_mod->metadata_state, filededup::MetadataState::Pending);
        EXPECT_FALSE(r_mod->has_full_sha256);

        EXPECT_FALSE(store.find_file_by_path(f_orig.string()).has_value());
        auto r_moved = store.find_file_by_path(f_moved.string());
        ASSERT_TRUE(r_moved.has_value());
        EXPECT_EQ(r_moved->file_id, orig_id);
        EXPECT_EQ(r_moved->metadata_state, filededup::MetadataState::Done);
        EXPECT_TRUE(r_moved->has_full_sha256);

        EXPECT_TRUE(store.check_integrity().ok);
    }
}

TEST_F(FileDedupCliTest, LmdbMetadataExtractorResumesHashesDualLookupRawOptInAndErrorHandling) {
    const fs::path root = temp_dir / "media_lmdb";
    const fs::path db = temp_dir / "meta.lmdb";
    const fs::path mock_bin = temp_dir / "mock-bin";
    fs::create_directories(root);
    fs::create_directories(mock_bin);

    const fs::path dup1 = root / "dup1.JPG";
    const fs::path dup2 = root / "dup2.JPG";
    const fs::path vid = root / "clip.mp4";
    const fs::path gone = root / "gone.txt";
    std::ofstream(dup1, std::ios::binary) << "same-bytes";
    std::ofstream(dup2, std::ios::binary) << "same-bytes";
    std::ofstream(vid, std::ios::binary) << "video-bytes";
    std::ofstream(gone, std::ios::binary) << "will-delete";

    write_executable(mock_bin / "ffprobe",
        "#!/bin/sh\n"
        "printf '%s\\n' '{\"format\":{\"duration\":\"8.25\"},"
        "\"streams\":[{\"codec_type\":\"video\",\"width\":1280,"
        "\"height\":720,\"codec_name\":\"h264\","
        "\"r_frame_rate\":\"30000/1001\"}]}'\n");

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string())).c_str()), 0);

    // Delete one file before extraction to trigger an explicit hash error.
    fs::remove(gone);

    // Process only 1 batch of size 1 (resumable run).
    const std::string step1 = "env PATH=" + shell_quote(mock_bin.string()) +
        ":\"$PATH\" " + shell_quote(METADATA_EXTRACTOR_EXECUTABLE) +
        " --db " + shell_quote(db.string()) +
        " --batch-size 1 --max-batches 1 --store-raw-metadata";
    ASSERT_EQ(std::system(step1.c_str()), 0);

    {
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db));
        EXPECT_EQ(store.find_files_by_meta_state(filededup::MetadataState::Pending).size(), 3u);
    }

    // Resume and finish the remaining 3 pending files.
    const std::string step2 = "env PATH=" + shell_quote(mock_bin.string()) +
        ":\"$PATH\" " + shell_quote(METADATA_EXTRACTOR_EXECUTABLE) +
        " --db " + shell_quote(db.string()) +
        " --batch-size 2 --threads 2 --store-raw-metadata";
    ASSERT_EQ(std::system(step2.c_str()), 0);

    {
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db));
        EXPECT_TRUE(store.find_files_by_meta_state(filededup::MetadataState::Pending).empty());
        EXPECT_EQ(store.find_files_by_meta_state(filededup::MetadataState::Done).size(), 3u);
        EXPECT_EQ(store.find_files_by_meta_state(filededup::MetadataState::Error).size(), 1u);

        // Dual lookup by path and content hash returns both duplicate file_ids.
        auto r1 = store.find_file_by_path(dup1.string());
        auto r2 = store.find_file_by_path(dup2.string());
        ASSERT_TRUE(r1.has_value());
        ASSERT_TRUE(r2.has_value());
        EXPECT_TRUE(r1->has_full_sha256);
        EXPECT_EQ(r1->full_sha256, r2->full_sha256);
        const auto by_hash = store.find_files_by_sha256(r1->full_sha256);
        EXPECT_EQ(by_hash.size(), 2u);

        // Video metadata + opt-in raw ffprobe payload persisted.
        auto rv = store.find_file_by_path(vid.string());
        ASSERT_TRUE(rv.has_value());
        auto mv = store.get_metadata(rv->file_id);
        ASSERT_TRUE(mv.has_value());
        EXPECT_EQ(mv->width, 1280);
        EXPECT_EQ(mv->height, 720);
        EXPECT_EQ(mv->video_codec, "h264");
        EXPECT_NEAR(mv->duration_seconds, 8.25, 1e-6);
        auto raw = store.get_raw_metadata(rv->file_id);
        ASSERT_TRUE(raw.has_value());
        EXPECT_FALSE(raw->ffprobe_blob.empty());

        // Missing file recorded as explicit error, never marked Done.
        auto rg = store.find_file_by_path(gone.string());
        ASSERT_TRUE(rg.has_value());
        EXPECT_EQ(rg->metadata_state, filededup::MetadataState::Error);
        EXPECT_EQ(rg->hash_state, filededup::HashState::Error);
        EXPECT_FALSE(rg->has_full_sha256);

        const auto integrity = store.check_integrity();
        EXPECT_TRUE(integrity.ok);
        EXPECT_GE(integrity.error_count, 1u);
    }
}

TEST_F(FileDedupCliTest, JsonToDbImportsInventoryAndMetadataIntoLmdb) {
    const fs::path inv_path = temp_dir / "inv.json";
    const fs::path meta_path = temp_dir / "meta.json";
    const fs::path db = temp_dir / "imported.lmdb";
    const std::string abc_sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

    {
        std::ofstream(inv_path) << json{
            {"schema_version", "1.0"},
            {"files", json::array({
                {{"file_id", "file_000001"}, {"path", "/archive/a.jpg"}, {"size_bytes", 3}},
                {{"file_id", "file_000002"}, {"path", "/archive/b.jpg"}, {"size_bytes", 3}}
            })}
        }.dump(2);
        std::ofstream(meta_path) << json{
            {"schema_version", "1.0"},
            {"files", json::array({
                {
                    {"file_id", "file_000001"},
                    {"path", "/archive/a.jpg"},
                    {"sha256", abc_sha},
                    {"exif", {{"Make", "Canon"}}},
                    {"metadata", {{"width", 4000}, {"height", 3000}, {"make", "Canon"}}}
                },
                {
                    {"file_id", "file_000002"},
                    {"path", "/archive/b.jpg"},
                    {"sha256", abc_sha},
                    {"metadata", {{"width", 4000}, {"height", 3000}}}
                }
            })}
        }.dump(2);
    }

    const std::string cmd = shell_quote(JSON_TO_DB_EXECUTABLE) +
        " --db " + shell_quote(db.string()) +
        " --inventory " + shell_quote(inv_path.string()) +
        " --metadata " + shell_quote(meta_path.string()) +
        " --create --store-raw-metadata";
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    EXPECT_EQ(store.count_files(), 2u);
    auto raw_sha = filededup::sha256_hex_to_raw(abc_sha);
    ASSERT_TRUE(raw_sha.has_value());
    EXPECT_EQ(store.find_files_by_sha256(*raw_sha).size(), 2u);
    auto ra = store.find_file_by_path("/archive/a.jpg");
    ASSERT_TRUE(ra.has_value());
    EXPECT_EQ(ra->metadata_state, filededup::MetadataState::Done);
    auto ma = store.get_metadata(ra->file_id);
    ASSERT_TRUE(ma.has_value());
    EXPECT_EQ(ma->width, 4000);
    EXPECT_EQ(ma->camera_make, "Canon");
    auto rawa = store.get_raw_metadata(ra->file_id);
    ASSERT_TRUE(rawa.has_value());
    EXPECT_FALSE(rawa->exif_blob.empty());
    EXPECT_TRUE(store.check_integrity().ok);
}
#endif

}  // namespace
