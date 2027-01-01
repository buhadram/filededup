#include <gtest/gtest.h>
#include "config.hpp"
#include "hashing.hpp"
#include <nlohmann/json.hpp>
#include "json_interface.hpp"
#include "logger.hpp"
#include "progress_writer.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#include "operation_journal.hpp"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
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
    EXPECT_NE(text.find("--no-hash"), std::string::npos);
    EXPECT_NE(text.find("auto = CPU threads - 1"), std::string::npos);
    EXPECT_NE(text.find("${HOME}/.config/filededup/settings.json"), std::string::npos);
    EXPECT_NE(text.find("/etc/filededup/settings.json"), std::string::npos);
    EXPECT_NE(text.find("built-in defaults"), std::string::npos);
    EXPECT_EQ(text.find("./config/settings.json"), std::string::npos);
    for (const char* removed : {"--exclude", "--include", "--include-eadir",
                                "--ignore-eadir", "--hash"}) {
        EXPECT_EQ(text.find(removed), std::string::npos) << removed;
    }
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

TEST_F(FileDedupCliTest, MetadataExtractorSkipsZeroSentinelDateTags) {
#ifndef METADATA_EXTRACTOR_EXECUTABLE
    GTEST_SKIP() << "metadata_extractor target is disabled (third_party/cpp_exiftool not present)";
#else
    const fs::path input_dir = temp_dir / "zero_dates";
    const fs::path mock_bin = temp_dir / "mock-bin-zero";
    fs::create_directories(input_dir);
    fs::create_directories(mock_bin);
    for (const char* name : {"fallback.jpg", "precedence.jpg", "chain.jpg", "allzero.jpg"}) {
        std::ofstream(input_dir / name) << "image";
    }

    // Mock exiftool: DateTimeOriginal zero must not shadow fallback tags;
    // a valid DateTimeOriginal still wins; all-zero yields no usable date.
    const auto rec = [&input_dir](const char* name, const char* tags) {
        return std::string("{\"SourceFile\":\"") + (input_dir / name).string() + "\"," + tags + "}";
    };
    const std::string script =
        "#!/bin/sh\nprintf '%s\\n' '[" +
        rec("fallback.jpg",
            "\"DateTimeOriginal\":\"0000:00:00 00:00:00\",\"CreateDate\":\"2024:01:02 03:04:05\"") +
        "," +
        rec("precedence.jpg",
            "\"DateTimeOriginal\":\"2020:05:06 07:08:09\",\"CreateDate\":\"2024:01:02 03:04:05\"") +
        "," +
        rec("chain.jpg",
            "\"DateTimeOriginal\":\"\",\"CreateDate\":\"0000:00:00 00:00:00\","
            "\"MediaCreateDate\":\"0000:00:00 00:00:00\",\"CreationDate\":\"2019:11:12 13:14:15\"") +
        "," + rec("allzero.jpg", "\"DateTimeOriginal\":\"0000:00:00 00:00:00\"") + "]'\n";
    write_executable(mock_bin / "exiftool", script);

    const fs::path inventory = temp_dir / "zero_inventory.json";
    const fs::path output = temp_dir / "zero_metadata.json";
    {
        std::ofstream manifest(inventory);
        manifest << json{
            {"schema_version", "1.0"},
            {"files", json::array({
                {{"file_id", "1"}, {"path", (input_dir / "fallback.jpg").string()}},
                {{"file_id", "2"}, {"path", (input_dir / "precedence.jpg").string()}},
                {{"file_id", "3"}, {"path", (input_dir / "chain.jpg").string()}},
                {{"file_id", "4"}, {"path", (input_dir / "allzero.jpg").string()}}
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
    const auto& files = metadata.at("files");
    ASSERT_EQ(files.size(), 4);
    EXPECT_EQ(files[0].at("metadata").at("date_time_original"), "2024:01:02 03:04:05");
    EXPECT_EQ(files[1].at("metadata").at("date_time_original"), "2020:05:06 07:08:09");
    EXPECT_EQ(files[2].at("metadata").at("date_time_original"), "2019:11:12 13:14:15");
    EXPECT_EQ(files[3].at("metadata").find("date_time_original"), files[3].at("metadata").end());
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
    EXPECT_FALSE(settings.contains("ignore_eadir"));
    EXPECT_EQ(
        settings.at("exclude_patterns").get<std::vector<std::string>>(),
        (std::vector<std::string>{".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"}));
    EXPECT_EQ(settings.at("follow_symlinks"), false);
    EXPECT_EQ(settings.at("compute_hash"), true);
    EXPECT_EQ(settings.at("threads"), 0);

    json types;
    ASSERT_TRUE(filededup::read_json_manifest(src_dir / "config/file_types.json", types));
    for (const char* cat : {"images", "videos", "audio", "documents"}) {
        ASSERT_TRUE(types.contains(cat));
        EXPECT_TRUE(types.at(cat).is_array());
        EXPECT_FALSE(types.at(cat).empty());
    }
}

TEST_F(FileDedupCliTest, LoggerFiltersLevelsAndWritesJsonLines) {
    filededup::Logger logger;
    logger.set_level(filededup::LogLevel::Warn);

    std::ostringstream capture;
    std::streambuf* old_buf = std::cerr.rdbuf(capture.rdbuf());
    logger.debug("test", "debug hidden");
    logger.info("test", "info hidden");
    logger.warn("test", "warn visible");
    logger.error("test", "error visible");
    logger.flush();
    std::cerr.rdbuf(old_buf);

    const std::string text = capture.str();
    EXPECT_EQ(text.find("debug hidden"), std::string::npos);
    EXPECT_EQ(text.find("info hidden"), std::string::npos);
    EXPECT_NE(text.find("\"level\":\"WARN\",\"logger\":\"test\",\"msg\":\"warn visible\""),
              std::string::npos);
    EXPECT_NE(text.find("\"level\":\"ERROR\",\"logger\":\"test\",\"msg\":\"error visible\""),
              std::string::npos);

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
    EXPECT_TRUE(filededup::matches_any_pattern({"ire:\\.jpe?g$"}, "A.JPG", "sub/A.JPG"));

    filededup::ScannerConfig cfg;
    EXPECT_EQ(cfg.exclude_patterns,
              (std::vector<std::string>{".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"}));
    EXPECT_TRUE(cfg.include_patterns.empty());
    EXPECT_TRUE(cfg.compute_hash);
    EXPECT_EQ(cfg.threads, 0u);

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
            {"log_level", "debug"}
        }.dump(2);
    }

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

TEST_F(FileDedupCliTest, ScannerConfigThreadsAutoAndValidation) {
    const fs::path zero_path = temp_dir / "threads_zero.json";
    {
        std::ofstream ofs(zero_path);
        ofs << R"({"threads": 0})";
    }
    filededup::ScannerConfig cfg;
    std::string error;
    ASSERT_TRUE(filededup::load_scanner_config(zero_path, cfg, &error)) << error;
    EXPECT_EQ(cfg.threads, 0u);
    EXPECT_TRUE(cfg.compute_hash);

    const fs::path negative_path = temp_dir / "threads_negative.json";
    {
        std::ofstream ofs(negative_path);
        ofs << R"({"threads": -1})";
    }
    filededup::ScannerConfig negative_cfg;
    EXPECT_FALSE(filededup::load_scanner_config(negative_path, negative_cfg, &error));
    EXPECT_NE(error.find("Config file"), std::string::npos) << error;
    EXPECT_NE(error.find("'threads'"), std::string::npos) << error;

    const fs::path type_path = temp_dir / "threads_type.json";
    {
        std::ofstream ofs(type_path);
        ofs << R"({"threads": "many"})";
    }
    filededup::ScannerConfig type_cfg;
    EXPECT_FALSE(filededup::load_scanner_config(type_path, type_cfg, &error));
    EXPECT_NE(error.find("Config file"), std::string::npos) << error;
    EXPECT_NE(error.find("'threads'"), std::string::npos) << error;

    // A late-field failure must not leave earlier fields mutated.
    const fs::path late_path = temp_dir / "threads_late_failure.json";
    {
        std::ofstream ofs(late_path);
        ofs << R"({"exclude_patterns": ["custom"], "threads": -1})";
    }
    filededup::ScannerConfig late_cfg;
    EXPECT_FALSE(filededup::load_scanner_config(late_path, late_cfg, &error));
    EXPECT_EQ(late_cfg.exclude_patterns,
              (std::vector<std::string>{".git", "build", "node_modules", "*.tmp",
                                        "cache", "@eaDir"}));
    EXPECT_EQ(late_cfg.threads, 0u);
}

TEST_F(FileDedupCliTest, ResolveWorkerThreadsUsesHardwareConcurrencyAutoDefault) {
    const unsigned hw = std::thread::hardware_concurrency();
    const std::size_t expected =
        static_cast<std::size_t>(hw == 0 ? 1u : (hw > 1 ? hw - 1 : 1u));
    EXPECT_EQ(filededup::resolve_worker_threads(0), expected);
    EXPECT_EQ(filededup::resolve_worker_threads(1), 1u);
    EXPECT_EQ(filededup::resolve_worker_threads(7), 7u);
}

TEST_F(FileDedupCliTest, PatternMatcherSupportsGlobsAndRegexes) {
    filededup::PatternMatcher globs;
    std::string error;
    ASSERT_TRUE(globs.compile({"*.JPG", "file_00?.txt", "@eaDir"},
                              "exclude_patterns", &error)) << error;
    EXPECT_TRUE(globs.matches("IMG_1234.JPG"));
    EXPECT_FALSE(globs.matches("IMG_1234.png"));
    EXPECT_TRUE(globs.matches("file_001.txt"));
    EXPECT_FALSE(globs.matches("file_0012.txt"));
    EXPECT_TRUE(globs.matches("@eaDir"));
    EXPECT_FALSE(globs.matches("@eadir"));

    filededup::PatternMatcher cache_dir;
    ASSERT_TRUE(cache_dir.compile({"cache"}, "exclude_patterns", &error)) << error;
    EXPECT_TRUE(cache_dir.matches("cache", "cache"));

    filededup::PatternMatcher cache_children;
    ASSERT_TRUE(cache_children.compile({"cache/*"}, "exclude_patterns", &error)) << error;
    EXPECT_FALSE(cache_children.matches("cache", "cache"));
    EXPECT_FALSE(cache_children.matches("cache"));
    EXPECT_TRUE(cache_children.matches("a.txt", "cache/a.txt"));

    filededup::PatternMatcher case_sensitive_regex;
    ASSERT_TRUE(case_sensitive_regex.compile({"re:^IMG_\\d{4}\\.JPG$"},
                                             "exclude_patterns", &error)) << error;
    EXPECT_TRUE(case_sensitive_regex.matches("IMG_1234.JPG"));
    EXPECT_FALSE(case_sensitive_regex.matches("img_1234.jpg"));

    filededup::PatternMatcher recycle_regex;
    ASSERT_TRUE(recycle_regex.compile({"regex:(^|/)#recycle(/|$)"},
                                      "exclude_patterns", &error)) << error;
    EXPECT_TRUE(recycle_regex.matches("a.jpg", "photos/#recycle/a.jpg"));
    EXPECT_FALSE(recycle_regex.matches("a.jpg", "photos/keep/a.jpg"));

    filededup::PatternMatcher case_insensitive_regex;
    ASSERT_TRUE(case_insensitive_regex.compile(
                    {"ire:\\.jpe?g$", "iregex:^thumbs\\.db$"},
                    "include_patterns", &error)) << error;
    EXPECT_TRUE(case_insensitive_regex.matches("Photo.JPEG"));
    EXPECT_TRUE(case_insensitive_regex.matches("a.jpg"));
    EXPECT_TRUE(case_insensitive_regex.matches("THUMBS.DB"));
    EXPECT_FALSE(case_insensitive_regex.matches("photo.png"));

    filededup::PatternMatcher explicit_glob;
    ASSERT_TRUE(explicit_glob.compile({"glob:re:notes*.txt"},
                                      "exclude_patterns", &error)) << error;
    EXPECT_TRUE(explicit_glob.matches("re:notes-1.txt"));
    EXPECT_FALSE(explicit_glob.matches("notes-1.txt"));

    filededup::PatternMatcher uppercase_re_is_glob;
    ASSERT_TRUE(uppercase_re_is_glob.compile({"RE:notes*"},
                                             "exclude_patterns", &error)) << error;
    EXPECT_TRUE(uppercase_re_is_glob.matches("RE:notes-1.txt"));
    EXPECT_FALSE(uppercase_re_is_glob.matches("re:notes-1.txt"));

    for (const char* bad : {"", "re:", "regex:", "ire:", "iregex:", "glob:",
                            "re:[unterminated"}) {
        filededup::PatternMatcher invalid;
        error.clear();
        EXPECT_FALSE(invalid.compile({bad}, "exclude_patterns", &error)) << bad;
        EXPECT_NE(error.find("exclude_patterns"), std::string::npos) << error;
        EXPECT_NE(error.find("index 0"), std::string::npos) << error;
        EXPECT_NE(error.find(bad), std::string::npos) << error;
    }

    filededup::PatternMatcher invalid_second;
    error.clear();
    EXPECT_FALSE(invalid_second.compile({"*.tmp", "re:[unterminated"},
                                        "include_patterns", &error));
    EXPECT_NE(error.find("include_patterns"), std::string::npos) << error;
    EXPECT_NE(error.find("index 1"), std::string::npos) << error;
    EXPECT_NE(error.find("re:[unterminated"), std::string::npos) << error;
}

TEST_F(FileDedupCliTest, ConfigRejectsInvalidPatternsAndIgnoresLegacyEadirKey) {
    const fs::path cfg_path = temp_dir / "bad_patterns.json";
    for (const char* bad : {"", "re:", "regex:", "ire:", "iregex:", "glob:",
                            "re:[unterminated"}) {
        {
            std::ofstream ofs(cfg_path);
            ofs << json{{"exclude_patterns", {bad}}}.dump(2);
        }
        filededup::ScannerConfig cfg;
        std::string error;
        EXPECT_FALSE(filededup::load_scanner_config(cfg_path, cfg, &error)) << bad;
        EXPECT_NE(error.find("exclude_patterns"), std::string::npos) << error;
        EXPECT_NE(error.find(bad), std::string::npos) << error;
        // Transactional load: failure leaves the caller's config untouched.
        EXPECT_EQ(cfg.exclude_patterns,
                  (std::vector<std::string>{".git", "build", "node_modules", "*.tmp",
                                            "cache", "@eaDir"}))
            << bad;
    }
    {
        std::ofstream ofs(cfg_path);
        ofs << json{{"include_patterns", {"re:[unterminated"}}}.dump(2);
    }
    {
        filededup::ScannerConfig cfg;
        std::string error;
        EXPECT_FALSE(filededup::load_scanner_config(cfg_path, cfg, &error));
        EXPECT_NE(error.find("include_patterns"), std::string::npos) << error;
        EXPECT_NE(error.find("re:[unterminated"), std::string::npos) << error;
    }

    const fs::path legacy_path = temp_dir / "legacy.json";
    {
        std::ofstream ofs(legacy_path);
        ofs << json{
            {"ignore_eadir", true},
            {"exclude_patterns", {".git", "*.tmp"}}
        }.dump(2);
    }
    filededup::ScannerConfig legacy_cfg;
    std::string legacy_error;
    bool saw_legacy = false;
    ASSERT_TRUE(filededup::load_scanner_config(legacy_path, legacy_cfg,
                                               &legacy_error, &saw_legacy))
        << legacy_error;
    EXPECT_TRUE(saw_legacy);
    EXPECT_EQ(legacy_cfg.exclude_patterns,
              (std::vector<std::string>{".git", "*.tmp"}));
}

TEST_F(FileDedupCliTest, NetworkFsAndStatSyncConfigParsingAndDetection) {
    // Defaults.
    filededup::ScannerConfig cfg;
    EXPECT_EQ(cfg.network_fs, filededup::NetworkFsMode::Auto);
    EXPECT_EQ(cfg.stat_sync, filededup::StatSyncMode::AsStat);
    EXPECT_EQ(cfg.io_retries, 3u);
    EXPECT_EQ(cfg.io_retry_delay_ms, 100);

    // Parse helpers accept canonical values and reject unknown ones.
    EXPECT_EQ(filededup::parse_network_fs_mode("auto"), filededup::NetworkFsMode::Auto);
    EXPECT_EQ(filededup::parse_network_fs_mode("on"), filededup::NetworkFsMode::On);
    EXPECT_EQ(filededup::parse_network_fs_mode("off"), filededup::NetworkFsMode::Off);
    EXPECT_FALSE(filededup::parse_network_fs_mode("bogus").has_value());

    EXPECT_EQ(filededup::parse_stat_sync_mode("default"), filededup::StatSyncMode::AsStat);
    EXPECT_EQ(filededup::parse_stat_sync_mode("dont-sync"), filededup::StatSyncMode::DontSync);
    EXPECT_EQ(filededup::parse_stat_sync_mode("force-sync"), filededup::StatSyncMode::ForceSync);
    EXPECT_FALSE(filededup::parse_stat_sync_mode("always").has_value());

    // A local temp directory is not a network filesystem.
    EXPECT_FALSE(filededup::is_network_filesystem(temp_dir));

    // Config file round-trips the new fields.
    const fs::path cfg_path = temp_dir / "netfs.json";
    {
        std::ofstream ofs(cfg_path);
        ofs << json{
            {"network_fs_mode", "on"},
            {"stat_sync", "dont-sync"},
            {"io_retries", 5},
            {"io_retry_delay_ms", 250}
        }.dump(2);
    }
    std::string error;
    ASSERT_TRUE(filededup::load_scanner_config(cfg_path, cfg, &error)) << error;
    EXPECT_EQ(cfg.network_fs, filededup::NetworkFsMode::On);
    EXPECT_EQ(cfg.stat_sync, filededup::StatSyncMode::DontSync);
    EXPECT_EQ(cfg.io_retries, 5u);
    EXPECT_EQ(cfg.io_retry_delay_ms, 250);

    // Invalid values are rejected.
    {
        std::ofstream ofs(cfg_path);
        ofs << json{{"network_fs_mode", "sometimes"}}.dump(2);
    }
    error.clear();
    EXPECT_FALSE(filededup::load_scanner_config(cfg_path, cfg, &error));
    EXPECT_FALSE(error.empty());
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
        " --threads 2" +
        " --workflow-id wf-phase1" +
        " 2> " + shell_quote(log_file.string());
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

TEST_F(FileDedupCliTest, ScannerHonorsEadirThroughExcludePatterns) {
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(root / "keep" / "@eaDir");
    {
        std::ofstream(root / "keep" / "photo.jpg", std::ios::binary) << "img";
        std::ofstream(root / "keep" / "@eaDir" / "meta.bin", std::ios::binary) << "meta";
    }

    const fs::path exclude_cfg = temp_dir / "with_eadir.json";
    {
        std::ofstream ofs(exclude_cfg);
        ofs << json{
            {"exclude_patterns",
             {".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"}}
        }.dump(2);
    }
    const fs::path output = temp_dir / "inventory.json";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(exclude_cfg.string()) +
        " --output " + shell_quote(output.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 1u);
    EXPECT_EQ(manifest.at("files")[0].at("filename"), "photo.jpg");

    // Omitting @eaDir from exclude_patterns scans @eaDir contents.
    const fs::path include_cfg = temp_dir / "without_eadir.json";
    {
        std::ofstream ofs(include_cfg);
        ofs << json{
            {"exclude_patterns",
             {".git", "build", "node_modules", "*.tmp", "cache"}}
        }.dump(2);
    }
    const fs::path output2 = temp_dir / "inventory2.json";
    const std::string cmd2 = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(include_cfg.string()) +
        " --output " + shell_quote(output2.string());
    ASSERT_EQ(std::system(cmd2.c_str()), 0);

    json manifest2;
    ASSERT_TRUE(filededup::read_json_manifest(output2, manifest2, &err)) << err;
    ASSERT_EQ(manifest2.at("files").size(), 2u);
    bool saw_meta = false;
    for (const auto& file : manifest2.at("files")) {
        if (file.at("filename") == "meta.bin") {
            saw_meta = true;
        }
    }
    EXPECT_TRUE(saw_meta);
}

TEST_F(FileDedupCliTest, ScannerRejectsRemovedPatternAndEadirFlags) {
    const fs::path root = temp_dir / "root";
    fs::create_directories(root);
    std::ofstream(root / "a.txt") << "a";

    const std::array<std::string, 5> commands = {
        "--exclude a.txt",
        "--include '*.txt'",
        "--include-eadir",
        "--ignore-eadir",
        "--hash"
    };
    for (const auto& flags : commands) {
        const fs::path output = temp_dir / "out.json";
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) +
            " --storage json " + flags +
            " --output " + shell_quote(output.string()) +
            " >/dev/null 2>&1";
        EXPECT_EQ(std::system(cmd.c_str()) >> 8, 2) << flags;
        EXPECT_FALSE(fs::exists(output)) << flags;
    }
}

TEST_F(FileDedupCliTest, ScannerExcludeRegexPrunesDirectory) {
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(root / "skip_me" / "deeper");
    fs::create_directories(root / "keep");
    {
        std::ofstream(root / "sibling.txt", std::ios::binary) << "sibling";
        std::ofstream(root / "skip_me" / "nested.txt", std::ios::binary) << "nested";
        std::ofstream(root / "skip_me" / "deeper" / "secret.txt", std::ios::binary) << "secret";
        std::ofstream(root / "keep" / "normal.txt", std::ios::binary) << "normal";
    }

    const fs::path cfg = temp_dir / "regex_exclude.json";
    {
        std::ofstream ofs(cfg);
        ofs << json{
            {"exclude_patterns", {"re:(^|/)skip_me(/|$)"}},
            {"include_patterns", json::array()}
        }.dump(2);
    }
    const fs::path output = temp_dir / "inventory.json";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --output " + shell_quote(output.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 2u);
    bool saw_sibling = false;
    bool saw_normal = false;
    for (const auto& file : manifest.at("files")) {
        const std::string name = file.at("filename");
        EXPECT_NE(name, "nested.txt");
        EXPECT_NE(name, "secret.txt");
        saw_sibling = saw_sibling || name == "sibling.txt";
        saw_normal = saw_normal || name == "normal.txt";
    }
    EXPECT_TRUE(saw_sibling);
    EXPECT_TRUE(saw_normal);
}

TEST_F(FileDedupCliTest, ScannerIncludeRegexDoesNotPruneDirectories) {
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(root / "keep" / "nested");
    {
        std::ofstream(root / "keep" / "abc.txt", std::ios::binary) << "abc";
        std::ofstream(root / "keep" / "photo.jpg", std::ios::binary) << "img";
        std::ofstream(root / "keep" / "nested" / "def.txt", std::ios::binary) << "def";
    }

    const fs::path cfg = temp_dir / "regex_include.json";
    {
        std::ofstream ofs(cfg);
        ofs << json{
            {"exclude_patterns", json::array()},
            {"include_patterns", {"ire:\\.txt$"}}
        }.dump(2);
    }
    const fs::path output = temp_dir / "inventory.json";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --output " + shell_quote(output.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 2u);
    bool saw_abc = false;
    bool saw_def = false;
    for (const auto& file : manifest.at("files")) {
        const std::string name = file.at("filename");
        EXPECT_NE(name, "photo.jpg");
        saw_abc = saw_abc || name == "abc.txt";
        saw_def = saw_def || name == "def.txt";
    }
    EXPECT_TRUE(saw_abc);
    EXPECT_TRUE(saw_def);
}

TEST_F(FileDedupCliTest, ScannerInvalidPatternsExitTwoBeforeInventory) {
    const fs::path root = temp_dir / "root";
    fs::create_directories(root);
    std::ofstream(root / "a.txt") << "a";

    struct Case {
        const char* field;
        const char* pattern;
    };
    const std::array<Case, 2> cases = {{
        {"exclude_patterns", "re:[unterminated"},
        {"include_patterns", "re:"},
    }};
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const fs::path cfg = temp_dir / ("invalid_" + std::to_string(index) + ".json");
        {
            std::ofstream ofs(cfg);
            ofs << json{{cases[index].field, {cases[index].pattern}}}.dump(2);
        }
        const fs::path output = temp_dir / ("out_" + std::to_string(index) + ".json");
        const fs::path stderr_path = temp_dir / ("err_" + std::to_string(index) + ".txt");
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) +
            " --storage json --config " + shell_quote(cfg.string()) +
            " --output " + shell_quote(output.string()) +
            " 2> " + shell_quote(stderr_path.string());
        ASSERT_EQ(std::system(cmd.c_str()) >> 8, 2);
        EXPECT_FALSE(fs::exists(output));
        std::ifstream err_file(stderr_path);
        const std::string err_text((std::istreambuf_iterator<char>(err_file)), {});
        EXPECT_NE(err_text.find(cases[index].pattern), std::string::npos) << err_text;
        EXPECT_NE(err_text.find(cases[index].field), std::string::npos) << err_text;
    }
}

TEST_F(FileDedupCliTest, ScannerAutoLoadsHomeConfigAndPositionalRootsOverrideIt) {
    const fs::path home = temp_dir / "home";
    const fs::path cwd = temp_dir / "auto_cwd";
    const fs::path root = temp_dir / "scan_root";
    const fs::path other_root = temp_dir / "other_root";
    const fs::path user_cfg = home / ".config" / "filededup" / "settings.json";
    fs::create_directories(user_cfg.parent_path());
    fs::create_directories(cwd / "config");
    fs::create_directories(root);
    fs::create_directories(other_root);
    {
        std::ofstream(root / "auto_skip.txt", std::ios::binary) << "skip";
        std::ofstream(root / "keep.txt", std::ios::binary) << "keep";
        std::ofstream(other_root / "other.txt", std::ios::binary) << "other";
    }
    {
        std::ofstream ofs(user_cfg);
        ofs << json{
            {"roots", {other_root.string()}},
            {"exclude_patterns", {"auto_skip.txt"}},
            {"include_patterns", json::array()}
        }.dump(2);
    }
    // The process CWD is not searched; a malformed CWD config must be ignored.
    {
        std::ofstream ofs(cwd / "config" / "settings.json");
        ofs << "{ this is not valid json";
    }

    const fs::path output = temp_dir / "inventory.json";
    const fs::path log_file = temp_dir / "scan.log";
    const std::string cmd = "cd " + shell_quote(cwd.string()) + " && env HOME=" +
        shell_quote(home.string()) + " " + shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(root.string()) +
        " --storage json --output " + shell_quote(output.string()) +
        " 2> " + shell_quote(log_file.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 1u);
    EXPECT_EQ(manifest.at("files")[0].at("filename"), "keep.txt");

    std::ifstream log_stream(log_file);
    const std::string log_text((std::istreambuf_iterator<char>(log_stream)), {});
    EXPECT_NE(log_text.find("config=" + user_cfg.string()), std::string::npos);
    EXPECT_NE(log_text.find("exclude_patterns=1"), std::string::npos);
    EXPECT_NE(log_text.find("include_patterns=0"), std::string::npos);
}

TEST_F(FileDedupCliTest, ScannerMalformedHomeConfigExitsTwoWithoutFallback) {
    const fs::path home = temp_dir / "malformed_home";
    const fs::path root = temp_dir / "scan_root";
    const fs::path user_cfg = home / ".config" / "filededup" / "settings.json";
    fs::create_directories(user_cfg.parent_path());
    fs::create_directories(root);
    std::ofstream(root / "keep.txt", std::ios::binary) << "keep";

    const std::array<std::string, 2> bad_contents = {
        "{ this is not valid json",
        R"({"threads": "many"})"
    };
    for (std::size_t index = 0; index < bad_contents.size(); ++index) {
        {
            std::ofstream ofs(user_cfg);
            ofs << bad_contents[index];
        }
        const fs::path output =
            temp_dir / ("inventory_" + std::to_string(index) + ".json");
        const fs::path stderr_path =
            temp_dir / ("stderr_" + std::to_string(index) + ".txt");
        const std::string cmd = "env HOME=" + shell_quote(home.string()) + " " +
            shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root.string()) +
            " --storage json --output " + shell_quote(output.string()) +
            " 2> " + shell_quote(stderr_path.string());
        ASSERT_EQ(std::system(cmd.c_str()) >> 8, 2);
        EXPECT_FALSE(fs::exists(output));
        std::ifstream err_file(stderr_path);
        const std::string err_text((std::istreambuf_iterator<char>(err_file)), {});
        EXPECT_NE(err_text.find(user_cfg.string()), std::string::npos) << err_text;
    }
}

TEST_F(FileDedupCliTest, ScannerDanglingHomeConfigSymlinkExitsTwo) {
    const fs::path home = temp_dir / "dangling_home";
    const fs::path root = temp_dir / "scan_root";
    const fs::path user_cfg = home / ".config" / "filededup" / "settings.json";
    fs::create_directories(user_cfg.parent_path());
    fs::create_directories(root);
    std::ofstream(root / "keep.txt", std::ios::binary) << "keep";
    std::error_code link_ec;
    fs::create_symlink("no_such_target.json", user_cfg, link_ec);
    if (link_ec) {
        GTEST_SKIP() << "Symbolic links are unavailable: " << link_ec.message();
    }

    const fs::path output = temp_dir / "dangling_inventory.json";
    const std::string cmd = "env HOME=" + shell_quote(home.string()) + " " +
        shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root.string()) +
        " --storage json --output " + shell_quote(output.string()) +
        " >/dev/null 2>&1";
    EXPECT_EQ(std::system(cmd.c_str()) >> 8, 2);
    EXPECT_FALSE(fs::exists(output));
}

