#include "duplicate_detector_engine.hpp"

#include "hashing.hpp"
#include "media_similarity.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace filededup {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::string utc_now_iso8601() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

double round4(double v) {
    return std::round(v * 10000.0) / 10000.0;
}

std::string format_group_id(int gid) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "dup_%06d", gid);
    return buf;
}

bool is_image_ext(const std::string& ext) {
    static const std::set<std::string> kExts = {
        ".jpg", ".jpeg", ".png", ".tif", ".tiff", ".heic", ".heif",
        ".webp", ".bmp", ".gif", ".ppm", ".pgm", ".avif"
    };
    return kExts.count(ext) > 0;
}

bool is_video_ext(const std::string& ext) {
    static const std::set<std::string> kExts = {
        ".mp4", ".mov", ".mkv", ".avi", ".webm", ".m4v",
        ".wmv", ".flv", ".mpeg", ".mpg", ".mts", ".m2ts"
    };
    return kExts.count(ext) > 0;
}

bool is_audio_ext(const std::string& ext) {
    static const std::set<std::string> kExts = {
        ".mp3", ".flac", ".wav", ".aac", ".m4a", ".ogg",
        ".opus", ".wma", ".aiff", ".aif"
    };
    return kExts.count(ext) > 0;
}

// file_id is only unique within one scan. A metadata manifest from another
// inventory can reuse the same ids for different files, so a path (when present)
// must identify the inventory file before its category or tags are trusted.
bool metadata_record_matches_file(const json& meta, const std::string& inventory_path) {
    if (!meta.is_object() || !meta.contains("path") || !meta["path"].is_string()) return true;
    const std::string meta_path = meta["path"].get<std::string>();
    if (meta_path.empty()) return true;

    const fs::path inventory(inventory_path);
    const fs::path recorded(meta_path);
    std::error_code exists_a;
    std::error_code exists_b;
    if (fs::exists(inventory, exists_a) && fs::exists(recorded, exists_b)) {
        std::error_code canon_a;
        std::error_code canon_b;
        const fs::path ca = fs::weakly_canonical(inventory, canon_a);
        const fs::path cb = fs::weakly_canonical(recorded, canon_b);
        if (!canon_a && !canon_b) return ca == cb;
    }

    auto normalize = [](const fs::path& p) {
        std::error_code ec;
        fs::path abs = fs::absolute(p, ec);
        if (ec) abs = p;
        return abs.lexically_normal();
    };
    return normalize(inventory) == normalize(recorded);
}

struct DisjointSet {
    std::vector<std::size_t> parent;

    explicit DisjointSet(std::size_t n) : parent(n) {
        std::iota(parent.begin(), parent.end(), 0);
    }

    std::size_t find(std::size_t x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }

    void unite(std::size_t a, std::size_t b) {
        a = find(a);
        b = find(b);
        if (a == b) return;
        if (a < b) parent[b] = a;
        else parent[a] = b;
    }
};

struct FileRecord {
    std::string file_id;
    std::string path;
    std::string extension;  // lowercase
    std::string category;   // image, video, audio, document, other
    std::optional<std::uint64_t> size_bytes;
    std::string sha256;
    json meta_record;       // full entry from file_metadata.json (if present)
};

struct ErrorEntry {
    std::string file_id;
    std::string path;
    std::string stage;
    std::string message;
};

struct ImageFeatures {
    std::size_t file_idx = 0;
    bool valid = false;
    uint64_t phash = 0;
    uint64_t dhash = 0;
    int width = 0;
    int height = 0;
};

struct VideoFeatures {
    std::size_t file_idx = 0;
    std::optional<double> duration_seconds;
    int width = 0;
    int height = 0;
    std::optional<double> frame_rate;
    std::string video_codec;
    std::string audio_codec;
    bool has_audio_stream = true;  // assume possible until ffprobe says otherwise
    VideoFrameHashes frames;
    AudioFingerprint audio_fp;
};

struct AudioFeatures {
    std::size_t file_idx = 0;
    std::optional<double> duration_seconds;
    std::string audio_codec;
    std::optional<int64_t> audio_bitrate;
    std::optional<int> sample_rate;
    std::string raw_title;
    std::string raw_artist;
    std::string raw_album;
    std::string norm_title;
    std::string norm_artist;
    std::string norm_album;
    AudioFingerprint fp;
};

bool durations_compatible(std::optional<double> d1, std::optional<double> d2,
                          double tol_sec, double tol_ratio) {
    if (!d1 || !d2) return true;
    const double diff = std::abs(*d1 - *d2);
    const double max_d = std::max(*d1, *d2);
    const double limit = std::max(tol_sec, max_d * tol_ratio);
    return diff <= limit;
}

std::string get_string_field(const json& obj, const std::vector<std::string>& keys) {
    if (!obj.is_object()) return {};
    for (const auto& k : keys) {
        if (obj.contains(k) && obj[k].is_string()) {
            return obj[k].get<std::string>();
        }
    }
    return {};
}

std::string get_ffprobe_tag(const json& meta_rec, const std::vector<std::string>& keys) {
    if (!meta_rec.is_object() || !meta_rec.contains("ffprobe") || !meta_rec["ffprobe"].is_object()) {
        return {};
    }
    const auto& ff = meta_rec["ffprobe"];
    auto search_tags = [&](const json& tags) -> std::string {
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
    };
    if (ff.contains("format") && ff["format"].is_object() && ff["format"].contains("tags")) {
        auto v = search_tags(ff["format"]["tags"]);
        if (!v.empty()) return v;
    }
    if (ff.contains("streams") && ff["streams"].is_array()) {
        for (const auto& s : ff["streams"]) {
            if (s.is_object() && s.contains("tags")) {
                auto v = search_tags(s["tags"]);
                if (!v.empty()) return v;
            }
        }
    }
    return {};
}

}  // namespace

