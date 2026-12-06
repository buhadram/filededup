#include "media_similarity.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace filededup {

namespace {

std::string get_tag_ci(const nlohmann::json& tags, const std::vector<std::string>& keys) {
    if (!tags.is_object()) return {};
    for (const auto& wanted : keys) {
        const std::string lw = to_lower_ascii(wanted);
        for (auto it = tags.begin(); it != tags.end(); ++it) {
            if (to_lower_ascii(it.key()) == lw && it.value().is_string()) {
                return it.value().get<std::string>();
            }
        }
    }
    return {};
}

// In-place radix-2 Cooley-Tukey FFT on power-of-two real/imag arrays.
void fft_radix2(std::vector<double>& re, std::vector<double>& im) {
    const std::size_t n = re.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    constexpr double kTwoPi = 6.28318530717958647692;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = -kTwoPi / static_cast<double>(len);
        const double wlen_re = std::cos(ang);
        const double wlen_im = std::sin(ang);
        for (std::size_t i = 0; i < n; i += len) {
            double w_re = 1.0, w_im = 0.0;
            const std::size_t half = len >> 1;
            for (std::size_t j = 0; j < half; ++j) {
                const double u_re = re[i + j];
                const double u_im = im[i + j];
                const double v_re = re[i + j + half] * w_re - im[i + j + half] * w_im;
                const double v_im = re[i + j + half] * w_im + im[i + j + half] * w_re;
                re[i + j] = u_re + v_re;
                im[i + j] = u_im + v_im;
                re[i + j + half] = u_re - v_re;
                im[i + j + half] = u_im - v_im;
                const double next_re = w_re * wlen_re - w_im * wlen_im;
                w_im = w_re * wlen_im + w_im * wlen_re;
                w_re = next_re;
            }
        }
    }
}

bool has_sufficient_chromaprint_entropy(const std::vector<uint32_t>& words) {
    if (words.size() < 24) return false;
    uint64_t total_ones = 0;
    uint64_t transitions = 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
        total_ones += static_cast<uint64_t>(std::popcount(words[i]));
        if (i > 0) {
            transitions += static_cast<uint64_t>(std::popcount(words[i] ^ words[i - 1]));
        }
    }
    const double total_bits = static_cast<double>(words.size()) * 32.0;
    const double one_ratio = static_cast<double>(total_ones) / total_bits;
    const double transition_ratio =
        static_cast<double>(transitions) / (static_cast<double>(words.size() - 1) * 32.0);
    return one_ratio >= 0.15 && one_ratio <= 0.85 && transition_ratio >= 0.05;
}

std::optional<double> compare_u32_fingerprints(const std::vector<uint32_t>& a,
                                               const std::vector<uint32_t>& b,
                                               int max_offset) {
    if (a.empty() || b.empty()) return std::nullopt;
    const int na = static_cast<int>(a.size());
    const int nb = static_cast<int>(b.size());
    const int min_len = std::min(na, nb);
    const int min_overlap = std::max(1, std::min(4, min_len));

    double best_sim = -1.0;
    const int eff_offset = std::min(max_offset, std::max(na, nb) - 1);
    for (int offset = -eff_offset; offset <= eff_offset; ++offset) {
        const int start_a = std::max(0, offset);
        const int start_b = std::max(0, -offset);
        const int overlap = std::min(na - start_a, nb - start_b);
        if (overlap < min_overlap) continue;

        uint64_t diff_bits = 0;
        for (int i = 0; i < overlap; ++i) {
            diff_bits += static_cast<uint64_t>(std::popcount(a[start_a + i] ^ b[start_b + i]));
        }
        const double total_bits = static_cast<double>(overlap) * 32.0;
        const double sim = 1.0 - (static_cast<double>(diff_bits) / total_bits);
        if (sim > best_sim) best_sim = sim;
    }
    if (best_sim < 0.0) return std::nullopt;
    return best_sim;
}

}  // namespace

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string normalize_metadata_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_space = true;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(static_cast<char>(std::tolower(c)));
            in_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::optional<double> parse_json_double(const nlohmann::json& j) {
    if (j.is_number()) return j.get<double>();
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s.empty()) return std::nullopt;
        try {
            std::size_t pos = 0;
            double v = std::stod(s, &pos);
            if (pos > 0 && std::isfinite(v)) return v;
        } catch (...) {
        }
    }
    return std::nullopt;
}

