#include <gtest/gtest.h>
#include "json.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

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

}  // namespace
