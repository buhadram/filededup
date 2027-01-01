#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <string>

namespace filededup {

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
class CatalogStore;
#endif

struct DetectorConfig {
    std::size_t threads = 0;  // 0 = auto (hardware_concurrency)

    // Stage toggles
    bool enable_exact = true;
    bool enable_image_similarity = true;
    bool enable_video_similarity = true;
    bool enable_audio_similarity = true;

    // Exact hashing optimization
    std::size_t partial_hash_chunk_bytes = 65536;  // 64 KiB head + 64 KiB tail

    // Image similarity settings
    std::string image_algorithm = "both";  // "both", "phash", "dhash"
    int image_threshold = 8;               // max pHash Hamming distance (0..64)
    int image_dhash_threshold = 10;        // max dHash Hamming distance (0..64)
    double image_aspect_tolerance = 0.15;  // max relative aspect ratio diff

    // Video similarity settings
    double video_duration_tolerance_seconds = 2.0;
    double video_duration_tolerance_ratio = 0.05;
    int video_frames = 5;
    int video_frame_threshold = 10;        // max average frame pHash Hamming distance
    bool video_audio_fp = true;

    // Audio similarity settings
    double audio_duration_tolerance_seconds = 2.0;
    double audio_duration_tolerance_ratio = 0.05;
    double audio_fp_threshold = 0.85;      // min normalized bitwise similarity (0..1)

    // Optional live error notification, called after each error is appended.
    // Calls are serialized by the engine's error mutex and receive the current
    // cumulative error count. Monitoring callbacks must not affect detection.
    std::function<void(std::size_t error_count)> error_progress;

    // Optional upstream paths recorded in output manifest
    std::string inventory_source;
    std::string metadata_source;
};

class DuplicateDetectorEngine {
public:
    static nlohmann::json run(const nlohmann::json& inventory_manifest,
                              const nlohmann::json& metadata_manifest,
                              const DetectorConfig& config = DetectorConfig{});

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
    // LMDB-backed duplicate detection: reads from by_size/files/metadata/fingerprints,
    // persists newly computed hashes/pHashes/dHashes/fingerprints, replaces dup_groups,
    // logs errors, and returns a summary JSON manifest matching the JSON overload shape.
    static nlohmann::json run(CatalogStore& store,
                              const DetectorConfig& config = DetectorConfig{},
                              std::string* error_out = nullptr);
#endif
};

}  // namespace filededup