std::optional<int> parse_json_int(const nlohmann::json& j) {
    if (j.is_number_integer()) return j.get<int>();
    if (j.is_number_float()) return static_cast<int>(std::lround(j.get<double>()));
    if (j.is_string()) {
        try {
            std::size_t pos = 0;
            int v = std::stoi(j.get<std::string>(), &pos);
            if (pos > 0) return v;
        } catch (...) {
        }
    }
    return std::nullopt;
}

std::optional<double> parse_frame_rate(const nlohmann::json& j) {
    if (j.is_number()) {
        double v = j.get<double>();
        if (v > 0.0 && std::isfinite(v)) return v;
        return std::nullopt;
    }
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        const auto slash = s.find('/');
        if (slash != std::string::npos) {
            try {
                double num = std::stod(s.substr(0, slash));
                double den = std::stod(s.substr(slash + 1));
                if (den > 0.0 && num > 0.0) return num / den;
            } catch (...) {
                return std::nullopt;
            }
        } else {
            auto v = parse_json_double(j);
            if (v && *v > 0.0) return v;
        }
    }
    return std::nullopt;
}

ProbedMediaInfo probe_media_with_ffprobe(const std::filesystem::path& path) {
    ProbedMediaInfo info;
    if (!std::filesystem::exists(path)) return info;

    auto res = run_process_binary({
        "ffprobe", "-v", "error",
        "-print_format", "json",
        "-show_format", "-show_streams",
        path.string()
    });
    if (res.exit_code != 0 || res.stdout_data.empty()) return info;

    nlohmann::json ff;
    try {
        ff = nlohmann::json::parse(res.stdout_data.begin(), res.stdout_data.end());
    } catch (...) {
        return info;
    }
    if (!ff.is_object()) return info;
    info.valid = true;

    if (ff.contains("format") && ff["format"].is_object()) {
        const auto& fmt = ff["format"];
        if (fmt.contains("duration")) {
            info.duration_seconds = parse_json_double(fmt["duration"]);
        }
        if (fmt.contains("tags") && fmt["tags"].is_object()) {
            info.title = get_tag_ci(fmt["tags"], {"title"});
            info.artist = get_tag_ci(fmt["tags"], {"artist", "album_artist", "author", "composer"});
            info.album = get_tag_ci(fmt["tags"], {"album"});
        }
    }

    if (ff.contains("streams") && ff["streams"].is_array()) {
        for (const auto& s : ff["streams"]) {
            if (!s.is_object()) continue;
            const std::string ctype = s.value("codec_type", "");
            if (ctype == "video" && !info.has_video_stream) {
                // Skip attached cover art streams in audio files (disposition.attached_pic == 1).
                if (s.contains("disposition") && s["disposition"].is_object() &&
                    s["disposition"].value("attached_pic", 0) == 1) {
                    continue;
                }
                info.has_video_stream = true;
                if (s.contains("width")) info.width = parse_json_int(s["width"]).value_or(0);
                if (s.contains("height")) info.height = parse_json_int(s["height"]).value_or(0);
                if (s.contains("codec_name") && s["codec_name"].is_string()) {
                    info.video_codec = to_lower_ascii(s["codec_name"].get<std::string>());
                }
                if (s.contains("avg_frame_rate")) {
                    info.frame_rate = parse_frame_rate(s["avg_frame_rate"]);
                }
                if (!info.frame_rate && s.contains("r_frame_rate")) {
                    info.frame_rate = parse_frame_rate(s["r_frame_rate"]);
                }
                if (!info.duration_seconds && s.contains("duration")) {
                    info.duration_seconds = parse_json_double(s["duration"]);
                }
            } else if (ctype == "audio" && !info.has_audio_stream) {
                info.has_audio_stream = true;
                if (s.contains("codec_name") && s["codec_name"].is_string()) {
                    info.audio_codec = to_lower_ascii(s["codec_name"].get<std::string>());
                }
                if (s.contains("bit_rate")) {
                    if (auto br = parse_json_double(s["bit_rate"])) {
                        info.audio_bitrate = static_cast<int64_t>(*br);
                    }
                }
                if (s.contains("sample_rate")) {
                    info.sample_rate = parse_json_int(s["sample_rate"]);
                }
                if (!info.duration_seconds && s.contains("duration")) {
                    info.duration_seconds = parse_json_double(s["duration"]);
                }
                if (s.contains("tags") && s["tags"].is_object()) {
                    if (info.title.empty()) info.title = get_tag_ci(s["tags"], {"title"});
                    if (info.artist.empty()) info.artist = get_tag_ci(s["tags"], {"artist", "album_artist"});
                    if (info.album.empty()) info.album = get_tag_ci(s["tags"], {"album"});
                }
            }
        }
    }

    return info;
}