TEST_F(FileDedupCliTest, ScannerResolvesInstalledSettingsFromRelocatedPrefix) {
    if (!fs::exists("/proc/self/exe")) {
        GTEST_SKIP() << "/proc/self/exe is unavailable for executable-relative resolution";
    }
    // Simulate `cmake --install <dir> --prefix <prefix>`: the binary and its
    // settings live under a prefix that differs from the configure-time
    // prefix baked into the binary.
    const fs::path prefix = temp_dir / "relocated_prefix";
    const fs::path bin_dir = prefix / "bin";
    const fs::path installed_cfg = prefix / "etc" / "filededup" / "settings.json";
    const fs::path home = temp_dir / "relocated_home";
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(bin_dir);
    fs::create_directories(installed_cfg.parent_path());
    fs::create_directories(home);
    fs::create_directories(root);
    {
        std::ofstream(root / "relocated_skip.txt", std::ios::binary) << "skip";
        std::ofstream(root / "keep.txt", std::ios::binary) << "keep";
    }
    {
        std::ofstream ofs(installed_cfg);
        ofs << json{
            {"exclude_patterns", {"relocated_skip.txt"}},
            {"include_patterns", json::array()}
        }.dump(2);
    }
    const fs::path relocated_exe = bin_dir / "filededup";
    std::error_code copy_ec;
    fs::copy_file(FILEDEDUP_EXECUTABLE, relocated_exe, copy_ec);
    ASSERT_FALSE(copy_ec) << copy_ec.message();
    fs::permissions(relocated_exe,
                    fs::perms::owner_read | fs::perms::owner_write |
                        fs::perms::owner_exec | fs::perms::group_read |
                        fs::perms::group_exec | fs::perms::others_read |
                        fs::perms::others_exec,
                    copy_ec);
    ASSERT_FALSE(copy_ec) << copy_ec.message();

    const fs::path output = temp_dir / "relocated_inventory.json";
    const fs::path log_file = temp_dir / "relocated_scan.log";
    const std::string cmd = "env HOME=" + shell_quote(home.string()) + " " +
        shell_quote(relocated_exe.string()) + " " + shell_quote(root.string()) +
        " --storage json --output " + shell_quote(output.string()) +
        " 2> " + shell_quote(log_file.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 1u);
    EXPECT_EQ(manifest.at("files")[0].at("filename"), "keep.txt");

    std::ifstream log_stream(log_file);
    const std::string log_text((std::istreambuf_iterator<char>(log_stream)), {});
    EXPECT_NE(log_text.find("config=" + installed_cfg.string()), std::string::npos);
}

