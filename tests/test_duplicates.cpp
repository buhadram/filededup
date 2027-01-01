#include <gtest/gtest.h>

#include "duplicate_detector_engine.hpp"
#include "hashing.hpp"
#include <nlohmann/json.hpp>
#include "media_similarity.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <stdexcept>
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

bool has_ffmpeg() {
    auto res = filededup::run_process_binary({"ffmpeg", "-version"});
    return res.exit_code == 0;
}

// Writes an uncompressed 24-bit BMP image generated from a normalized (u, v) -> RGB function.
void write_bmp_24(const fs::path& path, int width, int height,
                  const std::function<std::array<uint8_t, 3>(double u, double v)>& pixel_fn) {
    const uint32_t row_stride = ((static_cast<uint32_t>(width) * 3u) + 3u) & ~3u;
    const uint32_t pixel_bytes = row_stride * static_cast<uint32_t>(height);
    const uint32_t file_size = 54u + pixel_bytes;

    auto write_u16 = [](std::vector<uint8_t>& buf, uint16_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto write_u32 = [](std::vector<uint8_t>& buf, uint32_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };

    std::vector<uint8_t> data;
    data.reserve(file_size);
    // BMP header (14 bytes)
    data.push_back('B');
    data.push_back('M');
    write_u32(data, file_size);
    write_u16(data, 0);
    write_u16(data, 0);
    write_u32(data, 54);
    // DIB header (40 bytes)
    write_u32(data, 40);
    write_u32(data, static_cast<uint32_t>(width));
    write_u32(data, static_cast<uint32_t>(height));
    write_u16(data, 1);
    write_u16(data, 24);
    write_u32(data, 0);
    write_u32(data, pixel_bytes);
    write_u32(data, 2835);
    write_u32(data, 2835);
    write_u32(data, 0);
    write_u32(data, 0);

    // Bottom-up pixel rows
    std::vector<uint8_t> row(row_stride, 0);
    for (int y = height - 1; y >= 0; --y) {
        std::fill(row.begin(), row.end(), 0);
        const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(height);
        for (int x = 0; x < width; ++x) {
            const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(width);
            auto rgb = pixel_fn(u, v);
            row[x * 3 + 0] = rgb[2];  // B
            row[x * 3 + 1] = rgb[1];  // G
            row[x * 3 + 2] = rgb[0];  // R
        }
        data.insert(data.end(), row.begin(), row.end());
    }

    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

std::array<uint8_t, 3> scene_landscape(double u, double v) {
    // Rich asymmetric scene: sky gradient, sun disk, diagonal mountain ridge, dark foreground.
    double lum = 0.0;
    const double dx = u - 0.78;
    const double dy = v - 0.22;
    if (dx * dx + dy * dy < 0.015) {
        lum = 250.0;
    } else if (v < 0.45 + 0.18 * std::sin(u * 5.0) - 0.12 * u) {
        lum = 190.0 - 90.0 * v + 30.0 * std::cos(u * 7.0);
    } else {
        lum = 40.0 + 70.0 * u * (1.0 - v) + 25.0 * std::sin(u * 14.0 + v * 6.0);
    }
    uint8_t val = static_cast<uint8_t>(std::clamp(std::lround(lum), 0L, 255L));
    return {val, static_cast<uint8_t>(std::min(255, val + 10)), static_cast<uint8_t>(std::max(0, val - 10))};
}

std::array<uint8_t, 3> scene_checker_rings(double u, double v) {
    // Visually distinct high-contrast concentric rings + checkerboard.
    const double r = std::hypot(u - 0.3, v - 0.7);
    const bool ring = (static_cast<int>(r * 16.0) % 2) == 0;
    const bool cell = ((static_cast<int>(u * 6.0) + static_cast<int>(v * 6.0)) % 2) == 0;
    uint8_t val = (ring ^ cell) ? 235 : 20;
    return {val, val, val};
}

class DuplicateDetectorTest : public ::testing::Test {
protected:
    fs::path temp_dir;

    void SetUp() override {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_dir = fs::temp_directory_path() / ("filededup_dup_test_" + std::to_string(stamp));
        fs::create_directories(temp_dir);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(temp_dir, ec);
    }

    static json make_inventory(const std::vector<std::pair<std::string, fs::path>>& entries,
                               const std::string& workflow_id = "wf-test-001") {
        json files = json::array();
        for (const auto& [id, p] : entries) {
            std::error_code ec;
            long long sz = fs::exists(p, ec) ? static_cast<long long>(fs::file_size(p, ec)) : -1;
            json rec = {
                {"file_id", id},
                {"path", p.string()},
                {"filename", p.filename().string()},
                {"extension", p.extension().string()},
                {"sha256", nullptr}
            };
            if (sz >= 0) rec["size_bytes"] = sz;
            files.push_back(std::move(rec));
        }
        return json{
            {"schema_version", "1.0"},
            {"workflow_id", workflow_id},
            {"tool", "file_scanner"},
            {"files", std::move(files)}
        };
    }
};

// =============================================================================
// 1. Hashing Primitives
// =============================================================================
TEST_F(DuplicateDetectorTest, Sha256MatchesStandardVectors) {
    EXPECT_EQ(filededup::sha256_bytes(nullptr, 0),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string abc = "abc";
    EXPECT_EQ(filededup::sha256_bytes(reinterpret_cast<const uint8_t*>(abc.data()), abc.size()),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST_F(DuplicateDetectorTest, HammingAndHexRoundTrip) {
    const uint64_t a = 0x0123456789abcdefULL;
    const uint64_t b = 0x0123456789abcde0ULL;  // last nibble differs in 4 bits (f vs 0)
    EXPECT_EQ(filededup::hamming_distance(a, b), 4);
    EXPECT_EQ(filededup::hash64_to_hex(a), "0123456789abcdef");
    auto parsed = filededup::hex_to_hash64("0123456789abcdef");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, a);
}

// =============================================================================
// 2. Exact Duplicate Detection
// =============================================================================
TEST_F(DuplicateDetectorTest, ExactDuplicatesGroupedAndMiddleDiffsDistinguished) {
    // Small exact duplicates and same-size non-duplicate
    const fs::path s1 = temp_dir / "small_a.txt";
    const fs::path s2 = temp_dir / "small_b.txt";
    const fs::path s3 = temp_dir / "small_diff.txt";
    std::ofstream(s1) << "identical content 12345";
    std::ofstream(s2) << "identical content 12345";
    std::ofstream(s3) << "different content 12345";

    // Large files (> 128 KiB) to exercise partial-hash prefiltering + full SHA-256 verification.
    // l1 & l2 are identical; l3 has identical first 64 KiB & last 64 KiB, differing ONLY in the middle!
    std::string big_data(200 * 1024, 'A');
    for (std::size_t i = 0; i < big_data.size(); ++i) {
        big_data[i] = static_cast<char>((i * 31 + 7) & 0xFF);
    }
    std::string big_middle_diff = big_data;
    big_middle_diff[100 * 1024] ^= 0xFF;

    const fs::path l1 = temp_dir / "large_a.bin";
    const fs::path l2 = temp_dir / "large_b.bin";
    const fs::path l3 = temp_dir / "large_mid_diff.bin";
    {
        std::ofstream(l1, std::ios::binary).write(big_data.data(), big_data.size());
        std::ofstream(l2, std::ios::binary).write(big_data.data(), big_data.size());
        std::ofstream(l3, std::ios::binary).write(big_middle_diff.data(), big_middle_diff.size());
    }

    // Zero-byte files should be skipped (handled by Tool 5), never grouped as exact duplicates.
    const fs::path z1 = temp_dir / "empty_1.txt";
    const fs::path z2 = temp_dir / "empty_2.txt";
    {
        std::ofstream fz1(z1);
        std::ofstream fz2(z2);
    }

    auto inv = make_inventory({
        {"file_000001", s1},
        {"file_000002", s2},
        {"file_000003", s3},
        {"file_000004", l1},
        {"file_000005", l2},
        {"file_000006", l3},
        {"file_000007", z1},
        {"file_000008", z2},
    });

    filededup::DetectorConfig cfg;
    cfg.threads = 4;
    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr, cfg);

    EXPECT_EQ(out.at("tool"), "duplicate_detector");
    EXPECT_EQ(out.at("workflow_id"), "wf-test-001");
    EXPECT_EQ(out.at("status"), "completed");
    EXPECT_EQ(out.at("summary").at("zero_byte_files_skipped"), 2);
    EXPECT_EQ(out.at("summary").at("exact_groups"), 2);
    ASSERT_EQ(out.at("duplicate_groups").size(), 2);

    const auto& g1 = out["duplicate_groups"][0];
    EXPECT_EQ(g1.at("detection_type"), "exact");
    EXPECT_EQ(g1.at("matching_algorithm"), "sha256");
    EXPECT_TRUE(g1.at("auto_move_eligible").get<bool>());
    EXPECT_EQ(g1.at("files"), json::array({"file_000001", "file_000002"}));

    const auto& g2 = out["duplicate_groups"][1];
    EXPECT_EQ(g2.at("detection_type"), "exact");
    EXPECT_EQ(g2.at("files"), json::array({"file_000004", "file_000005"}));
    EXPECT_EQ(g2.at("details").at("size_bytes"), 200 * 1024);
    EXPECT_TRUE(filededup::is_valid_sha256_hex(g2.at("details").at("sha256").get<std::string>()));
}

TEST_F(DuplicateDetectorTest, MissingFilesRecordErrorsAndAreNeverGrouped) {
    const fs::path missing1 = temp_dir / "missing1.dat";
    const fs::path missing2 = temp_dir / "missing2.dat";

    json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", missing1.string()}, {"size_bytes", 1024}},
            {{"file_id", "file_000002"}, {"path", missing2.string()}, {"size_bytes", 1024}}
        })}
    };

    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr);
    EXPECT_EQ(out.at("status"), "completed_with_errors");
    EXPECT_EQ(out.at("duplicate_groups").size(), 0);
    EXPECT_EQ(out.at("errors").size(), 2);
}