json DuplicateDetectorEngine::run(const json& inventory_manifest,
                                  const json& metadata_manifest,
                                  const DetectorConfig& config) {
    const std::size_t num_threads = (config.threads > 0)
                                        ? config.threads
                                        : std::max<std::size_t>(1, std::thread::hardware_concurrency());

    // Index metadata records by file_id for O(1) lookup.
    std::unordered_map<std::string, json> meta_by_id;
    if (metadata_manifest.is_object() && metadata_manifest.contains("files") &&
        metadata_manifest["files"].is_array()) {
        for (const auto& rec : metadata_manifest["files"]) {
            if (rec.is_object() && rec.contains("file_id") && rec["file_id"].is_string()) {
                meta_by_id[rec["file_id"].get<std::string>()] = rec;
            }
        }
    }

    std::vector<FileRecord> files;
    if (inventory_manifest.is_object() && inventory_manifest.contains("files") &&
        inventory_manifest["files"].is_array()) {
        files.reserve(inventory_manifest["files"].size());
        for (const auto& f : inventory_manifest["files"]) {
            if (!f.is_object() || !f.contains("file_id") || !f.contains("path")) continue;
            if (!f["file_id"].is_string() || !f["path"].is_string()) continue;

            FileRecord rec;
            rec.file_id = f["file_id"].get<std::string>();
            rec.path = f["path"].get<std::string>();
            rec.extension = to_lower_ascii(fs::path(rec.path).extension().string());

            if (f.contains("sha256") && f["sha256"].is_string()) {
                std::string candidate = to_lower_ascii(f["sha256"].get<std::string>());
                if (is_valid_sha256_hex(candidate)) {
                    rec.sha256 = std::move(candidate);
                }
            }

            std::error_code ec;
            if (fs::exists(rec.path, ec) && !ec) {
                auto sz = fs::file_size(rec.path, ec);
                if (!ec) rec.size_bytes = static_cast<std::uint64_t>(sz);
            }
            if (!rec.size_bytes && f.contains("size_bytes") && f["size_bytes"].is_number_integer()) {
                auto sz = f["size_bytes"].get<int64_t>();
                if (sz >= 0) rec.size_bytes = static_cast<std::uint64_t>(sz);
            }

            auto mit = meta_by_id.find(rec.file_id);
            if (mit != meta_by_id.end() && metadata_record_matches_file(mit->second, rec.path)) {
                rec.meta_record = mit->second;
                if (rec.meta_record.contains("category") && rec.meta_record["category"].is_string()) {
                    rec.category = to_lower_ascii(rec.meta_record["category"].get<std::string>());
                }
            }
            if (rec.category.empty() || rec.category == "other") {
                if (is_image_ext(rec.extension)) rec.category = "image";
                else if (is_video_ext(rec.extension)) rec.category = "video";
                else if (is_audio_ext(rec.extension)) rec.category = "audio";
                else if (rec.category.empty()) rec.category = "other";
            }

            files.push_back(std::move(rec));
        }
    }

    // Sort by file_id for deterministic execution and output ordering.
    std::sort(files.begin(), files.end(), [](const FileRecord& a, const FileRecord& b) {
        return a.file_id < b.file_id;
    });

    std::vector<ErrorEntry> errors;
    std::mutex errors_mutex;
    auto record_error = [&](const FileRecord& rec, const std::string& stage, const std::string& msg) {
        std::lock_guard<std::mutex> lock(errors_mutex);
        errors.push_back(ErrorEntry{rec.file_id, rec.path, stage, msg});
    };

    // Exact-content equivalence tracking so similarity passes avoid redundant work on byte-identical copies
    // and never emit pure exact-duplicate clusters as redundant similarity groups.
    std::vector<std::size_t> exact_rep(files.size());
    std::iota(exact_rep.begin(), exact_rep.end(), 0);
    std::unordered_map<std::size_t, std::vector<std::size_t>> exact_members;
    for (std::size_t i = 0; i < files.size(); ++i) {
        exact_members[i] = {i};
    }

    auto expand_cluster_ids = [&](const std::vector<std::size_t>& rep_indices) {
        std::vector<std::string> ids;
        for (std::size_t rep : rep_indices) {
            auto it = exact_members.find(rep);
            if (it != exact_members.end()) {
                for (std::size_t idx : it->second) ids.push_back(files[idx].file_id);
            } else {
                ids.push_back(files[rep].file_id);
            }
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        return ids;
    };

    json groups = json::array();
    int next_gid = 1;
    std::size_t zero_byte_skipped = 0;
    std::size_t exact_group_count = 0;
    std::size_t similar_image_count = 0;
    std::size_t similar_video_count = 0;
    std::size_t similar_audio_count = 0;

    // =========================================================================
    // Stage A: Exact duplicate detection (size grouping -> partial hash -> full SHA-256)
    // =========================================================================
    if (config.enable_exact) {
        std::map<std::uint64_t, std::vector<std::size_t>> by_size;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (!files[i].size_bytes) {
                record_error(files[i], "exact_size", "File size unavailable or file does not exist");
                continue;
            }
            if (*files[i].size_bytes == 0) {
                ++zero_byte_skipped;
                continue;
            }
            by_size[*files[i].size_bytes].push_back(i);
        }

        // 1. Collect candidates eligible for fast partial-hash prefiltering (> 2 * chunk_bytes).
        std::vector<std::size_t> partial_candidates;
        std::vector<std::size_t> direct_full_candidates;
        std::map<std::uint64_t, bool> bucket_has_cached_sha;

        for (const auto& [sz, indices] : by_size) {
            if (indices.size() < 2) continue;
            bool has_cached = false;
            for (std::size_t idx : indices) {
                if (!files[idx].sha256.empty()) has_cached = true;
            }
            bucket_has_cached_sha[sz] = has_cached;

            const bool use_partial = (!has_cached) && (sz > config.partial_hash_chunk_bytes * 2);
            for (std::size_t idx : indices) {
                if (!files[idx].sha256.empty()) continue;
                if (use_partial) partial_candidates.push_back(idx);
                else direct_full_candidates.push_back(idx);
            }
        }

        // Run partial SHA-256 in parallel for large same-size candidates.
        std::vector<std::optional<std::string>> partial_hashes(partial_candidates.size());
        parallel_for(partial_candidates.size(), num_threads, [&](std::size_t k) {
            const std::size_t idx = partial_candidates[k];
            std::string err;
            auto h = sha256_file_partial(files[idx].path, *files[idx].size_bytes,
                                         config.partial_hash_chunk_bytes, &err);
            if (!h) {
                record_error(files[idx], "exact_partial_hash", err);
            } else {
                partial_hashes[k] = std::move(h);
            }
        });

        // Promote only partial-hash collisions to full SHA-256.
        std::map<std::pair<std::uint64_t, std::string>, std::vector<std::size_t>> by_partial;
        for (std::size_t k = 0; k < partial_candidates.size(); ++k) {
            if (!partial_hashes[k]) continue;
            const std::size_t idx = partial_candidates[k];
            by_partial[{*files[idx].size_bytes, *partial_hashes[k]}].push_back(idx);
        }

        std::vector<std::size_t> full_candidates = std::move(direct_full_candidates);
        for (const auto& [key, grp] : by_partial) {
            if (grp.size() >= 2) {
                full_candidates.insert(full_candidates.end(), grp.begin(), grp.end());
            }
        }

        // Run full SHA-256 in parallel using 256 KiB buffered reads.
        std::vector<std::optional<std::string>> full_hashes(full_candidates.size());
        parallel_for(full_candidates.size(), num_threads, [&](std::size_t k) {
            const std::size_t idx = full_candidates[k];
            std::string err;
            auto h = sha256_file_full(files[idx].path, &err);
            if (!h) {
                record_error(files[idx], "exact_hash", err);
            } else {
                full_hashes[k] = std::move(h);
            }
        });

        for (std::size_t k = 0; k < full_candidates.size(); ++k) {
            if (full_hashes[k]) {
                files[full_candidates[k]].sha256 = std::move(*full_hashes[k]);
            }
        }

        // Group exact duplicates by (size, sha256) in deterministic order.
        std::map<std::pair<std::uint64_t, std::string>, std::vector<std::size_t>> exact_buckets;
        for (const auto& [sz, indices] : by_size) {
            if (indices.size() < 2) continue;
            for (std::size_t idx : indices) {
                if (!files[idx].sha256.empty()) {
                    exact_buckets[{sz, files[idx].sha256}].push_back(idx);
                }
            }
        }

        // Collect exact groups and sort by first file_id for clean deterministic IDs.
        struct ExactGroupData {
            std::uint64_t size_bytes;
            std::string sha256;
            std::vector<std::size_t> indices;
        };
        std::vector<ExactGroupData> exact_groups;
        for (auto& [key, grp] : exact_buckets) {
            if (grp.size() < 2) continue;
            std::sort(grp.begin(), grp.end());
            exact_groups.push_back(ExactGroupData{key.first, key.second, std::move(grp)});
        }
        std::sort(exact_groups.begin(), exact_groups.end(),
                  [](const ExactGroupData& a, const ExactGroupData& b) {
                      return a.indices.front() < b.indices.front();
                  });

        for (const auto& eg : exact_groups) {
            const std::size_t rep = eg.indices.front();
            exact_members[rep] = eg.indices;
            for (std::size_t idx : eg.indices) {
                exact_rep[idx] = rep;
                if (idx != rep) exact_members.erase(idx);
            }

            json file_ids = json::array();
            for (std::size_t idx : eg.indices) file_ids.push_back(files[idx].file_id);

            json g;
            g["group_id"] = format_group_id(next_gid++);
            g["detection_type"] = "exact";
            g["matching_algorithm"] = "sha256";
            g["confidence"] = "exact";
            g["auto_move_eligible"] = true;
            g["files"] = std::move(file_ids);
            g["details"] = {
                {"size_bytes", eg.size_bytes},
                {"sha256", eg.sha256}
            };
            groups.push_back(std::move(g));
            ++exact_group_count;
        }
    }

    // =========================================================================
    // Stage B: Image similarity (pHash + dHash + dimensions & aspect ratio)
    // =========================================================================
    if (config.enable_image_similarity) {
        std::vector<std::size_t> img_reps;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (exact_rep[i] != i) continue;
            if (files[i].category == "image") img_reps.push_back(i);
        }

        if (img_reps.size() >= 2) {
            std::vector<ImageFeatures> feats(img_reps.size());
            parallel_for(img_reps.size(), num_threads, [&](std::size_t k) {
                const std::size_t idx = img_reps[k];
                const auto& rec = files[idx];
                ImageFeatures f;
                f.file_idx = idx;

                if (rec.meta_record.is_object() && rec.meta_record.contains("metadata") &&
                    rec.meta_record["metadata"].is_object()) {
                    const auto& m = rec.meta_record["metadata"];
                    if (m.contains("width")) f.width = parse_json_int(m["width"]).value_or(0);
                    if (m.contains("height")) f.height = parse_json_int(m["height"]).value_or(0);
                }

                auto decoded = compute_image_perceptual_hashes(rec.path);
                if (decoded.valid) {
                    f.valid = true;
                    f.phash = decoded.phash;
                    f.dhash = decoded.dhash;
                    if (f.width <= 0 && decoded.width > 0) f.width = decoded.width;
                    if (f.height <= 0 && decoded.height > 0) f.height = decoded.height;
                } else {
                    record_error(rec, "image_similarity", decoded.error);
                }
                feats[k] = f;
            });

            const std::string algo = to_lower_ascii(config.image_algorithm);
            DisjointSet dsu(img_reps.size());

            struct ImgEdgeStat {
                int pdist = 0;
                int ddist = 0;
                double ar_diff = 0.0;
            };
            std::vector<std::tuple<std::size_t, std::size_t, ImgEdgeStat>> matched_edges;

            for (std::size_t i = 0; i < feats.size(); ++i) {
                if (!feats[i].valid) continue;
                for (std::size_t j = i + 1; j < feats.size(); ++j) {
                    if (!feats[j].valid) continue;

                    double ar_diff = 0.0;
                    if (feats[i].width > 0 && feats[i].height > 0 &&
                        feats[j].width > 0 && feats[j].height > 0) {
                        ar_diff = aspect_ratio_relative_diff(feats[i].width, feats[i].height,
                                                             feats[j].width, feats[j].height);
                        if (ar_diff > config.image_aspect_tolerance) continue;
                    }

                    const int pdist = hamming_distance(feats[i].phash, feats[j].phash);
                    const int ddist = hamming_distance(feats[i].dhash, feats[j].dhash);

                    bool matched = false;
                    if (algo == "phash") {
                        matched = (pdist <= config.image_threshold);
                    } else if (algo == "dhash") {
                        matched = (ddist <= config.image_dhash_threshold);
                    } else {
                        // Combined pHash + dHash matching.
                        if (config.image_threshold <= 2 || config.image_dhash_threshold <= 2) {
                            matched = (pdist <= config.image_threshold &&
                                       ddist <= config.image_dhash_threshold);
                        } else {
                            matched = (pdist <= config.image_threshold &&
                                       ddist <= config.image_dhash_threshold) ||
                                      (pdist <= config.image_threshold / 2 &&
                                       ddist <= config.image_dhash_threshold + 4) ||
                                      (ddist <= config.image_dhash_threshold / 2 &&
                                       pdist <= config.image_threshold + 4);
                        }
                    }

                    if (matched) {
                        dsu.unite(i, j);
                        matched_edges.emplace_back(i, j, ImgEdgeStat{pdist, ddist, ar_diff});
                    }
                }
            }

            std::map<std::size_t, std::vector<std::size_t>> clusters;
            for (std::size_t i = 0; i < img_reps.size(); ++i) {
                if (feats[i].valid) clusters[dsu.find(i)].push_back(i);
            }

            const std::string algo_label =
                (algo == "phash") ? "phash+dimensions"
                : (algo == "dhash") ? "dhash+dimensions"
                                    : "phash+dhash+dimensions";

            for (const auto& [root, members_k] : clusters) {
                if (members_k.size() < 2) continue;

                int max_pdist = 0;
                int max_ddist = 0;
                double max_ar_diff = 0.0;
                for (const auto& [u, v, st] : matched_edges) {
                    if (dsu.find(u) == root) {
                        max_pdist = std::max(max_pdist, st.pdist);
                        max_ddist = std::max(max_ddist, st.ddist);
                        max_ar_diff = std::max(max_ar_diff, st.ar_diff);
                    }
                }

                double sim_score = 0.0;
                if (algo == "phash") {
                    sim_score = 1.0 - (static_cast<double>(max_pdist) / 64.0);
                } else if (algo == "dhash") {
                    sim_score = 1.0 - (static_cast<double>(max_ddist) / 64.0);
                } else {
                    sim_score = 1.0 - (static_cast<double>(max_pdist + max_ddist) / 128.0);
                }

                std::vector<std::size_t> rep_file_indices;
                json dim_comp = json::array();
                for (std::size_t k : members_k) {
                    rep_file_indices.push_back(feats[k].file_idx);
                    json d;
                    d["file_id"] = files[feats[k].file_idx].file_id;
                    if (feats[k].width > 0 && feats[k].height > 0) {
                        d["width"] = feats[k].width;
                        d["height"] = feats[k].height;
                        d["aspect_ratio"] = round4(static_cast<double>(feats[k].width) /
                                                   static_cast<double>(feats[k].height));
                    } else {
                        d["width"] = nullptr;
                        d["height"] = nullptr;
                        d["aspect_ratio"] = nullptr;
                    }
                    d["phash"] = hash64_to_hex(feats[k].phash);
                    d["dhash"] = hash64_to_hex(feats[k].dhash);
                    dim_comp.push_back(std::move(d));
                }

                json g;
                g["group_id"] = format_group_id(next_gid++);
                g["detection_type"] = "similar_image";
                g["matching_algorithm"] = algo_label;
                g["confidence"] = "similar";
                g["auto_move_eligible"] = false;
                g["files"] = expand_cluster_ids(rep_file_indices);
                g["details"] = {
                    {"similarity_score", round4(std::clamp(sim_score, 0.0, 1.0))},
                    {"max_phash_distance", max_pdist},
                    {"max_dhash_distance", max_ddist},
                    {"max_aspect_ratio_diff", round4(max_ar_diff)},
                    {"dimension_comparison", std::move(dim_comp)}
                };
                groups.push_back(std::move(g));
                ++similar_image_count;
            }
        }
    }

    // =========================================================================
    // Stage C: Video similarity (duration, resolution, fps, codecs, frame pHash, optional audio fp)
    // =========================================================================
    if (config.enable_video_similarity) {
        std::vector<std::size_t> vid_reps;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (exact_rep[i] != i) continue;
            if (files[i].category == "video") vid_reps.push_back(i);
        }

        if (vid_reps.size() >= 2) {
            std::vector<VideoFeatures> feats(vid_reps.size());

            // Step 1: Populate video metadata from file_metadata.json, falling back to ffprobe.
            parallel_for(vid_reps.size(), num_threads, [&](std::size_t k) {
                const std::size_t idx = vid_reps[k];
                const auto& rec = files[idx];
                VideoFeatures vf;
                vf.file_idx = idx;

                if (rec.meta_record.is_object() && rec.meta_record.contains("metadata") &&
                    rec.meta_record["metadata"].is_object()) {
                    const auto& m = rec.meta_record["metadata"];
                    if (m.contains("duration_seconds")) vf.duration_seconds = parse_json_double(m["duration_seconds"]);
                    else if (m.contains("duration")) vf.duration_seconds = parse_json_double(m["duration"]);
                    if (m.contains("width")) vf.width = parse_json_int(m["width"]).value_or(0);
                    if (m.contains("height")) vf.height = parse_json_int(m["height"]).value_or(0);
                    if (m.contains("frame_rate")) vf.frame_rate = parse_frame_rate(m["frame_rate"]);
                    vf.video_codec = to_lower_ascii(get_string_field(m, {"video_codec"}));
                    vf.audio_codec = to_lower_ascii(get_string_field(m, {"audio_codec"}));
                }

                // Probe with ffprobe if duration or video properties are missing and file exists.
                const bool needs_probe = (!vf.duration_seconds || vf.width <= 0 || vf.height <= 0 ||
                                          vf.video_codec.empty());
                if (needs_probe && fs::exists(rec.path)) {
                    auto probed = probe_media_with_ffprobe(rec.path);
                    if (probed.valid) {
                        if (!vf.duration_seconds) vf.duration_seconds = probed.duration_seconds;
                        if (vf.width <= 0) vf.width = probed.width;
                        if (vf.height <= 0) vf.height = probed.height;
                        if (!vf.frame_rate) vf.frame_rate = probed.frame_rate;
                        if (vf.video_codec.empty()) vf.video_codec = probed.video_codec;
                        if (vf.audio_codec.empty()) vf.audio_codec = probed.audio_codec;
                        vf.has_audio_stream = probed.has_audio_stream;
                    }
                }
                feats[k] = std::move(vf);
            });

            // Step 2: Determine which videos have at least one duration-compatible partner.
            std::vector<bool> has_candidate(vid_reps.size(), false);
            for (std::size_t i = 0; i < feats.size(); ++i) {
                for (std::size_t j = i + 1; j < feats.size(); ++j) {
                    if (durations_compatible(feats[i].duration_seconds, feats[j].duration_seconds,
                                             config.video_duration_tolerance_seconds,
                                             config.video_duration_tolerance_ratio)) {
                        has_candidate[i] = true;
                        has_candidate[j] = true;
                    }
                }
            }

            std::vector<std::size_t> to_extract;
            for (std::size_t k = 0; k < vid_reps.size(); ++k) {
                if (has_candidate[k]) to_extract.push_back(k);
            }

            // Step 3: Extract frame perceptual hashes and optional audio fingerprints in parallel.
            parallel_for(to_extract.size(), num_threads, [&](std::size_t pos) {
                const std::size_t k = to_extract[pos];
                const auto& rec = files[feats[k].file_idx];
                if (!fs::exists(rec.path)) return;

                feats[k].frames = extract_video_frame_hashes(
                    rec.path, feats[k].duration_seconds, config.video_frames);

                if (config.video_audio_fp && feats[k].has_audio_stream) {
                    feats[k].audio_fp = extract_audio_fingerprint(rec.path, 90);
                }
            });

            // Step 4: Pairwise comparison & Union-Find clustering.
            DisjointSet dsu(vid_reps.size());
            struct VidEdgeStat {
                std::string algo;
                std::optional<double> avg_frame_dist;
                std::optional<double> audio_sim;
                double sim_score = 0.0;
            };
            std::vector<std::tuple<std::size_t, std::size_t, VidEdgeStat>> matched_edges;

            for (std::size_t i = 0; i < feats.size(); ++i) {
                if (!has_candidate[i]) continue;
                for (std::size_t j = i + 1; j < feats.size(); ++j) {
                    if (!has_candidate[j]) continue;
                    if (!durations_compatible(feats[i].duration_seconds, feats[j].duration_seconds,
                                              config.video_duration_tolerance_seconds,
                                              config.video_duration_tolerance_ratio)) {
                        continue;
                    }

                    // Primary: frame perceptual hashes (+ optional audio fingerprint).
                    if (!feats[i].frames.empty() && !feats[j].frames.empty()) {
                        auto frame_dist = compare_video_frame_hashes(feats[i].frames, feats[j].frames);
                        if (!frame_dist || *frame_dist > static_cast<double>(config.video_frame_threshold)) {
                            continue;
                        }

                        std::optional<double> audio_sim;
                        std::string algo = "video_frame_phash";
                        if (config.video_audio_fp && !feats[i].audio_fp.empty() && !feats[j].audio_fp.empty()) {
                            if (auto acmp = compare_audio_fingerprints(feats[i].audio_fp, feats[j].audio_fp)) {
                                audio_sim = acmp->similarity;
                                // If visual match is borderline and audio clearly disagrees, skip.
                                if (*audio_sim < 0.50 &&
                                    *frame_dist > static_cast<double>(config.video_frame_threshold) * 0.5) {
                                    continue;
                                }
                                if (*audio_sim >= config.audio_fp_threshold) {
                                    algo = "video_frame_phash+audio_fp";
                                }
                            }
                        }

                        double visual_sim = std::clamp(1.0 - (*frame_dist / 64.0), 0.0, 1.0);
                        double combined_sim = audio_sim ? (0.7 * visual_sim + 0.3 * (*audio_sim)) : visual_sim;

                        dsu.unite(i, j);
                        matched_edges.emplace_back(
                            i, j, VidEdgeStat{algo, frame_dist, audio_sim, combined_sim});
                    } else if (feats[i].frames.empty() && feats[j].frames.empty()) {
                        // Metadata-only fallback when media streams cannot be decoded.
                        if (!feats[i].duration_seconds || !feats[j].duration_seconds) continue;
                        if (feats[i].width <= 0 || feats[i].height <= 0 ||
                            feats[j].width <= 0 || feats[j].height <= 0) {
                            continue;
                        }
                        if (feats[i].width != feats[j].width || feats[i].height != feats[j].height) {
                            continue;
                        }
                        if (feats[i].frame_rate && feats[j].frame_rate &&
                            std::abs(*feats[i].frame_rate - *feats[j].frame_rate) > 0.5) {
                            continue;
                        }
                        if (!feats[i].video_codec.empty() && !feats[j].video_codec.empty() &&
                            feats[i].video_codec != feats[j].video_codec) {
                            continue;
                        }

                        dsu.unite(i, j);
                        matched_edges.emplace_back(
                            i, j, VidEdgeStat{"metadata", std::nullopt, std::nullopt, 0.75});
                    }
                }
            }

            std::map<std::size_t, std::vector<std::size_t>> clusters;
            for (std::size_t i = 0; i < vid_reps.size(); ++i) {
                clusters[dsu.find(i)].push_back(i);
            }

            for (const auto& [root, members_k] : clusters) {
                if (members_k.size() < 2) continue;

                std::string algo = "metadata";
                std::optional<double> max_frame_dist;
                std::optional<double> min_audio_sim;
                double min_sim_score = 1.0;

                for (const auto& [u, v, st] : matched_edges) {
                    if (dsu.find(u) != root) continue;
                    if (st.algo == "video_frame_phash+audio_fp") {
                        algo = st.algo;
                    } else if (st.algo == "video_frame_phash" && algo != "video_frame_phash+audio_fp") {
                        algo = st.algo;
                    }
                    if (st.avg_frame_dist) {
                        max_frame_dist = max_frame_dist
                                             ? std::max(*max_frame_dist, *st.avg_frame_dist)
                                             : *st.avg_frame_dist;
                    }
                    if (st.audio_sim) {
                        min_audio_sim = min_audio_sim
                                            ? std::min(*min_audio_sim, *st.audio_sim)
                                            : *st.audio_sim;
                    }
                    min_sim_score = std::min(min_sim_score, st.sim_score);
                }

                std::vector<std::size_t> rep_file_indices;
                json props = json::array();
                for (std::size_t k : members_k) {
                    rep_file_indices.push_back(feats[k].file_idx);
                    json p;
                    p["file_id"] = files[feats[k].file_idx].file_id;
                    p["duration_seconds"] = feats[k].duration_seconds ? json(round4(*feats[k].duration_seconds)) : json(nullptr);
                    p["width"] = feats[k].width > 0 ? json(feats[k].width) : json(nullptr);
                    p["height"] = feats[k].height > 0 ? json(feats[k].height) : json(nullptr);
                    p["frame_rate"] = feats[k].frame_rate ? json(round4(*feats[k].frame_rate)) : json(nullptr);
                    p["video_codec"] = !feats[k].video_codec.empty() ? json(feats[k].video_codec) : json(nullptr);
                    p["audio_codec"] = !feats[k].audio_codec.empty() ? json(feats[k].audio_codec) : json(nullptr);
                    p["frames_hashed"] = feats[k].frames.phashes.size();
                    props.push_back(std::move(p));
                }

                json details;
                details["similarity_score"] = round4(std::clamp(min_sim_score, 0.0, 1.0));
                if (max_frame_dist) details["avg_frame_phash_distance"] = round4(*max_frame_dist);
                if (min_audio_sim) details["audio_fingerprint_similarity"] = round4(*min_audio_sim);
                details["video_properties"] = std::move(props);

                json g;
                g["group_id"] = format_group_id(next_gid++);
                g["detection_type"] = "similar_video";
                g["matching_algorithm"] = algo;
                g["confidence"] = "similar";
                g["auto_move_eligible"] = false;
                g["files"] = expand_cluster_ids(rep_file_indices);
                g["details"] = std::move(details);
                groups.push_back(std::move(g));
                ++similar_video_count;
            }
        }
    }

    // =========================================================================
    // Stage D: Audio similarity (audio fingerprints, duration/codec, artist/title/album)
    // =========================================================================
    if (config.enable_audio_similarity) {
        std::vector<std::size_t> aud_reps;
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (exact_rep[i] != i) continue;
            if (files[i].category == "audio") aud_reps.push_back(i);
        }

        if (aud_reps.size() >= 2) {
            std::vector<AudioFeatures> feats(aud_reps.size());

            // Step 1: Populate audio metadata from file_metadata.json, falling back to ffprobe.
            parallel_for(aud_reps.size(), num_threads, [&](std::size_t k) {
                const std::size_t idx = aud_reps[k];
                const auto& rec = files[idx];
                AudioFeatures af;
                af.file_idx = idx;

                if (rec.meta_record.is_object()) {
                    if (rec.meta_record.contains("metadata") && rec.meta_record["metadata"].is_object()) {
                        const auto& m = rec.meta_record["metadata"];
                        if (m.contains("duration_seconds")) af.duration_seconds = parse_json_double(m["duration_seconds"]);
                        else if (m.contains("duration")) af.duration_seconds = parse_json_double(m["duration"]);
                        af.audio_codec = to_lower_ascii(get_string_field(m, {"audio_codec", "codec"}));
                        if (m.contains("audio_bitrate")) {
                            if (auto br = parse_json_double(m["audio_bitrate"])) {
                                af.audio_bitrate = static_cast<int64_t>(*br);
                            }
                        }
                        if (m.contains("sample_rate")) af.sample_rate = parse_json_int(m["sample_rate"]);
                        af.raw_title = get_string_field(m, {"title"});
                        af.raw_artist = get_string_field(m, {"artist", "author"});
                        af.raw_album = get_string_field(m, {"album"});
                    }
                    if (af.raw_title.empty()) af.raw_title = get_ffprobe_tag(rec.meta_record, {"title"});
                    if (af.raw_artist.empty()) af.raw_artist = get_ffprobe_tag(rec.meta_record, {"artist", "album_artist", "author"});
                    if (af.raw_album.empty()) af.raw_album = get_ffprobe_tag(rec.meta_record, {"album"});
                    if (rec.meta_record.contains("exif") && rec.meta_record["exif"].is_object()) {
                        const auto& ex = rec.meta_record["exif"];
                        if (af.raw_title.empty()) af.raw_title = get_string_field(ex, {"Title"});
                        if (af.raw_artist.empty()) af.raw_artist = get_string_field(ex, {"Artist", "Author"});
                        if (af.raw_album.empty()) af.raw_album = get_string_field(ex, {"Album"});
                    }
                }

                const bool needs_probe = (!af.duration_seconds || af.audio_codec.empty() ||
                                          af.raw_title.empty() || af.raw_artist.empty());
                if (needs_probe && fs::exists(rec.path)) {
                    auto probed = probe_media_with_ffprobe(rec.path);
                    if (probed.valid) {
                        if (!af.duration_seconds) af.duration_seconds = probed.duration_seconds;
                        if (af.audio_codec.empty()) af.audio_codec = probed.audio_codec;
                        if (!af.audio_bitrate) af.audio_bitrate = probed.audio_bitrate;
                        if (!af.sample_rate) af.sample_rate = probed.sample_rate;
                        if (af.raw_title.empty()) af.raw_title = probed.title;
                        if (af.raw_artist.empty()) af.raw_artist = probed.artist;
                        if (af.raw_album.empty()) af.raw_album = probed.album;
                    }
                }

                af.norm_title = normalize_metadata_text(af.raw_title);
                af.norm_artist = normalize_metadata_text(af.raw_artist);
                af.norm_album = normalize_metadata_text(af.raw_album);
                feats[k] = std::move(af);
            });

            // Step 2: Identify candidate audio files with duration-compatible or title-matching partners.
            std::vector<bool> has_candidate(aud_reps.size(), false);
            for (std::size_t i = 0; i < feats.size(); ++i) {
                for (std::size_t j = i + 1; j < feats.size(); ++j) {
                    const bool dur_ok = durations_compatible(
                        feats[i].duration_seconds, feats[j].duration_seconds,
                        config.audio_duration_tolerance_seconds,
                        config.audio_duration_tolerance_ratio);
                    const bool title_ok = (!feats[i].norm_title.empty() &&
                                           feats[i].norm_title == feats[j].norm_title);
                    if (dur_ok || title_ok) {
                        has_candidate[i] = true;
                        has_candidate[j] = true;
                    }
                }
            }

            std::vector<std::size_t> to_extract;
            for (std::size_t k = 0; k < aud_reps.size(); ++k) {
                if (has_candidate[k]) to_extract.push_back(k);
            }

            // Step 3: Extract audio fingerprints in parallel.
            parallel_for(to_extract.size(), num_threads, [&](std::size_t pos) {
                const std::size_t k = to_extract[pos];
                const auto& rec = files[feats[k].file_idx];
                if (!fs::exists(rec.path)) return;
                feats[k].fp = extract_audio_fingerprint(rec.path, 120);
            });

            // Step 4: Pairwise matching & Union-Find clustering.
            DisjointSet dsu(aud_reps.size());
            struct AudEdgeStat {
                std::string algo;
                std::optional<double> fp_sim;
                bool title_match = false;
                bool artist_match = false;
                bool album_match = false;
                double sim_score = 0.0;
            };
            std::vector<std::tuple<std::size_t, std::size_t, AudEdgeStat>> matched_edges;

            for (std::size_t i = 0; i < feats.size(); ++i) {
                if (!has_candidate[i]) continue;
                for (std::size_t j = i + 1; j < feats.size(); ++j) {
                    if (!has_candidate[j]) continue;

                    const bool dur_ok = durations_compatible(
                        feats[i].duration_seconds, feats[j].duration_seconds,
                        config.audio_duration_tolerance_seconds,
                        config.audio_duration_tolerance_ratio);
                    if (!dur_ok) continue;

                    const bool title_match = !feats[i].norm_title.empty() &&
                                             feats[i].norm_title == feats[j].norm_title;
                    const bool artist_match = !feats[i].norm_artist.empty() &&
                                              feats[i].norm_artist == feats[j].norm_artist;
                    const bool album_match = !feats[i].norm_album.empty() &&
                                             feats[i].norm_album == feats[j].norm_album;

                    if (!feats[i].fp.empty() && !feats[j].fp.empty()) {
                        auto cmp = compare_audio_fingerprints(feats[i].fp, feats[j].fp);
                        if (!cmp) continue;

                        const double eff_threshold = (title_match && artist_match)
                                                         ? std::max(0.0, config.audio_fp_threshold - 0.05)
                                                         : config.audio_fp_threshold;
                        if (cmp->similarity < eff_threshold) continue;

                        std::string algo = cmp->algorithm;
                        if (title_match && (artist_match || album_match)) {
                            algo += "+metadata";
                        }

                        dsu.unite(i, j);
                        matched_edges.emplace_back(
                            i, j, AudEdgeStat{algo, cmp->similarity, title_match, artist_match,
                                              album_match, cmp->similarity});
                    } else if (feats[i].fp.empty() && feats[j].fp.empty()) {
                        // Metadata fallback when audio streams are unavailable (e.g. metadata-only mode).
                        if (!feats[i].duration_seconds || !feats[j].duration_seconds) continue;
                        if (title_match && (artist_match || album_match)) {
                            dsu.unite(i, j);
                            matched_edges.emplace_back(
                                i, j, AudEdgeStat{"metadata", std::nullopt, title_match,
                                                  artist_match, album_match, 0.80});
                        }
                    }
                }
            }

            std::map<std::size_t, std::vector<std::size_t>> clusters;
            for (std::size_t i = 0; i < aud_reps.size(); ++i) {
                clusters[dsu.find(i)].push_back(i);
            }

            for (const auto& [root, members_k] : clusters) {
                if (members_k.size() < 2) continue;

                std::string algo = "metadata";
                std::optional<double> min_fp_sim;
                bool any_title = false, any_artist = false, any_album = false;
                double min_sim_score = 1.0;

                for (const auto& [u, v, st] : matched_edges) {
                    if (dsu.find(u) != root) continue;
                    if (st.algo != "metadata") algo = st.algo;
                    if (st.fp_sim) {
                        min_fp_sim = min_fp_sim ? std::min(*min_fp_sim, *st.fp_sim) : *st.fp_sim;
                    }
                    any_title = any_title || st.title_match;
                    any_artist = any_artist || st.artist_match;
                    any_album = any_album || st.album_match;
                    min_sim_score = std::min(min_sim_score, st.sim_score);
                }

                std::vector<std::size_t> rep_file_indices;
                json props = json::array();
                for (std::size_t k : members_k) {
                    rep_file_indices.push_back(feats[k].file_idx);
                    json p;
                    p["file_id"] = files[feats[k].file_idx].file_id;
                    p["duration_seconds"] = feats[k].duration_seconds ? json(round4(*feats[k].duration_seconds)) : json(nullptr);
                    p["audio_codec"] = !feats[k].audio_codec.empty() ? json(feats[k].audio_codec) : json(nullptr);
                    p["audio_bitrate"] = feats[k].audio_bitrate ? json(*feats[k].audio_bitrate) : json(nullptr);
                    p["sample_rate"] = feats[k].sample_rate ? json(*feats[k].sample_rate) : json(nullptr);
                    p["title"] = !feats[k].raw_title.empty() ? json(feats[k].raw_title) : json(nullptr);
                    p["artist"] = !feats[k].raw_artist.empty() ? json(feats[k].raw_artist) : json(nullptr);
                    p["album"] = !feats[k].raw_album.empty() ? json(feats[k].raw_album) : json(nullptr);
                    props.push_back(std::move(p));
                }

                json details;
                details["similarity_score"] = round4(std::clamp(min_sim_score, 0.0, 1.0));
                if (min_fp_sim) details["fingerprint_similarity"] = round4(*min_fp_sim);
                details["metadata_match"] = {
                    {"title", any_title},
                    {"artist", any_artist},
                    {"album", any_album}
                };
                details["audio_properties"] = std::move(props);

                json g;
                g["group_id"] = format_group_id(next_gid++);
                g["detection_type"] = "similar_audio";
                g["matching_algorithm"] = algo;
                g["confidence"] = "similar";
                g["auto_move_eligible"] = false;
                g["files"] = expand_cluster_ids(rep_file_indices);
                g["details"] = std::move(details);
                groups.push_back(std::move(g));
                ++similar_audio_count;
            }
        }
    }

    // Sort errors deterministically by file_id, then stage.
    std::sort(errors.begin(), errors.end(), [](const ErrorEntry& a, const ErrorEntry& b) {
        if (a.file_id != b.file_id) return a.file_id < b.file_id;
        return a.stage < b.stage;
    });

    json errors_json = json::array();
    for (const auto& e : errors) {
        errors_json.push_back({
            {"file_id", e.file_id},
            {"path", e.path},
            {"stage", e.stage},
            {"message", e.message}
        });
    }

    std::string workflow_id;
    if (inventory_manifest.is_object() && inventory_manifest.contains("workflow_id") &&
        inventory_manifest["workflow_id"].is_string()) {
        workflow_id = inventory_manifest["workflow_id"].get<std::string>();
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    if (!workflow_id.empty()) manifest["workflow_id"] = workflow_id;
    manifest["tool"] = "duplicate_detector";
    manifest["created_at"] = utc_now_iso8601();
    manifest["status"] = errors.empty() ? "completed" : "completed_with_errors";
    manifest["inputs"] = {
        {"inventory", config.inventory_source.empty() ? json(nullptr) : json(config.inventory_source)},
        {"metadata", config.metadata_source.empty() ? json(nullptr) : json(config.metadata_source)}
    };
    manifest["config"] = {
        {"threads", num_threads},
        {"enable_exact", config.enable_exact},
        {"enable_image_similarity", config.enable_image_similarity},
        {"enable_video_similarity", config.enable_video_similarity},
        {"enable_audio_similarity", config.enable_audio_similarity},
        {"image_algorithm", config.image_algorithm},
        {"image_threshold", config.image_threshold},
        {"image_dhash_threshold", config.image_dhash_threshold},
        {"image_aspect_tolerance", config.image_aspect_tolerance},
        {"video_duration_tolerance_seconds", config.video_duration_tolerance_seconds},
        {"video_frames", config.video_frames},
        {"video_frame_threshold", config.video_frame_threshold},
        {"video_audio_fp", config.video_audio_fp},
        {"audio_duration_tolerance_seconds", config.audio_duration_tolerance_seconds},
        {"audio_fp_threshold", config.audio_fp_threshold}
    };
    manifest["summary"] = {
        {"total_files", files.size()},
        {"exact_groups", exact_group_count},
        {"similar_image_groups", similar_image_count},
        {"similar_video_groups", similar_video_count},
        {"similar_audio_groups", similar_audio_count},
        {"total_groups", groups.size()},
        {"zero_byte_files_skipped", zero_byte_skipped},
        {"errors", errors.size()}
    };
    manifest["duplicate_groups"] = std::move(groups);
    manifest["errors"] = std::move(errors_json);

    return manifest;
}

}  // namespace filededup