TEST_F(FileDedupCliTest, DuplicateEvaluatorResolvesInstalledConfigFromRelocatedPrefix) {
#ifdef DUPLICATE_EVALUATOR_EXECUTABLE
    if (!fs::exists("/proc/self/exe")) {
        GTEST_SKIP() << "/proc/self/exe is unavailable for executable-relative resolution";
    }
    const fs::path prefix = temp_dir / "evaluator_prefix";
    const fs::path bin_dir = prefix / "bin";
    const fs::path installed_cfg = prefix / "etc" / "filededup" / "scoring_rules.json";
    const fs::path work = temp_dir / "evaluator_work";
    fs::create_directories(bin_dir);
    fs::create_directories(installed_cfg.parent_path());
    fs::create_directories(work);
    {
        // Only information_richness counts: scores equal the size ratios
        // (100 and 50), unlike the built-in/host defaults.
        std::ofstream ofs(installed_cfg);
        ofs << json{{"weights", {
            {"metadata_completeness", 0.0}, {"original_date", 0.0},
            {"resolution", 0.0}, {"format_quality", 0.0},
            {"information_richness", 1.0}, {"filesystem_timestamp", 0.0},
            {"filename_quality", 0.0}}}}.dump(2);
    }
    const fs::path relocated_exe = bin_dir / "duplicate_evaluator";
    std::error_code copy_ec;
    fs::copy_file(DUPLICATE_EVALUATOR_EXECUTABLE, relocated_exe, copy_ec);
    ASSERT_FALSE(copy_ec) << copy_ec.message();
    fs::permissions(relocated_exe,
                    fs::perms::owner_read | fs::perms::owner_write |
                        fs::perms::owner_exec | fs::perms::group_read |
                        fs::perms::group_exec | fs::perms::others_read |
                        fs::perms::others_exec,
                    copy_ec);
    ASSERT_FALSE(copy_ec) << copy_ec.message();

    const fs::path inv = work / "inv.json";
    const fs::path grps = work / "grps.json";
    const fs::path recs = work / "recs.json";
    {
        std::ofstream(inv) << json{{"files", json::array({
            {{"file_id", "file_000001"}, {"path", "/photos/big.jpg"}, {"size_bytes", 100}},
            {{"file_id", "file_000002"}, {"path", "/photos/small.jpg"}, {"size_bytes", 50}}
        })}}.dump(2);
        std::ofstream(grps) << json{{"duplicate_groups", json::array({
            {{"group_id", "g1"}, {"detection_type", "exact"},
             {"files", {"file_000001", "file_000002"}}}
        })}}.dump(2);
    }
    // No ./config/scoring_rules.json in the working directory and no
    // --config: the relocated installed rules must be picked up.
    const std::string cmd = "cd " + shell_quote(work.string()) + " && " +
        shell_quote(relocated_exe.string()) +
        " --storage json --groups " + shell_quote(grps.string()) +
        " --inventory " + shell_quote(inv.string()) +
        " --metadata " + shell_quote((work / "missing_meta.json").string()) +
        " --output " + shell_quote(recs.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json out;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(recs, out, &err)) << err;
    ASSERT_EQ(out.at("recommendations").size(), 1u);
    const auto& scores = out.at("recommendations")[0].at("scores");
    EXPECT_EQ(scores.at("file_000001"), 100);
    EXPECT_EQ(scores.at("file_000002"), 50);
#endif
}