TEST_F(DuplicateDetectorTest, JsonEngineReportsLiveErrorCountsWithoutAffectingDetection) {
    const fs::path missing1 = temp_dir / "live_missing1.dat";
    const fs::path missing2 = temp_dir / "live_missing2.dat";
    const json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", missing1.string()}, {"size_bytes", 1024}},
            {{"file_id", "file_000002"}, {"path", missing2.string()}, {"size_bytes", 1024}}
        })}
    };

    filededup::DetectorConfig cfg;
    cfg.enable_image_similarity = false;
    cfg.enable_video_similarity = false;
    cfg.enable_audio_similarity = false;
    std::vector<std::size_t> reported_counts;
    cfg.error_progress = [&](std::size_t count) {
        reported_counts.push_back(count);
        if (count == 1) throw std::runtime_error("monitoring failure must be contained");
    };

    const json out = filededup::DuplicateDetectorEngine::run(inv, nullptr, cfg);
    EXPECT_EQ(reported_counts, std::vector<std::size_t>({1, 2}));
    EXPECT_EQ(out.at("status"), "completed_with_errors");
    EXPECT_EQ(out.at("summary").at("errors"), 2);
    EXPECT_EQ(out.at("errors").size(), 2);
}

TEST_F(DuplicateDetectorTest, ReusesCachedSha256FromInventory) {
    const std::string fake_sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", (temp_dir / "a.bin").string()}, {"size_bytes", 4096}, {"sha256", fake_sha}},
            {{"file_id", "file_000002"}, {"path", (temp_dir / "b.bin").string()}, {"size_bytes", 4096}, {"sha256", fake_sha}}
        })}
    };

    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr);
    ASSERT_EQ(out.at("duplicate_groups").size(), 1);
    EXPECT_EQ(out["duplicate_groups"][0].at("detection_type"), "exact");
    EXPECT_EQ(out["duplicate_groups"][0].at("files"), json::array({"file_000001", "file_000002"}));
    EXPECT_EQ(out.at("errors").size(), 0);
}

// =============================================================================
// 3. Image Similarity Detection
// =============================================================================
TEST_F(DuplicateDetectorTest, DetectsResizedAndSlightlyAlteredImagesWithAspectCheck) {
    const fs::path orig = temp_dir / "landscape_orig.bmp";
    const fs::path exact_copy = temp_dir / "landscape_copy.bmp";
    const fs::path resized = temp_dir / "landscape_small.bmp";
    const fs::path altered = temp_dir / "landscape_bright.bmp";
    const fs::path stretched = temp_dir / "landscape_panoramic.bmp";
    const fs::path different = temp_dir / "rings.bmp";

    write_bmp_24(orig, 160, 120, scene_landscape);
    fs::copy_file(orig, exact_copy);
    write_bmp_24(resized, 80, 60, scene_landscape);  // same 4:3 aspect ratio, half size
    write_bmp_24(altered, 160, 120, [](double u, double v) {
        auto c = scene_landscape(u, v);
        // Uniform brightness shift + slight perturbation
        return std::array<uint8_t, 3>{
            static_cast<uint8_t>(std::min(255, static_cast<int>(c[0]) + 18)),
            static_cast<uint8_t>(std::min(255, static_cast<int>(c[1]) + 15)),
            static_cast<uint8_t>(std::min(255, static_cast<int>(c[2]) + 12))
        };
    });
    // Extreme aspect ratio change (4:1 vs 4:3 -> relative diff = 0.67 > default 0.15)
    write_bmp_24(stretched, 240, 60, scene_landscape);
    write_bmp_24(different, 160, 120, scene_checker_rings);

    auto inv = make_inventory({
        {"file_000001", orig},
        {"file_000002", exact_copy},
        {"file_000003", resized},
        {"file_000004", altered},
        {"file_000005", stretched},
        {"file_000006", different},
    });

    filededup::DetectorConfig cfg;
    cfg.threads = 2;
    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr, cfg);

    EXPECT_EQ(out.at("summary").at("exact_groups"), 1);
    EXPECT_EQ(out.at("summary").at("similar_image_groups"), 1);
    ASSERT_EQ(out.at("duplicate_groups").size(), 2);

    const auto& exact_grp = out["duplicate_groups"][0];
    EXPECT_EQ(exact_grp.at("detection_type"), "exact");
    EXPECT_TRUE(exact_grp.at("auto_move_eligible").get<bool>());
    EXPECT_EQ(exact_grp.at("files"), json::array({"file_000001", "file_000002"}));

    const auto& sim_grp = out["duplicate_groups"][1];
    EXPECT_EQ(sim_grp.at("detection_type"), "similar_image");
    EXPECT_FALSE(sim_grp.at("auto_move_eligible").get<bool>());
    EXPECT_EQ(sim_grp.at("confidence"), "similar");
    EXPECT_EQ(sim_grp.at("files"), json::array({"file_000001", "file_000002", "file_000003", "file_000004"}));
    EXPECT_TRUE(sim_grp.at("details").contains("dimension_comparison"));
    EXPECT_LE(sim_grp.at("details").at("max_aspect_ratio_diff").get<double>(), 0.01);
}