AudioFingerprint compute_pcm_spectral_fingerprint(const int16_t* samples,
                                                  std::size_t sample_count,
                                                  int sample_rate) {
    AudioFingerprint fp;
    if (!samples || sample_count < 512 || sample_rate <= 0) return fp;

    constexpr std::size_t kFftSize = 512;   // 64ms @ 8kHz (~15.6 Hz/bin)
    constexpr std::size_t kHopSize = 256;   // 32ms hop
    if (sample_count < kFftSize) return fp;

    // 17 contiguous log-spaced frequency bands spanning [60 Hz, min(3800 Hz, 0.48*sr)].
    constexpr int kNumBands = 17;
    std::array<std::size_t, kNumBands + 1> band_bins{};
    constexpr double kMinFreq = 60.0;
    const double max_freq = std::min(3800.0, static_cast<double>(sample_rate) * 0.48);
    const double ratio = max_freq / kMinFreq;
    const double bin_hz = static_cast<double>(sample_rate) / static_cast<double>(kFftSize);
    for (int b = 0; b <= kNumBands; ++b) {
        const double f = kMinFreq * std::pow(ratio, static_cast<double>(b) / static_cast<double>(kNumBands));
        std::size_t bin = static_cast<std::size_t>(std::lround(f / bin_hz));
        bin = std::clamp<std::size_t>(bin, 1, kFftSize / 2 - 1);
        if (b > 0 && bin <= band_bins[b - 1]) {
            bin = std::min<std::size_t>(kFftSize / 2 - 1, band_bins[b - 1] + 1);
        }
        band_bins[b] = bin;
    }

    std::array<double, kFftSize> hann{};
    for (std::size_t i = 0; i < kFftSize; ++i) {
        hann[i] = 0.5 * (1.0 - std::cos((2.0 * 3.14159265358979323846 * static_cast<double>(i)) /
                                        static_cast<double>(kFftSize - 1)));
    }

    std::vector<double> re(kFftSize);
    std::vector<double> im(kFftSize);
    for (std::size_t start = 0; start + kFftSize <= sample_count; start += kHopSize) {
        double rms_sq = 0.0;
        for (std::size_t i = 0; i < kFftSize; ++i) {
            const double norm = static_cast<double>(samples[start + i]) / 32768.0;
            rms_sq += norm * norm;
            re[i] = norm * hann[i];
            im[i] = 0.0;
        }
        // Skip essentially silent frames so encoder padding does not affect alignment.
        if (rms_sq / static_cast<double>(kFftSize) < 1e-6) continue;

        fft_radix2(re, im);

        std::array<double, kNumBands> energies{};
        double mean_energy = 0.0;
        for (int b = 0; b < kNumBands; ++b) {
            double power_sum = 0.0;
            const std::size_t b0 = band_bins[b];
            const std::size_t b1 = std::max(b0 + 1, band_bins[b + 1]);
            for (std::size_t bin = b0; bin < b1 && bin < kFftSize / 2; ++bin) {
                power_sum += re[bin] * re[bin] + im[bin] * im[bin];
            }
            energies[b] = std::log1p(power_sum / static_cast<double>(b1 - b0));
            mean_energy += energies[b];
        }
        mean_energy /= static_cast<double>(kNumBands);

        uint32_t word = 0;
        for (int b = 0; b < 16; ++b) {
            if (energies[b] > energies[b + 1]) {
                word |= (uint32_t(1) << b);
            }
            if (energies[b] > mean_energy) {
                word |= (uint32_t(1) << (16 + b));
            }
        }
        fp.pcm_spectral.push_back(word);
    }

    return fp;
}