TEST_F(FileDedupCliTest, ScannerSkipsExplicitRootExcludedByComponentOnly) {
    const fs::path photos = temp_dir / "photos";
    fs::create_directories(photos / "@eaDir" / "sub");
    {
        std::ofstream(photos / "keep.jpg", std::ios::binary) << "keep";
        std::ofstream(photos / "@eaDir" / "sub" / "thumb.bin", std::ios::binary) << "thumb";
    }

    const fs::path eadir_cfg = temp_dir / "eadir_root.json";
    {
        std::ofstream ofs(eadir_cfg);
        ofs << json{{"exclude_patterns", {"@eaDir"}}}.dump(2);
    }
    const fs::path output = temp_dir / "excluded_root.json";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote((photos / "@eaDir" / "sub").string()) +
        " --storage json --config " + shell_quote(eadir_cfg.string()) +
        " --output " + shell_quote(output.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    EXPECT_TRUE(manifest.at("files").empty());

    // A regex that matches across the absolute root string must not match components.
    const fs::path absolute_cfg = temp_dir / "absolute_root.json";
    const std::string cross_component_pattern =
        "re:" + temp_dir.filename().string() + "/photos$";
    {
        std::ofstream ofs(absolute_cfg);
        ofs << json{{"exclude_patterns", {cross_component_pattern}}}.dump(2);
    }
    const fs::path output2 = temp_dir / "absolute_root_inventory.json";
    const std::string cmd2 = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(photos.string()) +
        " --storage json --config " + shell_quote(absolute_cfg.string()) +
        " --output " + shell_quote(output2.string());
    ASSERT_EQ(std::system(cmd2.c_str()), 0);

    json manifest2;
    ASSERT_TRUE(filededup::read_json_manifest(output2, manifest2, &err)) << err;
    ASSERT_EQ(manifest2.at("files").size(), 2u);
    bool saw_keep = false;
    for (const auto& file : manifest2.at("files")) {
        if (file.at("filename") == "keep.jpg") {
            saw_keep = true;
        }
    }
    EXPECT_TRUE(saw_keep);

    // Non-filename components ("", ".", "/") must never match: a trailing
    // slash, a leading "./", and the filesystem root are not path names.
    const auto scan_with_pattern = [&](const std::string& root_arg,
                                       const std::string& pattern,
                                       const char* cfg_name,
                                       const char* out_name,
                                       const fs::path& cwd) {
        const fs::path cfg = temp_dir / cfg_name;
        {
            std::ofstream ofs(cfg);
            ofs << json{{"exclude_patterns", {pattern}}}.dump(2);
        }
        const fs::path out = temp_dir / out_name;
        const std::string cmd = "cd " + shell_quote(cwd.string()) + " && " +
            shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root_arg) +
            " --storage json --config " + shell_quote(cfg.string()) +
            " --output " + shell_quote(out.string());
        EXPECT_EQ(std::system(cmd.c_str()), 0);
        json manifest;
        EXPECT_TRUE(filededup::read_json_manifest(out, manifest, &err)) << err;
        bool found_keep = false;
        for (const auto& file : manifest.at("files")) {
            found_keep = found_keep || file.at("filename") == "keep.jpg";
        }
        return found_keep;
    };

    EXPECT_TRUE(scan_with_pattern(photos.string() + "/", "re:^$", "empty_comp.json",
                                  "empty_comp_out.json", temp_dir));
    EXPECT_TRUE(scan_with_pattern(photos.string(), "/", "slash_comp.json",
                                  "slash_comp_out.json", temp_dir));
    EXPECT_TRUE(scan_with_pattern("./photos", ".", "dot_comp.json",
                                  "dot_comp_out.json", temp_dir));
}

TEST_F(FileDedupCliTest, ScannerLegacyIgnoreEadirLogsWarningAndDoesNotProtectEadir) {
    const fs::path root = temp_dir / "scan_root";
    fs::create_directories(root / "@eaDir");
    {
        std::ofstream(root / "photo.jpg", std::ios::binary) << "img";
        std::ofstream(root / "@eaDir" / "meta.bin", std::ios::binary) << "meta";
    }
    const fs::path cfg = temp_dir / "legacy.json";
    {
        std::ofstream ofs(cfg);
        ofs << json{
            {"ignore_eadir", true},
            {"exclude_patterns", json::array()}
        }.dump(2);
    }
    const fs::path output = temp_dir / "inventory.json";
    const fs::path log_file = temp_dir / "scan.log";
    const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --output " + shell_quote(output.string()) +
        " 2> " + shell_quote(log_file.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(output, manifest, &err)) << err;
    ASSERT_EQ(manifest.at("files").size(), 2u);

    std::ifstream log_stream(log_file);
    const std::string log_text((std::istreambuf_iterator<char>(log_stream)), {});
    EXPECT_NE(log_text.find("\"level\":\"WARN\",\"logger\":\"filededup.scanner\""), std::string::npos);
    EXPECT_NE(log_text.find("ignore_eadir"), std::string::npos);
}

TEST_F(FileDedupCliTest, NetworkAwareHashWorkPartitionsAndSerializesNetworkItems) {
    const auto work = filededup::partition_hash_work(8, [](std::size_t idx) {
        return idx % 2 != 0;
    });
    EXPECT_EQ(work.local_indices, (std::vector<std::size_t>{0, 2, 4, 6}));
    EXPECT_EQ(work.network_indices, (std::vector<std::size_t>{1, 3, 5, 7}));

    std::array<int, 8> visits{};
    std::atomic<int> local_active{0};
    std::atomic<int> network_active{0};
    std::atomic<int> local_peak{0};
    std::atomic<int> network_peak{0};
    const auto update_peak = [](std::atomic<int>& peak, int value) {
        int previous = peak.load();
        while (previous < value && !peak.compare_exchange_weak(previous, value)) {
        }
    };

    filededup::parallel_for_hash_work(work, 4, [&](std::size_t idx) {
        ++visits[idx];  // Each original index is scheduled exactly once.
        auto& active = idx % 2 != 0 ? network_active : local_active;
        auto& peak = idx % 2 != 0 ? network_peak : local_peak;
        update_peak(peak, active.fetch_add(1) + 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        active.fetch_sub(1);
    });

    for (const int count : visits) {
        EXPECT_EQ(count, 1);
    }
    EXPECT_GE(local_peak.load(), 1);
    EXPECT_LE(local_peak.load(), 4);
    EXPECT_EQ(network_peak.load(), 1);
}

TEST_F(FileDedupCliTest, ScannerReportsNetworkAndLocalHashConcurrency) {
    const fs::path root = temp_dir / "root";
    const fs::path cfg = temp_dir / "settings.json";
    fs::create_directories(root);
    std::ofstream(root / "a.txt") << "a";
    std::ofstream(root / "b.txt") << "b";
    std::ofstream(cfg) << "{}";

    const auto run_scan = [&](const std::string& mode) {
        const fs::path output = temp_dir / ("inventory_" + mode + ".json");
        const fs::path log = temp_dir / ("scan_" + mode + ".log");
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) +
            " --config " + shell_quote(cfg.string()) +
            " --storage json --network-fs " + mode +
            " --threads 4 --output " + shell_quote(output.string()) +
            " 2> " + shell_quote(log.string());
        EXPECT_EQ(std::system(cmd.c_str()), 0);

        std::ifstream log_stream(log);
        return std::string((std::istreambuf_iterator<char>(log_stream)), {});
    };

    EXPECT_NE(run_scan("on").find(
                  "total=2 local=0 local_threads=0 network=2 network_threads=1"),
              std::string::npos);
    EXPECT_NE(run_scan("off").find(
                  "total=2 local=2 local_threads=4 network=0 network_threads=0"),
              std::string::npos);
}