TEST_F(DuplicateDetectorTest, ExactImagePairNotRedundantlyEmittedAsSimilarImage) {
    const fs::path img1 = temp_dir / "a.bmp";
    const fs::path img2 = temp_dir / "b.bmp";
    write_bmp_24(img1, 96, 96, scene_landscape);
    fs::copy_file(img1, img2);

    auto inv = make_inventory({{"file_000001", img1}, {"file_000002", img2}});
    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr);

    EXPECT_EQ(out.at("summary").at("exact_groups"), 1);
    EXPECT_EQ(out.at("summary").at("similar_image_groups"), 0);
}

TEST_F(DuplicateDetectorTest, DetectsJpegRecompressedImage) {
    if (!has_ffmpeg()) GTEST_SKIP() << "ffmpeg not available";

    const fs::path orig_bmp = temp_dir / "photo.bmp";
    const fs::path recompressed_jpg = temp_dir / "photo_recompressed.jpg";
    const fs::path different_jpg = temp_dir / "other.jpg";
    const fs::path other_bmp = temp_dir / "other.bmp";

    write_bmp_24(orig_bmp, 160, 120, scene_landscape);
    write_bmp_24(other_bmp, 160, 120, scene_checker_rings);

    auto r1 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y", "-i", orig_bmp.string(),
        "-vf", "scale=120:90", "-q:v", "12", recompressed_jpg.string()
    });
    auto r2 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y", "-i", other_bmp.string(),
        "-q:v", "5", different_jpg.string()
    });
    ASSERT_EQ(r1.exit_code, 0);
    ASSERT_EQ(r2.exit_code, 0);

    auto inv = make_inventory({
        {"file_000001", orig_bmp},
        {"file_000002", recompressed_jpg},
        {"file_000003", different_jpg},
    });

    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr);
    EXPECT_EQ(out.at("summary").at("exact_groups"), 0);
    EXPECT_EQ(out.at("summary").at("similar_image_groups"), 1);
    ASSERT_EQ(out.at("duplicate_groups").size(), 1);
    EXPECT_EQ(out["duplicate_groups"][0].at("files"), json::array({"file_000001", "file_000002"}));
}

// =============================================================================
// 4. Video Similarity Detection
// =============================================================================
TEST_F(DuplicateDetectorTest, DetectsTranscodedVideoAndRejectsDifferentVideoOfSameDuration) {
    if (!has_ffmpeg()) GTEST_SKIP() << "ffmpeg not available";

    const fs::path vid_hd = temp_dir / "clip_hd.mp4";
    const fs::path vid_sd = temp_dir / "clip_sd.mkv";
    const fs::path vid_other = temp_dir / "clip_other.mp4";

    // Create 3-second testsrc2 video with 440Hz audio at 320x240
    auto r1 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=15:duration=3",
        "-f", "lavfi", "-i", "sine=frequency=440:duration=3",
        "-c:v", "mpeg4", "-q:v", "4", "-c:a", "aac",
        vid_hd.string()
    });
    ASSERT_EQ(r1.exit_code, 0);

    // Transcode & downscale same video to 160x120 in MKV with different audio codec (libvorbis/mp2)
    auto r2 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-i", vid_hd.string(),
        "-vf", "scale=160:120",
        "-c:v", "mpeg4", "-q:v", "8", "-c:a", "mp2",
        vid_sd.string()
    });
    ASSERT_EQ(r2.exit_code, 0);

    // Create a visually & acoustically DIFFERENT video of the exact same 3s duration & 320x240 resolution
    auto r3 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi", "-i", "mandelbrot=size=320x240:rate=15",
        "-f", "lavfi", "-i", "sine=frequency=1200:duration=3",
        "-t", "3",
        "-c:v", "mpeg4", "-q:v", "4", "-c:a", "aac",
        vid_other.string()
    });
    ASSERT_EQ(r3.exit_code, 0);

    auto inv = make_inventory({
        {"file_000001", vid_hd},
        {"file_000002", vid_sd},
        {"file_000003", vid_other},
    });

    filededup::DetectorConfig cfg;
    cfg.threads = 2;
    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr, cfg);

    EXPECT_EQ(out.at("summary").at("exact_groups"), 0);
    EXPECT_EQ(out.at("summary").at("similar_video_groups"), 1);
    ASSERT_EQ(out.at("duplicate_groups").size(), 1);

    const auto& grp = out["duplicate_groups"][0];
    EXPECT_EQ(grp.at("detection_type"), "similar_video");
    EXPECT_FALSE(grp.at("auto_move_eligible").get<bool>());
    EXPECT_EQ(grp.at("files"), json::array({"file_000001", "file_000002"}));
    EXPECT_TRUE(grp.at("details").contains("avg_frame_phash_distance"));
    EXPECT_TRUE(grp.at("details").contains("audio_fingerprint_similarity"));
    EXPECT_GE(grp.at("details").at("audio_fingerprint_similarity").get<double>(), 0.85);
}