AudioFingerprint extract_audio_fingerprint(const std::filesystem::path& path, int max_seconds) {
    AudioFingerprint fp;
    if (!std::filesystem::exists(path)) return fp;

    // 1. Primary: Chromaprint raw fingerprint via ffmpeg.
    auto cp = run_process_binary({
        "ffmpeg", "-v", "error", "-nostdin",
        "-i", path.string(),
        "-vn", "-t", std::to_string(max_seconds),
        "-f", "chromaprint", "-fp_format", "raw",
        "pipe:1"
    });
    if (cp.exit_code == 0 && cp.stdout_data.size() >= 4 * sizeof(uint32_t)) {
        const std::size_t count = cp.stdout_data.size() / sizeof(uint32_t);
        fp.chromaprint.resize(count);
        std::memcpy(fp.chromaprint.data(), cp.stdout_data.data(), count * sizeof(uint32_t));
    }

    // 2. Fallback / supplement for short or low-entropy clips (where Chromaprint is too short or flat).
    if (!has_sufficient_chromaprint_entropy(fp.chromaprint)) {
        auto pcm = run_process_binary({
            "ffmpeg", "-v", "error", "-nostdin",
            "-i", path.string(),
            "-vn", "-t", std::to_string(max_seconds),
            "-ac", "1", "-ar", "8000",
            "-f", "s16le", "pipe:1"
        });
        if (pcm.exit_code == 0 && pcm.stdout_data.size() >= 512 * sizeof(int16_t)) {
            const std::size_t sample_count = pcm.stdout_data.size() / sizeof(int16_t);
            std::vector<int16_t> samples(sample_count);
            std::memcpy(samples.data(), pcm.stdout_data.data(), sample_count * sizeof(int16_t));
            auto pcm_fp = compute_pcm_spectral_fingerprint(samples.data(), samples.size(), 8000);
            fp.pcm_spectral = std::move(pcm_fp.pcm_spectral);
        }
    }

    return fp;
}

std::optional<AudioFingerprintComparison> compare_audio_fingerprints(
    const AudioFingerprint& a, const AudioFingerprint& b, int max_offset) {
    if (has_sufficient_chromaprint_entropy(a.chromaprint) &&
        has_sufficient_chromaprint_entropy(b.chromaprint)) {
        if (auto sim = compare_u32_fingerprints(a.chromaprint, b.chromaprint, max_offset)) {
            return AudioFingerprintComparison{*sim, "chromaprint"};
        }
    }
    if (!a.pcm_spectral.empty() && !b.pcm_spectral.empty()) {
        if (auto sim = compare_u32_fingerprints(a.pcm_spectral, b.pcm_spectral, max_offset)) {
            return AudioFingerprintComparison{*sim, "pcm_spectral_fp"};
        }
    }
    return std::nullopt;
}