TEST_F(FileDedupCliTest, ScannerHashesByDefaultAndNoHashDisables) {
    const fs::path root = temp_dir / "root";
    const fs::path cfg = temp_dir / "settings.json";
    fs::create_directories(root);
    std::ofstream(root / "a.txt", std::ios::binary) << "abc";
    std::ofstream(root / "b.txt", std::ios::binary) << "def";
    std::ofstream(cfg) << "{}";

    const auto scan = [&](const fs::path& output, const std::string& extra_flags) {
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) +
            " --storage json --config " + shell_quote(cfg.string()) +
            extra_flags + " --output " + shell_quote(output.string());
        return std::system(cmd.c_str());
    };

    const fs::path default_output = temp_dir / "default_inventory.json";
    ASSERT_EQ(scan(default_output, ""), 0);
    json default_manifest;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(default_output, default_manifest, &err)) << err;
    ASSERT_EQ(default_manifest.at("files").size(), 2u);
    bool saw_a = false;
    bool saw_b = false;
    for (const auto& file : default_manifest.at("files")) {
        ASSERT_TRUE(file.at("sha256").is_string()) << file.at("filename");
        EXPECT_EQ(file.at("sha256").get<std::string>().size(), 64u);
        if (file.at("filename") == "a.txt") {
            saw_a = true;
            EXPECT_EQ(file.at("sha256"),
                      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        } else if (file.at("filename") == "b.txt") {
            saw_b = true;
        }
    }
    EXPECT_TRUE(saw_a);
    EXPECT_TRUE(saw_b);

    const fs::path no_hash_output = temp_dir / "nohash_inventory.json";
    ASSERT_EQ(scan(no_hash_output, " --no-hash"), 0);
    json no_hash_manifest;
    ASSERT_TRUE(filededup::read_json_manifest(no_hash_output, no_hash_manifest, &err)) << err;
    ASSERT_EQ(no_hash_manifest.at("files").size(), 2u);
    for (const auto& file : no_hash_manifest.at("files")) {
        EXPECT_TRUE(file.at("sha256").is_null()) << file.at("filename");
    }
}

TEST_F(FileDedupCliTest, ScannerAutoThreadsDefaultAndExplicitOverride) {
    const fs::path root = temp_dir / "root";
    const fs::path cfg = temp_dir / "settings.json";
    fs::create_directories(root);
    std::ofstream(root / "a.txt", std::ios::binary) << "abc";
    std::ofstream(cfg) << "{}";

    const unsigned hw = std::thread::hardware_concurrency();
    const std::size_t expected_threads =
        static_cast<std::size_t>(hw == 0 ? 1u : (hw > 1 ? hw - 1 : 1u));
    const std::string expected_text = std::to_string(expected_threads);

    const fs::path auto_output = temp_dir / "auto_inventory.json";
    const fs::path auto_log = temp_dir / "auto.log";
    const std::string auto_cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --output " + shell_quote(auto_output.string()) +
        " 2> " + shell_quote(auto_log.string());
    ASSERT_EQ(std::system(auto_cmd.c_str()), 0);

    std::ifstream auto_stream(auto_log);
    const std::string auto_text((std::istreambuf_iterator<char>(auto_stream)), {});
    EXPECT_NE(auto_text.find("hash=true threads=" + expected_text +
                             " threads_requested=0 network_fs="),
              std::string::npos) << auto_text;
    EXPECT_NE(auto_text.find("Computing SHA-256 hashes: total=1 local=1 local_threads=" +
                             expected_text),
              std::string::npos) << auto_text;

    const fs::path explicit_output = temp_dir / "explicit_inventory.json";
    const fs::path explicit_log = temp_dir / "explicit.log";
    const std::string explicit_cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --threads 4 --output " + shell_quote(explicit_output.string()) +
        " 2> " + shell_quote(explicit_log.string());
    ASSERT_EQ(std::system(explicit_cmd.c_str()), 0);

    std::ifstream explicit_stream(explicit_log);
    const std::string explicit_text((std::istreambuf_iterator<char>(explicit_stream)), {});
    EXPECT_NE(explicit_text.find("hash=true threads=4 network_fs="), std::string::npos)
        << explicit_text;
    EXPECT_EQ(explicit_text.find("threads_requested="), std::string::npos);
    EXPECT_NE(explicit_text.find("Computing SHA-256 hashes: total=1 local=1 local_threads=4"),
              std::string::npos) << explicit_text;

    const fs::path rejected_output = temp_dir / "rejected_inventory.json";
    const std::string rejected_cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) +
        " --storage json --config " + shell_quote(cfg.string()) +
        " --threads 0 --output " + shell_quote(rejected_output.string()) +
        " >/dev/null 2>&1";
    EXPECT_EQ(std::system(rejected_cmd.c_str()) >> 8, 2);
    EXPECT_FALSE(fs::exists(rejected_output));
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
    const fs::path cfg = temp_dir / "settings.json";
    fs::create_directories(root);
    std::ofstream(cfg) << "{}";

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

    // Initial scan (default LMDB mode, hashing on by default).
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(cfg.string())).c_str()), 0);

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

    // Second scan with --no-hash: unchanged & moved stay Done; modified resets to Pending & clears hash.
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(cfg.string()) + " --no-hash").c_str()), 0);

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

TEST_F(FileDedupCliTest, LmdbScannerNetworkFsModeDisablesDevInodeRenameMatching) {
    const fs::path root = temp_dir / "archive";
    const fs::path db = temp_dir / "catalog.lmdb";
    const fs::path cfg = temp_dir / "settings.json";
    fs::create_directories(root);
    std::ofstream(cfg) << "{}";

    const fs::path f_old = root / "old.txt";
    const fs::path f_new = root / "new.txt";
    {
        std::ofstream(f_old, std::ios::binary) << "hello";
    }

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(cfg.string())).c_str()), 0);

    // Rename preserves device_id/inode, so a default scan would match it as "moved".
    fs::rename(f_old, f_new);

    // In network-FS mode the (device_id, inode) rename heuristic is disabled, so the
    // renamed path is treated as a new file instead of being matched to the old record.
    const fs::path out = temp_dir / "scan.out";
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(cfg.string()) + " --network-fs on > " +
                           shell_quote(out.string()) + " 2>&1").c_str()), 0);

    std::ifstream ofs(out);
    const std::string text((std::istreambuf_iterator<char>(ofs)), {});
    EXPECT_NE(text.find("moved=0"), std::string::npos);
    EXPECT_NE(text.find("added=1"), std::string::npos);
}

TEST_F(FileDedupCliTest, LmdbScannerLimitsNetworkHashWorkers) {
    const fs::path root = temp_dir / "archive";
    const fs::path db = temp_dir / "catalog.lmdb";
    const fs::path cfg = temp_dir / "settings.json";
    const fs::path log = temp_dir / "scan.log";
    fs::create_directories(root);
    std::ofstream(root / "a.txt") << "a";
    std::ofstream(root / "b.txt") << "b";
    std::ofstream(cfg) << "{}";

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " + shell_quote(db.string()) +
                           " --config " + shell_quote(cfg.string()) +
                           " --network-fs on --threads 4 2> " +
                           shell_quote(log.string())).c_str()), 0);

    std::ifstream log_stream(log);
    const std::string log_text((std::istreambuf_iterator<char>(log_stream)), {});
    EXPECT_NE(log_text.find(
                  "total=2 local=0 local_threads=0 network=2 network_threads=1"),
              std::string::npos);

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    ASSERT_EQ(store.count_files(), 2u);
    for (const char* name : {"a.txt", "b.txt"}) {
        const auto record = store.find_file_by_path((root / name).string());
        ASSERT_TRUE(record.has_value()) << name;
        EXPECT_TRUE(record->has_full_sha256) << name;
    }
}

TEST_F(FileDedupCliTest, Sha256FileFullSupportsCustomReadBufferSize) {
    const fs::path f = temp_dir / "payload.bin";
    const std::string content = "The quick brown fox jumps over the lazy dog";
    {
        std::ofstream ofs(f, std::ios::binary);
        ofs << content;
    }

    std::string err;
    auto ref = filededup::sha256_file_full(f, &err);
    ASSERT_TRUE(ref.has_value()) << err;

    // A tiny buffer forces many read iterations and must still hash identically.
    auto tiny = filededup::sha256_file_full(f, 1, &err);
    ASSERT_TRUE(tiny.has_value()) << err;
    EXPECT_EQ(*tiny, *ref);

    // A large network-style buffer also matches.
    auto big = filededup::sha256_file_full(f, 1u << 20, &err);
    ASSERT_TRUE(big.has_value()) << err;
    EXPECT_EQ(*big, *ref);
}

TEST_F(FileDedupCliTest, ScannerAcceptsNetworkFsFlagsAndRejectsInvalidValues) {
    const fs::path root = temp_dir / "root";
    fs::create_directories(root);
    std::ofstream(root / "a.txt") << "a";

    // Valid modes all scan successfully in JSON mode.
    for (const char* mode : {"auto", "on", "off"}) {
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) + " --storage json --network-fs " + mode +
            " --output " + shell_quote((temp_dir / ("netfs_" + std::string(mode) + ".json")).string()) +
            " >/dev/null 2>&1";
        EXPECT_EQ(std::system(cmd.c_str()), 0) << "mode=" << mode;
    }

    // Valid stat-sync modes.
    for (const char* mode : {"default", "dont-sync", "force-sync"}) {
        const std::string cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
            " " + shell_quote(root.string()) + " --storage json --stat-sync " + mode +
            " --output " + shell_quote((temp_dir / ("sync_" + std::string(mode) + ".json")).string()) +
            " >/dev/null 2>&1";
        EXPECT_EQ(std::system(cmd.c_str()), 0) << "stat-sync=" << mode;
    }

    // Unknown network-fs mode is a usage error.
    const std::string bad_nf = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) + " --storage json --network-fs sometimes" +
        " --output " + shell_quote((temp_dir / "bad.json").string()) + " >/dev/null 2>&1";
    EXPECT_EQ(std::system(bad_nf.c_str()) >> 8, 2);

    // Unknown stat-sync mode is a usage error.
    const std::string bad_sync = shell_quote(FILEDEDUP_EXECUTABLE) +
        " " + shell_quote(root.string()) + " --storage json --stat-sync always" +
        " --output " + shell_quote((temp_dir / "bad2.json").string()) + " >/dev/null 2>&1";
    EXPECT_EQ(std::system(bad_sync.c_str()) >> 8, 2);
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
                           shell_quote(db.string()) + " --no-hash").c_str()), 0);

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

TEST_F(FileDedupCliTest, M3ToolsFailClearlyWhenCatalogMissingWithoutCreatingIt) {
    const fs::path missing_db = temp_dir / "missing_m3.lmdb";
    const fs::path py_script = fs::path(FILEDEDUP_SOURCE_DIR) / "tools" / "display_metadata.py";

    for (const char* exe : {
             DUPLICATE_EVALUATOR_EXECUTABLE,
             FILE_ORGANIZER_EXECUTABLE,
             FILE_RENAMER_EXECUTABLE,
             REPORTER_EXECUTABLE}) {
        const std::string cmd = shell_quote(exe) + " --db " + shell_quote(missing_db.string()) +
                                " >/dev/null 2>&1";
        EXPECT_NE(std::system(cmd.c_str()), 0) << exe;
        EXPECT_FALSE(fs::exists(missing_db)) << exe;
    }

    const std::string py_cmd = "python3 " + shell_quote(py_script.string()) +
                               " --db " + shell_quote(missing_db.string()) +
                               " >/dev/null 2>&1";
    EXPECT_NE(std::system(py_cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing_db));
}