TEST_F(DuplicateDetectorTest, VideoMetadataFallbackWhenStreamsUnavailable) {
    json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", (temp_dir / "v1.mp4").string()}, {"size_bytes", 10000}},
            {{"file_id", "file_000002"}, {"path", (temp_dir / "v2.mp4").string()}, {"size_bytes", 12000}},
            {{"file_id", "file_000003"}, {"path", (temp_dir / "v3.mp4").string()}, {"size_bytes", 15000}}
        })}
    };
    json meta = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"category", "video"}, {"metadata", {
                {"duration_seconds", "12.5"}, {"width", 1920}, {"height", 1080},
                {"frame_rate", "30/1"}, {"video_codec", "h264"}
            }}},
            {{"file_id", "file_000002"}, {"category", "video"}, {"metadata", {
                {"duration_seconds", "12.6"}, {"width", 1920}, {"height", 1080},
                {"frame_rate", "30/1"}, {"video_codec", "h264"}
            }}},
            {{"file_id", "file_000003"}, {"category", "video"}, {"metadata", {
                {"duration_seconds", "45.0"}, {"width", 1920}, {"height", 1080},
                {"frame_rate", "30/1"}, {"video_codec", "h264"}
            }}}
        })}
    };

    filededup::DetectorConfig cfg;
    cfg.enable_exact = false;
    json out = filededup::DuplicateDetectorEngine::run(inv, meta, cfg);

    ASSERT_EQ(out.at("summary").at("similar_video_groups"), 1);
    EXPECT_EQ(out["duplicate_groups"][0].at("matching_algorithm"), "metadata");
    EXPECT_EQ(out["duplicate_groups"][0].at("files"), json::array({"file_000001", "file_000002"}));
}

// =============================================================================
// 5. Audio Similarity Detection
// =============================================================================
TEST_F(DuplicateDetectorTest, DetectsReencodedAudioViaFingerprintAndRejectsDifferentAudio) {
    if (!has_ffmpeg()) GTEST_SKIP() << "ffmpeg not available";

    const fs::path aud_wav = temp_dir / "track.wav";
    const fs::path aud_aac = temp_dir / "track.m4a";
    const fs::path aud_diff = temp_dir / "other.wav";

    // Generate a 4-second chord/modulated signal in WAV
    auto r1 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi",
        "-i", "aevalsrc='0.4*sin(2*PI*330*t)+0.3*sin(2*PI*554*t)+0.2*sin(2*PI*659*t)':s=22050:d=4",
        aud_wav.string()
    });
    ASSERT_EQ(r1.exit_code, 0);

    // Transcode to AAC M4A (different codec, lossy compression, different file size)
    auto r2 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-i", aud_wav.string(),
        "-c:a", "aac", "-b:a", "96k",
        aud_aac.string()
    });
    ASSERT_EQ(r2.exit_code, 0);

    // Generate a completely different 4-second audio signal (different frequencies)
    auto r3 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi",
        "-i", "aevalsrc='0.4*sin(2*PI*1100*t)+0.3*sin(2*PI*1850*t)+0.2*sin(2*PI*2400*t)':s=22050:d=4",
        aud_diff.string()
    });
    ASSERT_EQ(r3.exit_code, 0);

    auto inv = make_inventory({
        {"file_000001", aud_wav},
        {"file_000002", aud_aac},
        {"file_000003", aud_diff},
    });

    filededup::DetectorConfig cfg;
    cfg.threads = 2;
    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr, cfg);

    EXPECT_EQ(out.at("summary").at("exact_groups"), 0);
    EXPECT_EQ(out.at("summary").at("similar_audio_groups"), 1);
    ASSERT_EQ(out.at("duplicate_groups").size(), 1);

    const auto& grp = out["duplicate_groups"][0];
    EXPECT_EQ(grp.at("detection_type"), "similar_audio");
    EXPECT_FALSE(grp.at("auto_move_eligible").get<bool>());
    EXPECT_EQ(grp.at("files"), json::array({"file_000001", "file_000002"}));
    EXPECT_TRUE(grp.at("details").contains("fingerprint_similarity"));
    EXPECT_GE(grp.at("details").at("fingerprint_similarity").get<double>(), 0.85);
}

TEST_F(DuplicateDetectorTest, DetectsLongerVaryingMelodyViaChromaprint) {
    if (!has_ffmpeg()) GTEST_SKIP() << "ffmpeg not available";

    const fs::path melody_wav = temp_dir / "melody.wav";
    const fs::path melody_aac = temp_dir / "melody.m4a";
    const fs::path melody_other = temp_dir / "melody_other.wav";

    // 10-second time-varying arpeggio melody so Chromaprint has rich chroma transitions.
    auto r1 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi",
        "-i", "aevalsrc='0.4*sin(2*PI*(220+110*floor(mod(t*3,6)))*t)+0.25*sin(2*PI*(330+55*floor(mod(t*2,5)))*t)':s=22050:d=10",
        melody_wav.string()
    });
    ASSERT_EQ(r1.exit_code, 0);

    auto r2 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-i", melody_wav.string(),
        "-c:a", "aac", "-b:a", "96k",
        melody_aac.string()
    });
    ASSERT_EQ(r2.exit_code, 0);

    // Different 10-second descending/syncopated melody.
    auto r3 = filededup::run_process_binary({
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi",
        "-i", "aevalsrc='0.4*sin(2*PI*(880-90*floor(mod(t*4,7)))*t)+0.25*sin(2*PI*(520-40*floor(mod(t*5,4)))*t)':s=22050:d=10",
        melody_other.string()
    });
    ASSERT_EQ(r3.exit_code, 0);

    auto inv = make_inventory({
        {"file_000001", melody_wav},
        {"file_000002", melody_aac},
        {"file_000003", melody_other},
    });

    json out = filededup::DuplicateDetectorEngine::run(inv, nullptr);
    ASSERT_EQ(out.at("summary").at("similar_audio_groups"), 1);
    const auto& grp = out["duplicate_groups"][0];
    EXPECT_EQ(grp.at("matching_algorithm"), "chromaprint");
    EXPECT_EQ(grp.at("files"), json::array({"file_000001", "file_000002"}));
}

TEST_F(DuplicateDetectorTest, AudioMetadataFallbackMatchesNormalizedArtistTitle) {
    json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", (temp_dir / "song1.mp3").string()}, {"size_bytes", 3000000}},
            {{"file_id", "file_000002"}, {"path", (temp_dir / "song2.flac").string()}, {"size_bytes", 18000000}},
            {{"file_id", "file_000003"}, {"path", (temp_dir / "song3.mp3").string()}, {"size_bytes", 3100000}}
        })}
    };
    json meta = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"category", "audio"}, {"metadata", {
                {"duration_seconds", "210.2"}, {"audio_codec", "mp3"},
                {"title", "  Bohemian   Rhapsody "}, {"artist", "Queen"}
            }}},
            {{"file_id", "file_000002"}, {"category", "audio"}, {"metadata", {
                {"duration_seconds", "210.8"}, {"audio_codec", "flac"},
                {"title", "bohemian rhapsody"}, {"artist", "QUEEN"}
            }}},
            {{"file_id", "file_000003"}, {"category", "audio"}, {"metadata", {
                {"duration_seconds", "210.5"}, {"audio_codec", "mp3"},
                {"title", "Another Song"}, {"artist", "Queen"}
            }}}
        })}
    };

    filededup::DetectorConfig cfg;
    cfg.enable_exact = false;
    json out = filededup::DuplicateDetectorEngine::run(inv, meta, cfg);

    ASSERT_EQ(out.at("summary").at("similar_audio_groups"), 1);
    const auto& grp = out["duplicate_groups"][0];
    EXPECT_EQ(grp.at("matching_algorithm"), "metadata");
    EXPECT_EQ(grp.at("files"), json::array({"file_000001", "file_000002"}));
    EXPECT_TRUE(grp.at("details").at("metadata_match").at("title").get<bool>());
    EXPECT_TRUE(grp.at("details").at("metadata_match").at("artist").get<bool>());
}

