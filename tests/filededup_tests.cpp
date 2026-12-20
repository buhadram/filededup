#include <gtest/gtest.h>
#include "config.hpp"
#include "json.hpp"
#include "json_interface.hpp"
#include "logger.hpp"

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
            shell_quote(root.string()) + " --output " + shell_quote(output.string());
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

    const auto& video = metadata.at("files")[1];
    EXPECT_EQ(video.at("category"), "video");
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

}  // namespace