TEST_F(FileDedupCliTest, M3EndToEndDefaultLmdbWorkflowAndDisplayMetadata) {
    const fs::path root = temp_dir / "archive_m3";
    const fs::path review_root = temp_dir / "File_Review";
    const fs::path db = temp_dir / "workflow.lmdb";
    const fs::path suggestions = temp_dir / "rename_suggestions.json";
    const fs::path report_out = temp_dir / "report.txt";
    const fs::path disp_out = temp_dir / "display.txt";
    const fs::path py_script = fs::path(FILEDEDUP_SOURCE_DIR) / "tools" / "display_metadata.py";

    fs::create_directories(root);
    const fs::path f_dup1 = root / "IMG_0001.JPG";
    const fs::path f_dup2 = root / "IMG_0002.JPG";
    const fs::path f_zero = root / "empty.txt";
    const fs::path f_nodate = root / "note.txt";
    {
        std::ofstream(f_dup1, std::ios::binary) << "identical-photo-bytes";
        std::ofstream(f_dup2, std::ios::binary) << "identical-photo-bytes";
        std::ofstream(f_zero, std::ios::binary) << "";
        std::ofstream(f_nodate, std::ios::binary) << "some text";
    }

    // 1. Explicit init -> scanner -> metadata_extractor
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(METADATA_EXTRACTOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string())).c_str()), 0);

    // Seed an embedded capture date on IMG_0001 and IMG_0002 so renamer renames the kept photo
    // while leaving note.txt as a missing-date suggestion.
    {
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db));
        for (const auto& p : {f_dup1, f_dup2}) {
            auto frec = store.find_file_by_path(p.string());
            ASSERT_TRUE(frec.has_value());
            filededup::CatalogMediaMetadata m;
            m.file_id = frec->file_id;
            m.width = 4000;
            m.height = 3000;
            m.date_time_original = "2024:05:17 14:32:45";
            m.camera_make = "Canon";
            m.non_null_field_count = 4;
            m.total_field_count = 15;
            ASSERT_TRUE(store.put_metadata(m));
        }
    }

    // 2. duplicate_detector (exact-only for speed) -> duplicate_evaluator
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --exact-only").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_EVALUATOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote((fs::path(FILEDEDUP_SOURCE_DIR) / "config/scoring_rules.json").string())).c_str()), 0);

    // 3. file_organizer dry-run (must not move files) -> live move
    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --review-root " +
                           shell_quote(review_root.string()) + " --dry-run").c_str()), 0);
    EXPECT_TRUE(fs::exists(f_dup1));
    EXPECT_TRUE(fs::exists(f_dup2));
    EXPECT_TRUE(fs::exists(f_zero));

    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --review-root " +
                           shell_quote(review_root.string())).c_str()), 0);
    EXPECT_FALSE(fs::exists(f_zero));
    EXPECT_TRUE(fs::exists(review_root / "zero_size" / "empty.txt"));
    const int remaining_dups = (fs::exists(f_dup1) ? 1 : 0) + (fs::exists(f_dup2) ? 1 : 0);
    EXPECT_EQ(remaining_dups, 1);

    // 4. file_renamer (default embedded date + missing-date suggestions)
    ASSERT_EQ(std::system((shell_quote(FILE_RENAMER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --suggestions " +
                           shell_quote(suggestions.string())).c_str()), 0);
    ASSERT_TRUE(fs::exists(suggestions));
    {
        json sman;
        ASSERT_TRUE(filededup::read_json_manifest(suggestions, sman));
        ASSERT_GE(sman.at("suggestions").size(), 1u);
    }

    // 5. reporter
    ASSERT_EQ(std::system((shell_quote(REPORTER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " > " +
                           shell_quote(report_out.string())).c_str()), 0);
    {
        std::ifstream rfs(report_out);
        const std::string text((std::istreambuf_iterator<char>(rfs)), {});
        EXPECT_NE(text.find("FILE MANAGEMENT SUMMARY"), std::string::npos);
        EXPECT_NE(text.find("Total files scanned:          4"), std::string::npos);
        EXPECT_NE(text.find("Exact duplicate groups:       1"), std::string::npos);
        EXPECT_NE(text.find("Zero-byte files:              1"), std::string::npos);
        EXPECT_NE(text.find("Files moved to review:        2"), std::string::npos);
        EXPECT_NE(text.find("Files renamed:                2"), std::string::npos);
    }

    // 6. display_metadata.py (default LMDB mode with pagination)
    ASSERT_EQ(std::system(("python3 " + shell_quote(py_script.string()) +
                           " --db " + shell_quote(db.string()) +
                           " --offset 1 --limit 2 > " +
                           shell_quote(disp_out.string())).c_str()), 0);
    {
        std::ifstream dfs(disp_out);
        const std::string text((std::istreambuf_iterator<char>(dfs)), {});
        EXPECT_NE(text.find("file_id"), std::string::npos);
        EXPECT_NE(text.find("meta_state"), std::string::npos);
    }

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(FileDedupCliTest, OrganizerLogLevelAndStderrFlags) {
    const fs::path db = temp_dir / "organizer_log.lmdb";
    const fs::path empty_file = temp_dir / "empty.txt";
    {
        std::ofstream ofs(empty_file);
        ASSERT_TRUE(ofs.good());
    }
    ASSERT_TRUE(fs::exists(empty_file));
    {
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db, cat_cfg));
        filededup::CatalogFileRecord rec;
        rec.path = empty_file.string();
        rec.size_bytes = 0;
        rec.category = filededup::FileCategory::Other;
        ASSERT_TRUE(store.upsert_file(rec).has_value());
        store.close();
    }

    const fs::path log_file = temp_dir / "logs" / "organizer.log";
    fs::create_directories(log_file.parent_path());
    const fs::path stdout_file = temp_dir / "organizer_stdout.txt";
    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --review-root " +
                           shell_quote((temp_dir / "review").string()) +
                           " --dry-run --log-level debug 2> " +
                           shell_quote(log_file.string()) + " > " +
                           shell_quote(stdout_file.string()))
                              .c_str()),
              0);
    EXPECT_TRUE(fs::exists(empty_file));  // dry-run moved nothing

    ASSERT_TRUE(fs::exists(log_file));
    {
        std::ifstream lfs(log_file);
        const std::string text((std::istreambuf_iterator<char>(lfs)), {});
        EXPECT_NE(text.find("\"logger\":\"file_organizer.organizer\""), std::string::npos);
        EXPECT_NE(text.find("Starting organize"), std::string::npos);
        EXPECT_NE(text.find("Organize targets: duplicates=0 zero_byte=1"), std::string::npos);
        EXPECT_NE(text.find("planned: " + empty_file.string()), std::string::npos);
        EXPECT_NE(text.find("Operations: 1 (dry_run=1, planned=1, completed=0"), std::string::npos);
    }
    {
        std::ifstream ofs(stdout_file);
        const std::string text((std::istreambuf_iterator<char>(ofs)), {});
        EXPECT_NE(text.find("Operations: 1 (dry_run=1, planned=1, completed=0"), std::string::npos);
    }

    // Catalog-open failures are logged to the file as well.
    const fs::path missing_log = temp_dir / "missing.log";
    const fs::path missing_db = temp_dir / "missing.lmdb";
    EXPECT_NE(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(missing_db.string()) + " 2> " +
                           shell_quote(missing_log.string()) + " >/dev/null")
                              .c_str()),
              0);
    ASSERT_TRUE(fs::exists(missing_log));
    {
        std::ifstream lfs(missing_log);
        const std::string text((std::istreambuf_iterator<char>(lfs)), {});
        EXPECT_NE(text.find("Cannot open LMDB catalog"), std::string::npos);
    }

    // Invalid --log-level is a usage error.
    EXPECT_NE(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --log-level bogus >/dev/null 2>&1")
                              .c_str()),
              0);
}