TEST_F(DuplicateDetectorTest, IgnoresMetadataFileIdsThatPointAtDifferentPaths) {
    const fs::path img1 = temp_dir / "p1.bmp";
    const fs::path img2 = temp_dir / "p2.bmp";
    const fs::path img3 = temp_dir / "p3_small.bmp";
    write_bmp_24(img1, 128, 96, scene_landscape);
    fs::copy_file(img1, img2);
    write_bmp_24(img3, 64, 48, scene_landscape);

    const fs::path unrelated = temp_dir / "notes.txt";
    {
        std::ofstream ofs(unrelated);
        ofs << "not an image\n";
    }

    auto inv = make_inventory({
        {"file_000001", img1},
        {"file_000002", img2},
        {"file_000003", img3},
    });
    // Same file_ids as the images, but these records describe other files.
    // The resized BMP must stay an image; a document category must not stick.
    json meta = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", unrelated.string()}, {"category", "other"}, {"metadata", json::object()}},
            {{"file_id", "file_000002"}, {"path", unrelated.string()}, {"category", "other"}, {"metadata", json::object()}},
            {{"file_id", "file_000003"}, {"path", unrelated.string()}, {"category", "document"}, {"metadata", json::object()}}
        })}
    };

    json out = filededup::DuplicateDetectorEngine::run(inv, meta);
    EXPECT_EQ(out.at("summary").at("exact_groups"), 1);
    EXPECT_EQ(out.at("summary").at("similar_image_groups"), 1);

    // A path that is the same file, including a redundant "./", still applies.
    json matching_meta = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000003"},
             {"path", (img3.parent_path() / "." / img3.filename()).string()},
             {"category", "document"},
             {"metadata", json::object()}}
        })}
    };
    json suppressed = filededup::DuplicateDetectorEngine::run(inv, matching_meta);
    EXPECT_EQ(suppressed.at("summary").at("similar_image_groups"), 0);
}

// =============================================================================
// 6. CLI End-to-End Integration
// =============================================================================
TEST_F(DuplicateDetectorTest, CliEndToEndHelpExactOnlyAndFullRun) {
    const fs::path help_out = temp_dir / "help.txt";
    const std::string help_cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) + " --help > " +
                                 shell_quote(help_out.string());
    ASSERT_EQ(std::system(help_cmd.c_str()), 0);
    {
        std::ifstream hf(help_out);
        const std::string text((std::istreambuf_iterator<char>(hf)), {});
        EXPECT_NE(text.find("Usage: duplicate_detector"), std::string::npos);
        EXPECT_NE(text.find("--image-threshold"), std::string::npos);
    }

    const fs::path img1 = temp_dir / "p1.bmp";
    const fs::path img2 = temp_dir / "p2.bmp";
    const fs::path img3 = temp_dir / "p3_small.bmp";
    write_bmp_24(img1, 128, 96, scene_landscape);
    fs::copy_file(img1, img2);
    write_bmp_24(img3, 64, 48, scene_landscape);

    const fs::path inv_path = temp_dir / "inventory.json";
    const fs::path out_full = temp_dir / "duplicates_full.json";
    const fs::path out_exact = temp_dir / "duplicates_exact.json";
    {
        std::ofstream ofs(inv_path);
        ofs << make_inventory({
            {"file_000001", img1},
            {"file_000002", img2},
            {"file_000003", img3},
        }).dump(2);
    }

    // Full run
    const std::string cmd_full = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --storage json" +
        " --inventory " + shell_quote(inv_path.string()) +
        " --output " + shell_quote(out_full.string()) +
        " --threads 2";
    ASSERT_EQ(std::system(cmd_full.c_str()), 0);
    ASSERT_TRUE(fs::exists(out_full));
    {
        std::ifstream f(out_full);
        json manifest = json::parse(f);
        EXPECT_EQ(manifest.at("schema_version"), "1.0");
        EXPECT_EQ(manifest.at("tool"), "duplicate_detector");
        EXPECT_EQ(manifest.at("summary").at("exact_groups"), 1);
        EXPECT_EQ(manifest.at("summary").at("similar_image_groups"), 1);
    }

    // Exact-only run
    const std::string cmd_exact = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --storage json" +
        " --inventory " + shell_quote(inv_path.string()) +
        " --output " + shell_quote(out_exact.string()) +
        " --exact-only";
    ASSERT_EQ(std::system(cmd_exact.c_str()), 0);
    ASSERT_TRUE(fs::exists(out_exact));
    {
        std::ifstream f(out_exact);
        json manifest = json::parse(f);
        EXPECT_EQ(manifest.at("summary").at("exact_groups"), 1);
        EXPECT_EQ(manifest.at("summary").at("similar_image_groups"), 0);
    }
}

