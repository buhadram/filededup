#pragma once

#include "hashing.hpp"
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace filededup {

std::string to_lower_ascii(std::string s);
std::string normalize_metadata_text(const std::string& s);
std::optional<double> parse_json_double(const nlohmann::json& j);
std::optional<int> parse_json_int(const nlohmann::json& j);
std::optional<double> parse_frame_rate(const nlohmann::json& j);

struct ProbedMediaInfo {
    bool valid = false;
    std::optional<double> duration_seconds;
    int width = 0;
    int height = 0;
    std::optional<double> frame_rate;
    std::string video_codec;
    std::string audio_codec;
    std::optional<int64_t> audio_bitrate;
    std::optional<int> sample_rate;
    bool has_video_stream = false;
    bool has_audio_stream = false;
    std::string title;
    std::string artist;
    std::string album;
};

// Invokes ffprobe to gather container, stream, and tag metadata when not already supplied.
ProbedMediaInfo probe_media_with_ffprobe(const std::filesystem::path& path);

struct AudioFingerprint {
    std::vector<uint32_t> chromaprint;
    std::vector<uint32_t> pcm_spectral;

    bool empty() const { return chromaprint.empty() && pcm_spectral.empty(); }
};

struct AudioFingerprintComparison {
    double similarity = 0.0;
    std::string algorithm;
};

// Extracts an audio fingerprint using ffmpeg chromaprint muxer with PCM spectral fallback.
AudioFingerprint extract_audio_fingerprint(const std::filesystem::path& path,
                                           int max_seconds = 120);

// Computes best shift-aligned bitwise similarity in [0.0, 1.0].
std::optional<AudioFingerprintComparison> compare_audio_fingerprints(
    const AudioFingerprint& a, const AudioFingerprint& b, int max_offset = 16);

// Computes PCM spectral fingerprint directly from 8kHz mono s16le samples (exposed for unit tests).
AudioFingerprint compute_pcm_spectral_fingerprint(const int16_t* samples,
                                                  std::size_t sample_count,
                                                  int sample_rate = 8000);

struct VideoFrameHashes {
    std::vector<uint64_t> phashes;
    std::vector<uint64_t> dhashes;

    bool empty() const { return phashes.empty(); }
};

// Extracts perceptual hashes from evenly spaced frames of a video using ffmpeg.
VideoFrameHashes extract_video_frame_hashes(const std::filesystem::path& path,
                                            std::optional<double> duration_seconds,
                                            int num_frames = 5);

// Returns minimum aligned average pHash Hamming distance across extracted video frames.
std::optional<double> compare_video_frame_hashes(const VideoFrameHashes& a,
                                                 const VideoFrameHashes& b);

// Image dimension / aspect ratio helper: relative difference |ar1 - ar2| / max(ar1, ar2).
double aspect_ratio_relative_diff(int w1, int h1, int w2, int h2);

}  // namespace filededup