TEST_F(FileDedupCliTest, OrganizerStoresAbsoluteReviewPaths) {
    const fs::path db = temp_dir / "organizer_abs.lmdb";
    const fs::path empty_file = temp_dir / "empty.txt";
    {
        std::ofstream ofs(empty_file);
        ASSERT_TRUE(ofs.good());
    }
    uint64_t file_id = 0;
    {
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db, cat_cfg));
        filededup::CatalogFileRecord rec;
        rec.path = empty_file.string();
        rec.size_bytes = 0;
        rec.category = filededup::FileCategory::Other;
        // Durable intents require an expected SHA-256; give the empty file its real digest.
        const auto digest = filededup::sha256_hex_to_raw(
            filededup::sha256_bytes(reinterpret_cast<const uint8_t*>(""), 0));
        ASSERT_TRUE(digest.has_value());
        rec.has_full_sha256 = true;
        rec.full_sha256 = *digest;
        rec.hash_state = filededup::HashState::Full;
        const auto id = store.upsert_file(rec);
        ASSERT_TRUE(id.has_value());
        file_id = *id;
        store.close();
    }

    // Run from temp_dir with a RELATIVE --review-root: the catalog must store
    // the absolute destination path, not "File_Review/...".
    const std::string cmd = "cd " + shell_quote(temp_dir.string()) + " && " +
                            shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                            shell_quote(db.string()) + " --review-root File_Review >/dev/null";
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    const fs::path expected = temp_dir / "File_Review" / "zero_size" / "empty.txt";
    EXPECT_TRUE(fs::exists(expected));
    EXPECT_FALSE(fs::exists(empty_file));

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    const auto frec = store.get_file_by_id(file_id);
    ASSERT_TRUE(frec.has_value());
    EXPECT_EQ(frec->path, expected.string());
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(FileDedupCliTest, M3OperationJournalReconcilesInterruptedMovesAndRefusesConflicts) {
    const fs::path db = temp_dir / "journal.lmdb";
    filededup::CatalogConfig cat_cfg;
    cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db, cat_cfg));

    // Case A: Move succeeded before catalog update (src absent, dst matches identity).
    const fs::path a_old = temp_dir / "a_old.txt";
    const fs::path a_new = temp_dir / "a_new.txt";
    std::ofstream(a_new, std::ios::binary) << "case-a-content";
    const auto a_sha = filededup::sha256_hex_to_raw(*filededup::sha256_file_full(a_new));
    ASSERT_TRUE(a_sha.has_value());
    filededup::CatalogFileRecord rec_a;
    rec_a.path = a_old.string();
    rec_a.size_bytes = fs::file_size(a_new);
    rec_a.has_full_sha256 = true;
    rec_a.full_sha256 = *a_sha;
    rec_a.hash_state = filededup::HashState::Full;
    const auto id_a = store.upsert_file(rec_a);
    ASSERT_TRUE(id_a.has_value());
    filededup::CatalogOperation op_a;
    op_a.file_id = *id_a;
    op_a.workflow = "organize";
    op_a.status = filededup::CatalogOperationStatus::Intent;
    op_a.old_path = a_old.string();
    op_a.new_path = a_new.string();
    op_a.expected_size_bytes = rec_a.size_bytes;
    op_a.has_expected_sha256 = true;
    op_a.expected_sha256 = *a_sha;
    const auto opid_a = store.append_operation(op_a);
    ASSERT_TRUE(opid_a.has_value());

    // Case B: Interrupted cross-fs copy (both src and dst exist and match identity).
    const fs::path b_old = temp_dir / "b_old.txt";
    const fs::path b_new = temp_dir / "b_new.txt";
    std::ofstream(b_old, std::ios::binary) << "case-b-copy";
    std::ofstream(b_new, std::ios::binary) << "case-b-copy";
    const auto b_sha = filededup::sha256_hex_to_raw(*filededup::sha256_file_full(b_old));
    ASSERT_TRUE(b_sha.has_value());
    filededup::CatalogFileRecord rec_b;
    rec_b.path = b_old.string();
    rec_b.size_bytes = fs::file_size(b_old);
    rec_b.has_full_sha256 = true;
    rec_b.full_sha256 = *b_sha;
    rec_b.hash_state = filededup::HashState::Full;
    const auto id_b = store.upsert_file(rec_b);
    ASSERT_TRUE(id_b.has_value());
    filededup::CatalogOperation op_b;
    op_b.file_id = *id_b;
    op_b.workflow = "organize";
    op_b.status = filededup::CatalogOperationStatus::Intent;
    op_b.old_path = b_old.string();
    op_b.new_path = b_new.string();
    op_b.expected_size_bytes = rec_b.size_bytes;
    op_b.has_expected_sha256 = true;
    op_b.expected_sha256 = *b_sha;
    const auto opid_b = store.append_operation(op_b);
    ASSERT_TRUE(opid_b.has_value());

    const auto sum = filededup::reconcile_pending_operations(store, "organize");
    EXPECT_EQ(sum.completed, 2u);
    EXPECT_EQ(sum.needs_review, 0u);
    EXPECT_EQ(sum.failed, 0u);
    EXPECT_EQ(store.get_file_by_id(*id_a)->path, a_new.string());
    EXPECT_EQ(store.get_operation(*opid_a)->status, filededup::CatalogOperationStatus::Completed);
    EXPECT_FALSE(fs::exists(b_old));
    EXPECT_TRUE(fs::exists(b_new));
    EXPECT_EQ(store.get_file_by_id(*id_b)->path, b_new.string());
    EXPECT_EQ(store.get_operation(*opid_b)->status, filededup::CatalogOperationStatus::Completed);

    // Case C: Conflicting occupied destination must NEVER be overwritten.
    const fs::path c_src = temp_dir / "c_src.txt";
    const fs::path c_dst = temp_dir / "c_dst.txt";
    std::ofstream(c_src, std::ios::binary) << "source-data";
    std::ofstream(c_dst, std::ios::binary) << "different-occupied-data";
    const auto c_sha = filededup::sha256_hex_to_raw(*filededup::sha256_file_full(c_src));
    ASSERT_TRUE(c_sha.has_value());
    filededup::CatalogFileRecord rec_c;
    rec_c.path = c_src.string();
    rec_c.size_bytes = fs::file_size(c_src);
    rec_c.has_full_sha256 = true;
    rec_c.full_sha256 = *c_sha;
    rec_c.hash_state = filededup::HashState::Full;
    const auto id_c = store.upsert_file(rec_c);
    ASSERT_TRUE(id_c.has_value());
    rec_c.file_id = *id_c;

    const auto outcome = filededup::execute_journaled_move(
        store, rec_c, c_dst, "organize", "duplicate", false);
    EXPECT_EQ(outcome, filededup::JournalMoveOutcome::NeedsReview);
    EXPECT_TRUE(fs::exists(c_src));
    std::ifstream check_dst(c_dst);
    const std::string dst_content((std::istreambuf_iterator<char>(check_dst)), {});
    EXPECT_EQ(dst_content, "different-occupied-data");
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(FileDedupCliTest, M3SelectableJsonWorkflowRemainsFunctional) {
    const fs::path root = temp_dir / "json_wf";
    fs::create_directories(root);
    const fs::path f1 = root / "IMG_1.JPG";
    const fs::path f2 = root / "IMG_2.JPG";
    std::ofstream(f1, std::ios::binary) << "same";
    std::ofstream(f2, std::ios::binary) << "same";

    const fs::path inv = temp_dir / "inv.json";
    const fs::path meta = temp_dir / "meta.json";
    const fs::path grps = temp_dir / "grps.json";
    const fs::path recs = temp_dir / "recs.json";
    const fs::path ops = temp_dir / "ops.json";
    const fs::path ren = temp_dir / "ren.json";
    const fs::path sugg = temp_dir / "sugg.json";
    const fs::path review = temp_dir / "review_json";
    const fs::path py_script = fs::path(FILEDEDUP_SOURCE_DIR) / "tools" / "display_metadata.py";

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root.string()) +
                           " --storage json --output " + shell_quote(inv.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(METADATA_EXTRACTOR_EXECUTABLE) + " --storage json --input " +
                           shell_quote(inv.string()) + " --output " + shell_quote(meta.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) + " --storage json --exact-only --inventory " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --output " + shell_quote(grps.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_EVALUATOR_EXECUTABLE) + " --storage json --groups " +
                           shell_quote(grps.string()) + " --inventory " + shell_quote(inv.string()) +
                           " --metadata " + shell_quote(meta.string()) + " --output " +
                           shell_quote(recs.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --storage json --inventory " +
                           shell_quote(inv.string()) + " --recommendations " + shell_quote(recs.string()) +
                           " --review-root " + shell_quote(review.string()) + " --output " +
                           shell_quote(ops.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_RENAMER_EXECUTABLE) + " --storage json --input " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --output " + shell_quote(ren.string()) + " --suggestions " +
                           shell_quote(sugg.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(REPORTER_EXECUTABLE) + " --storage json --inventory " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --groups " + shell_quote(grps.string()) + " --recommendations " +
                           shell_quote(recs.string()) + " --operations " + shell_quote(ops.string()) +
                           " --renames " + shell_quote(ren.string()) + " >/dev/null").c_str()), 0);
    ASSERT_EQ(std::system(("python3 " + shell_quote(py_script.string()) +
                           " --storage json --input " + shell_quote(meta.string()) +
                           " --limit 1 >/dev/null").c_str()), 0);
}

TEST_F(FileDedupCliTest, M4CatalogCheckVerifiesIntegrityAndRejectsMissingCatalog) {
    const fs::path missing_db = temp_dir / "missing_check.lmdb";
    const std::string miss_cmd = shell_quote(FILEDEDUP_EXECUTABLE) +
        " catalog check --db " + shell_quote(missing_db.string()) + " >/dev/null 2>&1";
    EXPECT_NE(std::system(miss_cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing_db));

    const fs::path db = temp_dir / "check.lmdb";
    const fs::path root = temp_dir / "check_root";
    const fs::path cfg = temp_dir / "check_settings.json";
    const fs::path check_json = temp_dir / "check.json";
    fs::create_directories(root);
    std::ofstream(root / "a.txt", std::ios::binary) << "alpha";
    std::ofstream(root / "b.txt", std::ios::binary) << "alpha";
    std::ofstream(cfg) << "{}";

    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " +
                           shell_quote(root.string()) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(cfg.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog check --db " +
                           shell_quote(db.string()) + " --json > " +
                           shell_quote(check_json.string())).c_str()), 0);

    json report;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(check_json, report, &err)) << err;
    EXPECT_TRUE(report.at("ok").get<bool>());
    EXPECT_EQ(report.at("file_count"), 2u);
    EXPECT_TRUE(report.at("issues").empty());
}

TEST_F(FileDedupCliTest, M4DualStorageOutputParityOnSharedFixture) {
    const fs::path root = temp_dir / "parity_root";
    fs::create_directories(root);
    std::ofstream(root / "IMG_1.JPG", std::ios::binary) << "shared-bytes";
    std::ofstream(root / "IMG_2.JPG", std::ios::binary) << "shared-bytes";
    std::ofstream(root / "unique.txt", std::ios::binary) << "unique-bytes";
    std::ofstream(root / "empty.txt", std::ios::binary) << "";

    const fs::path db = temp_dir / "parity.lmdb";
    const fs::path review_lmdb = temp_dir / "review_lmdb";
    const fs::path review_json = temp_dir / "review_json";
    const fs::path lmdb_report = temp_dir / "lmdb_report.txt";
    const fs::path json_report = temp_dir / "json_report.txt";
    const fs::path inv = temp_dir / "inv.json";
    const fs::path meta = temp_dir / "meta.json";
    const fs::path grps = temp_dir / "grps.json";
    const fs::path recs = temp_dir / "recs.json";
    const fs::path ops = temp_dir / "ops.json";
    const fs::path ren = temp_dir / "ren.json";
    const fs::path sugg_lmdb = temp_dir / "sugg_lmdb.json";
    const fs::path sugg_json = temp_dir / "sugg_json.json";
    const fs::path scoring = fs::path(FILEDEDUP_SOURCE_DIR) / "config/scoring_rules.json";

    // LMDB pipeline (default storage)
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root.string()) +
                           " --db " + shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(METADATA_EXTRACTOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --exact-only").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_EVALUATOR_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --config " +
                           shell_quote(scoring.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --review-root " +
                           shell_quote(review_lmdb.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_RENAMER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " --suggestions " +
                           shell_quote(sugg_lmdb.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(REPORTER_EXECUTABLE) + " --db " +
                           shell_quote(db.string()) + " > " +
                           shell_quote(lmdb_report.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog check --db " +
                           shell_quote(db.string()) + " >/dev/null").c_str()), 0);

    // JSON pipeline on the exact same fixture
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " " + shell_quote(root.string()) +
                           " --storage json --output " + shell_quote(inv.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(METADATA_EXTRACTOR_EXECUTABLE) + " --storage json --input " +
                           shell_quote(inv.string()) + " --output " + shell_quote(meta.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) + " --storage json --exact-only --inventory " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --output " + shell_quote(grps.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(DUPLICATE_EVALUATOR_EXECUTABLE) + " --storage json --groups " +
                           shell_quote(grps.string()) + " --inventory " + shell_quote(inv.string()) +
                           " --metadata " + shell_quote(meta.string()) + " --config " +
                           shell_quote(scoring.string()) + " --output " + shell_quote(recs.string())).c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_ORGANIZER_EXECUTABLE) + " --storage json --inventory " +
                           shell_quote(inv.string()) + " --recommendations " + shell_quote(recs.string()) +
                           " --review-root " + shell_quote(review_json.string()) + " --output " +
                           shell_quote(ops.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(FILE_RENAMER_EXECUTABLE) + " --storage json --input " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --output " + shell_quote(ren.string()) + " --suggestions " +
                           shell_quote(sugg_json.string()) + " --dry-run").c_str()), 0);
    ASSERT_EQ(std::system((shell_quote(REPORTER_EXECUTABLE) + " --storage json --inventory " +
                           shell_quote(inv.string()) + " --metadata " + shell_quote(meta.string()) +
                           " --groups " + shell_quote(grps.string()) + " --recommendations " +
                           shell_quote(recs.string()) + " --operations " + shell_quote(ops.string()) +
                           " --renames " + shell_quote(ren.string()) + " > " +
                           shell_quote(json_report.string())).c_str()), 0);

    auto read_all = [](const fs::path& p) {
        std::ifstream ifs(p);
        return std::string((std::istreambuf_iterator<char>(ifs)), {});
    };
    const std::string lmdb_txt = read_all(lmdb_report);
    const std::string json_txt = read_all(json_report);

    for (const char* expected_line : {
             "Total files scanned:          4",
             "Exact duplicate groups:       1",
             "Similar media groups:         0",
             "Duplicate files identified:   1",
             "Zero-byte files:              1",
             "Files without date metadata:  4",
             "Manual review required:       0"}) {
        EXPECT_NE(lmdb_txt.find(expected_line), std::string::npos) << "LMDB missing: " << expected_line;
        EXPECT_NE(json_txt.find(expected_line), std::string::npos) << "JSON missing: " << expected_line;
    }
}