TEST_F(DuplicateDetectorTest, CliWritesProgressFileInJsonMode) {
    const fs::path file1 = temp_dir / "progress_a.txt";
    const fs::path file2 = temp_dir / "progress_b.txt";
    std::ofstream(file1) << "identical duplicate content";
    std::ofstream(file2) << "identical duplicate content";

    const fs::path inv_path = temp_dir / "progress_inventory.json";
    const fs::path out_path = temp_dir / "progress_duplicates.json";
    const fs::path progress_path = temp_dir / "detector_progress.json";
    {
        std::ofstream ofs(inv_path);
        ofs << make_inventory({
            {"file_000001", file1},
            {"file_000002", file2},
        }).dump(2);
    }

    const std::string cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --storage json --exact-only" +
        " --inventory " + shell_quote(inv_path.string()) +
        " --output " + shell_quote(out_path.string()) +
        " --progress-file " + shell_quote(progress_path.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    std::ifstream ifs(progress_path);
    ASSERT_TRUE(ifs.is_open());
    const json progress = json::parse(ifs);
    EXPECT_EQ(progress.at("schema_version"), "1.0");
    EXPECT_EQ(progress.at("tool"), "duplicate_detector");
    EXPECT_EQ(progress.at("status"), "completed");
    EXPECT_EQ(progress.at("groups_found"), 1);
    EXPECT_EQ(progress.at("errors"), 0);
    EXPECT_EQ(progress.at("counter_label"), "Detection Items Processed");
    EXPECT_TRUE(progress.at("items_total").is_null());
    EXPECT_EQ(progress.at("current_item"), "Detection complete");
    EXPECT_FALSE(progress.at("workflow_id").get<std::string>().empty());
    EXPECT_TRUE(progress.contains("started_at"));
    EXPECT_TRUE(progress.contains("updated_at"));
    EXPECT_TRUE(progress.contains("elapsed_seconds"));
}

TEST_F(DuplicateDetectorTest, CliProgressPreservesFinalLiveErrorCount) {
    const fs::path missing1 = temp_dir / "cli_missing1.dat";
    const fs::path missing2 = temp_dir / "cli_missing2.dat";
    const json inv = {
        {"schema_version", "1.0"},
        {"files", json::array({
            {{"file_id", "file_000001"}, {"path", missing1.string()}, {"size_bytes", 1024}},
            {{"file_id", "file_000002"}, {"path", missing2.string()}, {"size_bytes", 1024}}
        })}
    };
    const fs::path inv_path = temp_dir / "error_inventory.json";
    const fs::path out_path = temp_dir / "error_duplicates.json";
    const fs::path progress_path = temp_dir / "error_detector_progress.json";
    {
        std::ofstream ofs(inv_path);
        ofs << inv.dump(2);
    }

    const std::string cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --storage json --exact-only" +
        " --inventory " + shell_quote(inv_path.string()) +
        " --output " + shell_quote(out_path.string()) +
        " --progress-file " + shell_quote(progress_path.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    std::ifstream ifs(progress_path);
    ASSERT_TRUE(ifs.is_open());
    const json progress = json::parse(ifs);
    EXPECT_EQ(progress.at("status"), "completed_with_errors");
    EXPECT_EQ(progress.at("errors"), 2);
    EXPECT_EQ(progress.at("groups_found"), 0);
}

TEST_F(DuplicateDetectorTest, CliReportsFailedProgressWhenJsonOutputFlushFails) {
    const fs::path dev_full = "/dev/full";
    if (!fs::exists(dev_full)) GTEST_SKIP() << "/dev/full is unavailable";

    const fs::path inv_path = temp_dir / "flush_failure_inventory.json";
    std::ofstream(inv_path) << json{
        {"schema_version", "1.0"},
        {"files", json::array()},
    }.dump(2);
    const fs::path progress_path = temp_dir / "flush_failure_progress.json";
    const fs::path stderr_path = temp_dir / "flush_failure_stderr.txt";
    const std::string command = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --storage json --exact-only --inventory " + shell_quote(inv_path.string()) +
        " --output " + shell_quote(dev_full.string()) +
        " --progress-file " + shell_quote(progress_path.string()) +
        " 2> " + shell_quote(stderr_path.string());
    EXPECT_NE(std::system(command.c_str()), 0);

    std::ifstream progress_file(progress_path);
    ASSERT_TRUE(progress_file.is_open());
    const json progress = json::parse(progress_file);
    EXPECT_EQ(progress.at("status"), "failed");
    EXPECT_EQ(progress.at("current_item"), "Writing duplicate groups");
    EXPECT_EQ(progress.at("errors"), 1);
    EXPECT_EQ(progress.at("groups_found"), 0);

    std::ifstream stderr_file(stderr_path);
    const std::string stderr_text((std::istreambuf_iterator<char>(stderr_file)), {});
    EXPECT_NE(stderr_text.find("Failed writing output file"), std::string::npos);
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
TEST_F(DuplicateDetectorTest, LmdbDefaultModeFailsClearlyWhenCatalogMissingWithoutCreatingIt) {
    const fs::path missing_db = temp_dir / "missing_dup.lmdb";
    const std::string cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --db " + shell_quote(missing_db.string()) + " >/dev/null 2>&1";
    EXPECT_NE(std::system(cmd.c_str()), 0);
    EXPECT_FALSE(fs::exists(missing_db));
}

TEST_F(DuplicateDetectorTest, LmdbParityWithJsonForExactImageVideoAndAudio) {
    const fs::path img1 = temp_dir / "p1.bmp";
    const fs::path img2 = temp_dir / "p2.bmp";
    const fs::path img3 = temp_dir / "p3_small.bmp";
    const fs::path vid1 = temp_dir / "v1.mp4";
    const fs::path vid2 = temp_dir / "v2.mp4";
    const fs::path aud1 = temp_dir / "a1.mp3";
    const fs::path aud2 = temp_dir / "a2.mp3";

    write_bmp_24(img1, 128, 96, scene_landscape);
    fs::copy_file(img1, img2);
    write_bmp_24(img3, 64, 48, scene_landscape);
    // Metadata-only placeholder media files (no real streams to decode).
    std::ofstream(vid1, std::ios::binary) << "v1-data";
    std::ofstream(vid2, std::ios::binary) << "v2-diff";
    std::ofstream(aud1, std::ios::binary) << "a1-data";
    std::ofstream(aud2, std::ios::binary) << "a2-diff";

    const json inv = make_inventory({
        {"file_000001", img1},
        {"file_000002", img2},
        {"file_000003", img3},
        {"file_000004", vid1},
        {"file_000005", vid2},
        {"file_000006", aud1},
        {"file_000007", aud2},
    });
    const json meta = {
        {"schema_version", "1.0"},
        {"tool", "metadata_extractor"},
        {"files", json::array({
            {{"file_id", "file_000004"}, {"path", vid1.string()}, {"category", "video"},
             {"metadata", {{"duration_seconds", 45.0}, {"width", 1920}, {"height", 1080},
                           {"frame_rate", 30.0}, {"video_codec", "h264"}}}},
            {{"file_id", "file_000005"}, {"path", vid2.string()}, {"category", "video"},
             {"metadata", {{"duration_seconds", 45.5}, {"width", 1920}, {"height", 1080},
                           {"frame_rate", 30.0}, {"video_codec", "h264"}}}},
            {{"file_id", "file_000006"}, {"path", aud1.string()}, {"category", "audio"},
             {"metadata", {{"duration_seconds", 180.0}, {"title", "Midnight Song"},
                           {"artist", "The Testers"}, {"audio_codec", "mp3"}}}},
            {{"file_id", "file_000007"}, {"path", aud2.string()}, {"category", "audio"},
             {"metadata", {{"duration_seconds", 180.5}, {"title", "midnight song"},
                           {"artist", "The Testers"}, {"audio_codec", "flac"}}}},
        })}
    };

    const fs::path db = temp_dir / "parity.lmdb";
    filededup::CatalogConfig cat_cfg;
    cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db, cat_cfg));

    auto add_file = [&](const fs::path& p, filededup::FileCategory cat) {
        filededup::CatalogFileRecord r;
        r.path = p.string();
        r.size_bytes = fs::file_size(p);
        r.category = cat;
        auto id = store.upsert_file(r);
        EXPECT_TRUE(id.has_value());
        return id.value_or(0);
    };
    const uint64_t id_img1 = add_file(img1, filededup::FileCategory::Image);
    const uint64_t id_img2 = add_file(img2, filededup::FileCategory::Image);
    const uint64_t id_img3 = add_file(img3, filededup::FileCategory::Image);
    const uint64_t id_vid1 = add_file(vid1, filededup::FileCategory::Video);
    const uint64_t id_vid2 = add_file(vid2, filededup::FileCategory::Video);
    const uint64_t id_aud1 = add_file(aud1, filededup::FileCategory::Audio);
    const uint64_t id_aud2 = add_file(aud2, filededup::FileCategory::Audio);

    auto add_vid_meta = [&](uint64_t fid, double dur) {
        filededup::CatalogMediaMetadata m;
        m.file_id = fid;
        m.has_duration = true;
        m.duration_seconds = dur;
        m.width = 1920;
        m.height = 1080;
        m.has_frame_rate = true;
        m.frame_rate = 30.0;
        m.video_codec = "h264";
        ASSERT_TRUE(store.put_metadata(m));
    };
    add_vid_meta(id_vid1, 45.0);
    add_vid_meta(id_vid2, 45.5);

    auto add_aud_meta = [&](uint64_t fid, double dur, const std::string& title, const std::string& codec) {
        filededup::CatalogMediaMetadata m;
        m.file_id = fid;
        m.has_duration = true;
        m.duration_seconds = dur;
        m.title = title;
        m.artist = "The Testers";
        m.audio_codec = codec;
        ASSERT_TRUE(store.put_metadata(m));
    };
    add_aud_meta(id_aud1, 180.0, "Midnight Song", "mp3");
    add_aud_meta(id_aud2, 180.5, "midnight song", "flac");

    filededup::DetectorConfig cfg;
    cfg.threads = 2;
    const json json_res = filededup::DuplicateDetectorEngine::run(inv, meta, cfg);
    std::string lmdb_err;
    const json lmdb_res = filededup::DuplicateDetectorEngine::run(store, cfg, &lmdb_err);
    ASSERT_EQ(lmdb_res.at("status"), json_res.at("status")) << lmdb_err;

    EXPECT_EQ(lmdb_res.at("summary").at("exact_groups"), json_res.at("summary").at("exact_groups"));
    EXPECT_EQ(lmdb_res.at("summary").at("similar_image_groups"), json_res.at("summary").at("similar_image_groups"));
    EXPECT_EQ(lmdb_res.at("summary").at("similar_video_groups"), json_res.at("summary").at("similar_video_groups"));
    EXPECT_EQ(lmdb_res.at("summary").at("similar_audio_groups"), json_res.at("summary").at("similar_audio_groups"));
    EXPECT_EQ(lmdb_res.at("summary").at("total_groups"), 4u);

    auto canonical_groups = [](const json& manifest) {
        json groups = json::array();
        for (const auto& group : manifest.at("duplicate_groups")) {
            groups.push_back({
                {"detection_type", group.at("detection_type")},
                {"matching_algorithm", group.at("matching_algorithm")},
                {"confidence", group.at("confidence")},
                {"auto_move_eligible", group.at("auto_move_eligible")},
                {"files", group.at("files")},
            });
        }
        std::sort(groups.begin(), groups.end(), [](const json& a, const json& b) {
            return a.dump() < b.dump();
        });
        return groups;
    };
    EXPECT_EQ(canonical_groups(lmdb_res), canonical_groups(json_res));

    auto stored_img1 = store.get_file_by_id(id_img1);
    auto stored_img2 = store.get_file_by_id(id_img2);
    auto stored_img3 = store.get_file_by_id(id_img3);
    ASSERT_TRUE(stored_img1 && stored_img2 && stored_img3);
    EXPECT_TRUE(stored_img1->has_full_sha256);
    EXPECT_EQ(stored_img1->full_sha256, stored_img2->full_sha256);
    EXPECT_TRUE(stored_img1->has_phash && stored_img1->has_dhash);
    EXPECT_TRUE(stored_img3->has_phash && stored_img3->has_dhash);

    std::size_t persisted_groups = 0;
    store.for_each_duplicate_group([&](const filededup::CatalogDuplicateGroup&) {
        ++persisted_groups;
        return true;
    });
    EXPECT_EQ(persisted_groups, 4u);
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(DuplicateDetectorTest, LmdbRerunReusesCachedHashesAndReplacesGroupsCleanly) {
    const fs::path f1 = temp_dir / "dup1.bmp";
    const fs::path f2 = temp_dir / "dup2.bmp";
    write_bmp_24(f1, 64, 48, scene_landscape);
    fs::copy_file(f1, f2);

    const fs::path db = temp_dir / "rerun.lmdb";
    filededup::CatalogConfig cat_cfg;
    cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db, cat_cfg));

    filededup::CatalogFileRecord r1, r2;
    r1.path = f1.string(); r1.size_bytes = fs::file_size(f1); r1.category = filededup::FileCategory::Image;
    r2.path = f2.string(); r2.size_bytes = fs::file_size(f2); r2.category = filededup::FileCategory::Image;
    ASSERT_TRUE(store.upsert_file(r1).has_value());
    ASSERT_TRUE(store.upsert_file(r2).has_value());

    filededup::DetectorConfig cfg;
    const json run1 = filededup::DuplicateDetectorEngine::run(store, cfg);
    const json run2 = filededup::DuplicateDetectorEngine::run(store, cfg);
    EXPECT_EQ(run1.at("summary").at("exact_groups"), 1u);
    EXPECT_EQ(run2.at("summary").at("exact_groups"), 1u);

    std::size_t count = 0;
    store.for_each_duplicate_group([&](const filededup::CatalogDuplicateGroup&) {
        ++count;
        return true;
    });
    EXPECT_EQ(count, 1u);
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(DuplicateDetectorTest, LmdbMultiIndexHashingScalesTo10kSyntheticImages) {
    const fs::path db = temp_dir / "mih_10k.lmdb";
    filededup::CatalogConfig cat_cfg;
    cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db, cat_cfg));

    std::mt19937_64 rng(42);
    const std::size_t kTotal = 10000;
    const uint64_t base_a = 0x123456789ABCDEF0ULL;
    const uint64_t base_b = 0xFEDCBA9876543210ULL;

    // Plant 2 clusters of 2 images each with Hamming distances 5 and 8.
    auto flip_bits = [](uint64_t h, int count) {
        for (int i = 0; i < count; ++i) h ^= (1ULL << (i * 7));
        return h;
    };

    std::string err;
    ASSERT_TRUE(store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
        for (std::size_t i = 0; i < kTotal; ++i) {
            filededup::CatalogFileRecord r;
            r.path = "/synthetic/img_" + std::to_string(i) + ".jpg";
            r.size_bytes = 10000 + i;
            r.category = filededup::FileCategory::Image;
            r.has_phash = true;
            r.has_dhash = true;
            if (i == 100) { r.phash = base_a; r.dhash = base_a; }
            else if (i == 5100) { r.phash = flip_bits(base_a, 5); r.dhash = flip_bits(base_a, 5); }
            else if (i == 200) { r.phash = base_b; r.dhash = base_b; }
            else if (i == 7200) { r.phash = flip_bits(base_b, 8); r.dhash = flip_bits(base_b, 8); }
            else {
                r.phash = rng();
                r.dhash = rng();
            }
            if (batch.upsert_file(r, &err) == 0) return false;
        }
        return true;
    }, &err)) << err;

    filededup::DetectorConfig cfg;
    cfg.enable_exact = false;
    cfg.enable_image_similarity = true;
    cfg.enable_video_similarity = false;
    cfg.enable_audio_similarity = false;
    cfg.image_algorithm = "both";
    cfg.image_threshold = 8;
    cfg.image_dhash_threshold = 10;

    const auto t0 = std::chrono::steady_clock::now();
    const json res = filededup::DuplicateDetectorEngine::run(store, cfg, &err);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();

    EXPECT_EQ(res.at("status"), "completed") << err;
    EXPECT_EQ(res.at("summary").at("similar_image_groups"), 2u);
    EXPECT_LT(elapsed_ms, 5000) << "MIH took " << elapsed_ms << " ms";
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(DuplicateDetectorTest, LmdbDurationRangeWindowMatchesVideosSubQuadratically) {
    const fs::path db = temp_dir / "vid_window.lmdb";
    filededup::CatalogConfig cat_cfg;
    cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db, cat_cfg));

    const std::size_t kTotal = 2000;
    std::string err;
    ASSERT_TRUE(store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
        for (std::size_t i = 0; i < kTotal; ++i) {
            filededup::CatalogFileRecord r;
            r.path = "/synthetic/vid_" + std::to_string(i) + ".mp4";
            r.size_bytes = 50000 + i;
            r.category = filededup::FileCategory::Video;
            const uint64_t fid = batch.upsert_file(r, &err);
            if (fid == 0) return false;

            filededup::CatalogMediaMetadata m;
            m.file_id = fid;
            m.has_duration = true;
            m.duration_seconds = (i == 50 || i == 1550) ? 500.0 : static_cast<double>(10 + i * 10);
            m.width = 1920;
            m.height = 1080;
            m.has_frame_rate = true;
            m.frame_rate = 30.0;
            m.video_codec = "h264";
            if (!batch.put_metadata(m, &err)) return false;
        }
        return true;
    }, &err)) << err;

    filededup::DetectorConfig cfg;
    cfg.enable_exact = false;
    cfg.enable_image_similarity = false;
    cfg.enable_video_similarity = true;
    cfg.enable_audio_similarity = false;
    cfg.video_duration_tolerance_seconds = 1.0;
    cfg.video_duration_tolerance_ratio = 0.0;

    const auto t0 = std::chrono::steady_clock::now();
    const json res = filededup::DuplicateDetectorEngine::run(store, cfg, &err);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();

    EXPECT_EQ(res.at("status"), "completed") << err;
    EXPECT_EQ(res.at("summary").at("similar_video_groups"), 1u);
    EXPECT_LT(elapsed_ms, 5000) << "Video window matching took " << elapsed_ms << " ms";
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(DuplicateDetectorTest, LmdbEngineReportsLiveErrorCounts) {
    const fs::path missing1 = temp_dir / "lmdb_live_missing1.dat";
    const fs::path missing2 = temp_dir / "lmdb_live_missing2.dat";
    const fs::path db = temp_dir / "live_errors.lmdb";
    {
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db, cat_cfg));
        for (const auto& p : {missing1, missing2}) {
            filededup::CatalogFileRecord rec;
            rec.path = p.string();
            rec.size_bytes = 1024;
            rec.category = filededup::FileCategory::Other;
            ASSERT_TRUE(store.upsert_file(rec).has_value());
        }
    }

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    filededup::DetectorConfig cfg;
    cfg.enable_image_similarity = false;
    cfg.enable_video_similarity = false;
    cfg.enable_audio_similarity = false;
    std::vector<std::size_t> reported_counts;
    cfg.error_progress = [&](std::size_t count) { reported_counts.push_back(count); };
    std::string err;
    const json out = filededup::DuplicateDetectorEngine::run(store, cfg, &err);

    EXPECT_EQ(reported_counts, std::vector<std::size_t>({1, 2}));
    EXPECT_EQ(out.at("status"), "completed_with_errors");
    EXPECT_EQ(out.at("summary").at("errors"), 2);
    EXPECT_EQ(out.at("errors").size(), 2);
}