VideoFrameHashes extract_video_frame_hashes(const std::filesystem::path& path,
                                            std::optional<double> duration_seconds,
                                            int num_frames) {
    VideoFrameHashes out;
    if (!std::filesystem::exists(path) || num_frames <= 0) return out;

    auto append_frames_from_raw = [&](const std::vector<uint8_t>& raw) {
        const std::size_t frame_bytes = 32 * 32;
        const std::size_t count = raw.size() / frame_bytes;
        uint8_t gray9x8[9 * 8];
        for (std::size_t i = 0; i < count; ++i) {
            const uint8_t* frame = raw.data() + i * frame_bytes;
            downsample_gray_area(frame, 32, 32, gray9x8, 9, 8);
            out.phashes.push_back(compute_phash_from_gray32(frame));
            out.dhashes.push_back(compute_dhash_from_gray9x8(gray9x8));
        }
    };

    if (duration_seconds && *duration_seconds > 30.0) {
        // Fast input seeking for long videos avoids decoding the entire file.
        for (int k = 0; k < num_frames; ++k) {
            const double frac = (num_frames == 1)
                                    ? 0.5
                                    : (0.15 + 0.70 * static_cast<double>(k) / static_cast<double>(num_frames - 1));
            std::ostringstream ts;
            ts << std::fixed << std::setprecision(3) << (*duration_seconds * frac);
            auto res = run_process_binary({
                "ffmpeg", "-v", "error", "-nostdin",
                "-ss", ts.str(),
                "-i", path.string(),
                "-frames:v", "1",
                "-vf", "scale=32:32:flags=area,format=gray",
                "-f", "rawvideo", "pipe:1"
            });
            if (res.exit_code == 0 && res.stdout_data.size() >= 32 * 32) {
                append_frames_from_raw(res.stdout_data);
            }
        }
        return out;
    }

    // For short/medium videos (<= 30s), decode in a single pass with evenly spaced fps sampling
    // so frame timestamps remain consistent across different codecs and GOP structures.
    std::string vf;
    if (duration_seconds && *duration_seconds > 0.1) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(4)
            << "fps=" << (static_cast<double>(num_frames) / (*duration_seconds))
            << ",scale=32:32:flags=area,format=gray";
        vf = oss.str();
    } else {
        vf = "fps=1,scale=32:32:flags=area,format=gray";
    }

    auto res = run_process_binary({
        "ffmpeg", "-v", "error", "-nostdin",
        "-i", path.string(),
        "-vf", vf,
        "-frames:v", std::to_string(num_frames),
        "-f", "rawvideo", "pipe:1"
    });
    if (res.exit_code == 0 && res.stdout_data.size() >= 32 * 32) {
        append_frames_from_raw(res.stdout_data);
        return out;
    }

    // Fallback: grab first N frames directly (e.g., ultra-short clips).
    auto fallback = run_process_binary({
        "ffmpeg", "-v", "error", "-nostdin",
        "-i", path.string(),
        "-vf", "scale=32:32:flags=area,format=gray",
        "-frames:v", std::to_string(num_frames),
        "-f", "rawvideo", "pipe:1"
    });
    if (fallback.exit_code == 0 && fallback.stdout_data.size() >= 32 * 32) {
        append_frames_from_raw(fallback.stdout_data);
    }
    return out;
}

std::optional<double> compare_video_frame_hashes(const VideoFrameHashes& a,
                                                 const VideoFrameHashes& b) {
    if (a.phashes.empty() || b.phashes.empty()) return std::nullopt;
    const int na = static_cast<int>(a.phashes.size());
    const int nb = static_cast<int>(b.phashes.size());
    const int min_len = std::min(na, nb);
    const int max_shift = (min_len >= 4) ? 1 : 0;

    double best_avg_dist = 1e9;
    for (int shift = -max_shift; shift <= max_shift; ++shift) {
        const int sa = std::max(0, shift);
        const int sb = std::max(0, -shift);
        const int overlap = std::min(na - sa, nb - sb);
        if (overlap <= 0) continue;

        double total_dist = 0.0;
        for (int i = 0; i < overlap; ++i) {
            total_dist += static_cast<double>(hamming_distance(a.phashes[sa + i], b.phashes[sb + i]));
        }
        const double avg_dist = total_dist / static_cast<double>(overlap);
        if (avg_dist < best_avg_dist) best_avg_dist = avg_dist;
    }
    return best_avg_dist;
}

double aspect_ratio_relative_diff(int w1, int h1, int w2, int h2) {
    if (w1 <= 0 || h1 <= 0 || w2 <= 0 || h2 <= 0) return 0.0;
    const double ar1 = static_cast<double>(w1) / static_cast<double>(h1);
    const double ar2 = static_cast<double>(w2) / static_cast<double>(h2);
    const double denom = std::max(ar1, ar2);
    if (denom <= 0.0) return 0.0;
    return std::abs(ar1 - ar2) / denom;
}

}  // namespace filededup