TEST_F(FileDedupCliTest, M4BenchmarkCatalogSmokeTest) {
    const fs::path work_dir = temp_dir / "bench_smoke";
    const fs::path out_json = temp_dir / "bench_report.json";
    const std::string cmd = shell_quote(BENCHMARK_CATALOG_EXECUTABLE) +
        " --sizes 500 --lookups 200 --json-max-rows 500" +
        " --detector-max-rows 500 --heap-iterations 2" +
        " --work-dir " + shell_quote(work_dir.string()) +
        " --output " + shell_quote(out_json.string()) + " >/dev/null";
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    json report;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(out_json, report, &err)) << err;
    ASSERT_EQ(report.at("results").size(), 1u);
    const auto& row = report.at("results")[0];
    EXPECT_EQ(row.at("rows"), 500u);
    EXPECT_TRUE(row.at("lmdb").at("integrity_ok").get<bool>());
    EXPECT_TRUE(row.at("lmdb").at("lookup_parity_ok").get<bool>());
    EXPECT_TRUE(row.at("json").is_object());
    EXPECT_GT(row.at("lmdb").at("lookup_peak_rss_mib").get<double>(), 0.0);
    EXPECT_TRUE(row.at("lmdb").at("lookups").at("heap_stability").at("ok").get<bool>());
    ASSERT_TRUE(row.at("detector").is_object());
    EXPECT_TRUE(row.at("detector").at("parity_ok").get<bool>());
    EXPECT_TRUE(row.at("detector").at("integrity_ok").get<bool>());
    EXPECT_TRUE(row.at("detector").at("heap_stability").at("ok").get<bool>());
    EXPECT_GT(row.at("detector").at("peak_rss_mib").get<double>(), 0.0);
    EXPECT_FALSE(report.at("environment").at("cpu_model").get<std::string>().empty());
    EXPECT_FALSE(report.at("environment").at("storage").at("filesystem").get<std::string>().empty());
    EXPECT_TRUE(report.at("verification").at("overall_ok").get<bool>());
    EXPECT_FALSE(fs::exists(work_dir));
}
#endif

TEST_F(FileDedupCliTest, DuplicateEvaluatorReportsJsonOutputFlushFailure) {
    const fs::path dev_full = "/dev/full";
    if (!fs::exists(dev_full)) GTEST_SKIP() << "/dev/full is unavailable";

    const fs::path groups = temp_dir / "empty_groups.json";
    const fs::path inventory = temp_dir / "empty_inventory.json";
    const fs::path metadata = temp_dir / "empty_metadata.json";
    std::ofstream(groups) << json{{"duplicate_groups", json::array()}}.dump(2);
    std::ofstream(inventory) << json{{"files", json::array()}}.dump(2);
    std::ofstream(metadata) << json{{"files", json::array()}}.dump(2);

    const fs::path stdout_path = temp_dir / "evaluator_stdout.txt";
    const fs::path stderr_path = temp_dir / "evaluator_stderr.txt";
    const std::string command = shell_quote(DUPLICATE_EVALUATOR_EXECUTABLE) +
        " --storage json --groups " + shell_quote(groups.string()) +
        " --inventory " + shell_quote(inventory.string()) +
        " --metadata " + shell_quote(metadata.string()) +
        " --output " + shell_quote(dev_full.string()) +
        " > " + shell_quote(stdout_path.string()) +
        " 2> " + shell_quote(stderr_path.string());
    EXPECT_NE(std::system(command.c_str()), 0);

    std::ifstream stdout_file(stdout_path);
    const std::string stdout_text((std::istreambuf_iterator<char>(stdout_file)), {});
    EXPECT_EQ(stdout_text.find("Evaluated"), std::string::npos);
    std::ifstream stderr_file(stderr_path);
    const std::string stderr_text((std::istreambuf_iterator<char>(stderr_file)), {});
    EXPECT_NE(stderr_text.find("Failed writing output file"), std::string::npos);
}

TEST_F(FileDedupCliTest, WritesProgressFileDuringJsonScan) {
    const fs::path root = temp_dir / "progress_input";
    const fs::path subdir = root / "photos" / "2026";
    fs::create_directories(subdir);
    {
        std::ofstream(root / "a.txt") << "alpha";
        std::ofstream(subdir / "b.jpg") << "beta";
        std::ofstream(subdir / "c.png") << "gamma";
    }

    const fs::path output = temp_dir / "inventory.json";
    const fs::path progress_path = temp_dir / "status" / "scan_progress.json";
    const std::string command = shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(root.string()) +
        " --storage json --output " + shell_quote(output.string()) +
        " --progress-file " + shell_quote(progress_path.string()) +
        " --workflow-id wf-progress-test";
    ASSERT_EQ(std::system(command.c_str()), 0);

    json progress;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(progress_path, progress, &err)) << err;
    EXPECT_EQ(progress.value("schema_version", ""), "1.0");
    EXPECT_EQ(progress.value("tool", ""), "file_scanner");
    EXPECT_EQ(progress.value("workflow_id", ""), "wf-progress-test");
    EXPECT_EQ(progress.value("status", ""), "completed");
    EXPECT_EQ(progress.value("files_scanned", std::size_t{0}), 3U);
    EXPECT_EQ(progress.value("errors", std::size_t{99}), 0U);
    EXPECT_FALSE(progress.value("current_directory", "").empty());
    EXPECT_EQ(progress.value("current_root", ""), root.string());
    EXPECT_EQ(progress.value("counter_label", ""), "Files Scanned");
    EXPECT_EQ(progress.value("items_done", std::size_t{0}), 3U);
    EXPECT_TRUE(progress.at("items_total").is_null());
    EXPECT_EQ(progress.value("current_label", ""), "Current Subdirectory");
    EXPECT_EQ(progress.value("current_item", ""), progress.value("current_directory", ""));
    EXPECT_TRUE(progress.contains("started_at"));
    EXPECT_TRUE(progress.contains("updated_at"));
    EXPECT_TRUE(progress.contains("elapsed_seconds"));
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
TEST_F(FileDedupCliTest, WritesProgressFileDuringLmdbScan) {
    const fs::path db_path = temp_dir / "progress_catalog.lmdb";
    ASSERT_EQ(std::system((shell_quote(FILEDEDUP_EXECUTABLE) + " catalog init --db " +
                           shell_quote(db_path.string())).c_str()), 0);

    const fs::path root = temp_dir / "lmdb_progress_input";
    const fs::path subdir = root / "docs";
    fs::create_directories(subdir);
    {
        std::ofstream(root / "one.txt") << "alpha";
        std::ofstream(subdir / "two.txt") << "beta";
    }

    const fs::path progress_path = temp_dir / "lmdb_scan_progress.json";
    const std::string command = shell_quote(FILEDEDUP_EXECUTABLE) + " " +
        shell_quote(root.string()) + " --db " + shell_quote(db_path.string()) +
        " --progress-file " + shell_quote(progress_path.string()) +
        " --workflow-id wf-progress-lmdb";
    ASSERT_EQ(std::system(command.c_str()), 0);

    json progress;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(progress_path, progress, &err)) << err;
    EXPECT_EQ(progress.value("status", ""), "completed");
    EXPECT_EQ(progress.value("files_scanned", std::size_t{0}), 2U);
    EXPECT_EQ(progress.value("workflow_id", ""), "wf-progress-lmdb");
    EXPECT_FALSE(progress.value("current_directory", "").empty());
}
#endif

TEST_F(FileDedupCliTest, LoadsProgressFileFromConfig) {
    const fs::path cfg_path = temp_dir / "scanner.json";
    {
        std::ofstream cfg(cfg_path);
        cfg << R"({"progress_file": "/tmp/custom_progress.json"})";
    }
    filededup::ScannerConfig config;
    std::string err;
    ASSERT_TRUE(filededup::load_scanner_config(cfg_path, config, &err)) << err;
    EXPECT_EQ(config.progress_file, "/tmp/custom_progress.json");
}

TEST_F(FileDedupCliTest, WriteJsonAtomicReplacesFileWithoutTempLeftovers) {
    const fs::path target = temp_dir / "nested" / "progress.json";
    std::string err;
    ASSERT_TRUE(filededup::write_json_atomic(target, json{{"files_scanned", 1}}, &err)) << err;
    ASSERT_TRUE(filededup::write_json_atomic(target, json{{"files_scanned", 42}}, &err)) << err;

    json loaded;
    ASSERT_TRUE(filededup::read_json_manifest(target, loaded, &err)) << err;
    EXPECT_EQ(loaded.value("files_scanned", 0), 42);

    std::size_t entry_count = 0;
    for (const auto& entry : fs::directory_iterator(target.parent_path())) {
        (void)entry;
        ++entry_count;
    }
    EXPECT_EQ(entry_count, 1U);
}

TEST_F(FileDedupCliTest, ProgressWriterMergesStateAndThrottlesUpdates) {
    const fs::path target = temp_dir / "writer_progress.json";
    filededup::Logger logger;
    logger.set_stderr_enabled(false);
    filededup::ProgressWriter writer(target.string(), "duplicate_detector", "wf-writer", logger);

    writer.update({
        {"status", "detecting"},
        {"counter_label", "Detection Items Processed"},
        {"items_done", 1},
        {"items_total", 3},
        {"current_item", "exact_full_hash"},
    }, true);

    json loaded;
    std::string err;
    ASSERT_TRUE(filededup::read_json_manifest(target, loaded, &err)) << err;
    EXPECT_EQ(loaded.value("tool", ""), "duplicate_detector");
    EXPECT_EQ(loaded.value("workflow_id", ""), "wf-writer");
    EXPECT_EQ(loaded.value("items_done", 0), 1);
    const std::string started_at = loaded.value("started_at", "");

    // This state is retained but should not be written within the throttle interval.
    writer.update({{"items_done", 2}}, false);
    ASSERT_TRUE(filededup::read_json_manifest(target, loaded, &err)) << err;
    EXPECT_EQ(loaded.value("items_done", 0), 1);

    writer.update({
        {"status", "completed"},
        {"groups_found", 2},
    }, true);
    ASSERT_TRUE(filededup::read_json_manifest(target, loaded, &err)) << err;
    EXPECT_EQ(loaded.value("status", ""), "completed");
    EXPECT_EQ(loaded.value("items_done", 0), 2);
    EXPECT_EQ(loaded.value("items_total", 0), 3);
    EXPECT_EQ(loaded.value("current_item", ""), "exact_full_hash");
    EXPECT_EQ(loaded.value("groups_found", 0), 2);
    EXPECT_EQ(loaded.value("started_at", ""), started_at);
}

}  // namespace