TEST_F(DuplicateDetectorTest, LmdbCliEndToEndRun) {
    const fs::path img1 = temp_dir / "c1.bmp";
    const fs::path img2 = temp_dir / "c2.bmp";
    const fs::path img3 = temp_dir / "c3_small.bmp";
    write_bmp_24(img1, 128, 96, scene_landscape);
    fs::copy_file(img1, img2);
    write_bmp_24(img3, 64, 48, scene_landscape);

    const fs::path db = temp_dir / "cli_m2.lmdb";
    {
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db, cat_cfg));
        for (const auto& p : {img1, img2, img3}) {
            filededup::CatalogFileRecord r;
            r.path = p.string();
            r.size_bytes = fs::file_size(p);
            r.category = filededup::FileCategory::Image;
            ASSERT_TRUE(store.upsert_file(r).has_value());
        }
    }

    const std::string cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --db " + shell_quote(db.string()) + " --threads 2";
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    filededup::CatalogStore store;
    ASSERT_TRUE(store.open(db));
    std::size_t exact = 0;
    std::size_t similar_img = 0;
    store.for_each_duplicate_group([&](const filededup::CatalogDuplicateGroup& g) {
        if (g.detection_type == filededup::DetectionType::Exact) ++exact;
        else if (g.detection_type == filededup::DetectionType::SimilarImage) ++similar_img;
        return true;
    });
    EXPECT_EQ(exact, 1u);
    EXPECT_EQ(similar_img, 1u);
    EXPECT_TRUE(store.check_integrity().ok);
}

TEST_F(DuplicateDetectorTest, LmdbCliWritesProgressFile) {
    const fs::path file1 = temp_dir / "lmdb_progress_a.txt";
    const fs::path file2 = temp_dir / "lmdb_progress_b.txt";
    std::ofstream(file1) << "identical LMDB duplicate content";
    std::ofstream(file2) << "identical LMDB duplicate content";

    const fs::path db = temp_dir / "progress_detector.lmdb";
    {
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        ASSERT_TRUE(store.open(db, cat_cfg));
        for (const auto& p : {file1, file2}) {
            filededup::CatalogFileRecord rec;
            rec.path = p.string();
            rec.size_bytes = fs::file_size(p);
            rec.category = filededup::FileCategory::Other;
            ASSERT_TRUE(store.upsert_file(rec).has_value());
        }
    }

    const fs::path progress_path = temp_dir / "lmdb_detector_progress.json";
    const std::string cmd = shell_quote(DUPLICATE_DETECTOR_EXECUTABLE) +
        " --db " + shell_quote(db.string()) +
        " --progress-file " + shell_quote(progress_path.string());
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    std::ifstream ifs(progress_path);
    ASSERT_TRUE(ifs.is_open());
    const json progress = json::parse(ifs);
    EXPECT_EQ(progress.at("tool"), "duplicate_detector");
    EXPECT_EQ(progress.at("status"), "completed");
    EXPECT_EQ(progress.at("groups_found"), 1);
    EXPECT_EQ(progress.at("errors"), 0);
    EXPECT_EQ(progress.at("current_item"), "Detection complete");
    EXPECT_TRUE(progress.at("items_total").is_null());
}
#endif

}  // namespace
