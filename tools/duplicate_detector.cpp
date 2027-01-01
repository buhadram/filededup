#include "duplicate_detector_engine.hpp"
#include <nlohmann/json.hpp>
#include "json_interface.hpp"
#include "logger.hpp"
#include "progress_writer.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

void print_usage() {
    std::cout
        << "Usage: duplicate_detector [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>              Storage backend (default: lmdb)\n"
        << "  --db <path>                        Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --inventory <path>                 Input inventory manifest for JSON mode (default: file_inventory.json)\n"
        << "  --metadata <path>                  Optional metadata manifest for JSON mode (default: file_metadata.json)\n"
        << "  --output <path>                    Output duplicate groups manifest for JSON mode (default: duplicate_groups.json)\n"
        << "  --progress-file <path>             Atomically write live detection progress JSON for monitoring\n"
        << "  --threads <N>                      Worker threads (default: auto)\n"
        << "  --exact-only                       Run only exact SHA-256 duplicate detection\n"
        << "  --no-exact                         Disable exact duplicate detection\n"
        << "  --no-images                        Disable image similarity detection\n"
        << "  --no-videos                        Disable video similarity detection\n"
        << "  --no-audio                         Disable audio similarity detection\n"
        << "  --image-algorithm <both|phash|dhash> Image perceptual hash mode (default: both)\n"
        << "  --image-threshold <0..64>          Max image pHash Hamming distance (default: 8)\n"
        << "  --image-dhash-threshold <0..64>    Max image dHash Hamming distance (default: 10)\n"
        << "  --image-aspect-tolerance <float>   Max relative aspect ratio difference (default: 0.15)\n"
        << "  --video-duration-tolerance <sec>   Max video duration difference in seconds (default: 2.0)\n"
        << "  --video-frames <N>                 Number of video frames to sample (default: 5)\n"
        << "  --video-frame-threshold <0..64>    Max avg video frame pHash distance (default: 10)\n"
        << "  --no-video-audio-fp                Disable optional audio fingerprinting for videos\n"
        << "  --audio-duration-tolerance <sec>   Max audio duration difference in seconds (default: 2.0)\n"
        << "  --audio-fp-threshold <0..1>        Min audio fingerprint similarity (default: 0.85)\n"
        << "  -h, --help                         Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv_path = "file_inventory.json";
    std::string meta_path = "file_metadata.json";
    std::string out_path = "duplicate_groups.json";
    std::string progress_path;
    bool metadata_explicitly_set = false;
    bool inventory_explicitly_set = false;

    filededup::DetectorConfig config;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto require_value = [&](const std::string& flag) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        try {
            if (arg == "-h" || arg == "--help") {
                print_usage();
                return 0;
            } else if (arg == "--storage") {
                const std::string val = require_value(arg);
                if (val == "lmdb") storage = StorageMode::Lmdb;
                else if (val == "json") storage = StorageMode::Json;
                else throw std::invalid_argument("storage must be lmdb or json");
            } else if (arg == "--db") {
                db_path = require_value(arg);
            } else if (arg == "--inventory" || arg == "--input") {
                inv_path = require_value(arg);
                inventory_explicitly_set = true;
            } else if (arg == "--metadata") {
                meta_path = require_value(arg);
                metadata_explicitly_set = true;
            } else if (arg == "--output") {
                out_path = require_value(arg);
            } else if (arg == "--progress-file") {
                progress_path = require_value(arg);
            } else if (arg == "--threads") {
                long v = std::stol(require_value(arg));
                if (v < 0) throw std::invalid_argument("threads must be >= 0");
                config.threads = static_cast<std::size_t>(v);
            } else if (arg == "--exact-only") {
                config.enable_exact = true;
                config.enable_image_similarity = false;
                config.enable_video_similarity = false;
                config.enable_audio_similarity = false;
            } else if (arg == "--no-exact") {
                config.enable_exact = false;
            } else if (arg == "--no-images") {
                config.enable_image_similarity = false;
            } else if (arg == "--no-videos") {
                config.enable_video_similarity = false;
            } else if (arg == "--no-audio") {
                config.enable_audio_similarity = false;
            } else if (arg == "--image-algorithm") {
                config.image_algorithm = require_value(arg);
                if (config.image_algorithm != "both" &&
                    config.image_algorithm != "phash" &&
                    config.image_algorithm != "dhash") {
                    throw std::invalid_argument("image-algorithm must be both, phash, or dhash");
                }
            } else if (arg == "--image-threshold") {
                config.image_threshold = std::stoi(require_value(arg));
                if (config.image_threshold < 0 || config.image_threshold > 64) {
                    throw std::invalid_argument("image-threshold must be in [0, 64]");
                }
            } else if (arg == "--image-dhash-threshold") {
                config.image_dhash_threshold = std::stoi(require_value(arg));
                if (config.image_dhash_threshold < 0 || config.image_dhash_threshold > 64) {
                    throw std::invalid_argument("image-dhash-threshold must be in [0, 64]");
                }
            } else if (arg == "--image-aspect-tolerance") {
                config.image_aspect_tolerance = std::stod(require_value(arg));
                if (config.image_aspect_tolerance < 0.0) {
                    throw std::invalid_argument("image-aspect-tolerance must be >= 0");
                }
            } else if (arg == "--video-duration-tolerance") {
                config.video_duration_tolerance_seconds = std::stod(require_value(arg));
                if (config.video_duration_tolerance_seconds < 0.0) {
                    throw std::invalid_argument("video-duration-tolerance must be >= 0");
                }
            } else if (arg == "--video-frames") {
                config.video_frames = std::stoi(require_value(arg));
                if (config.video_frames < 1) {
                    throw std::invalid_argument("video-frames must be >= 1");
                }
            } else if (arg == "--video-frame-threshold") {
                config.video_frame_threshold = std::stoi(require_value(arg));
                if (config.video_frame_threshold < 0 || config.video_frame_threshold > 64) {
                    throw std::invalid_argument("video-frame-threshold must be in [0, 64]");
                }
            } else if (arg == "--no-video-audio-fp") {
                config.video_audio_fp = false;
            } else if (arg == "--audio-duration-tolerance") {
                config.audio_duration_tolerance_seconds = std::stod(require_value(arg));
                if (config.audio_duration_tolerance_seconds < 0.0) {
                    throw std::invalid_argument("audio-duration-tolerance must be >= 0");
                }
            } else if (arg == "--audio-fp-threshold") {
                config.audio_fp_threshold = std::stod(require_value(arg));
                if (config.audio_fp_threshold < 0.0 || config.audio_fp_threshold > 1.0) {
                    throw std::invalid_argument("audio-fp-threshold must be in [0, 1]");
                }
            } else {
                std::cerr << "Unknown option: " << arg << "\n";
                print_usage();
                return 2;
            }
        } catch (const std::exception& ex) {
            std::cerr << "Invalid argument for " << arg << ": " << ex.what() << "\n";
            return 2;
        }
    }

    filededup::Logger logger;
    logger.set_app_name("duplicate_detector");
    filededup::ProgressWriter progress(progress_path, "duplicate_detector",
                                       filededup::generate_workflow_id(), logger);
    auto set_stage = [&](const std::string& status, const std::string& stage) {
        progress.update({
            {"status", status},
            {"counter_label", "Detection Items Processed"},
            {"items_done", 0},
            {"items_total", nullptr},
            {"current_label", "Current Stage"},
            {"current_item", stage},
        }, true);
    };
    auto fail = [&](const std::string& stage, std::size_t errors = 1,
                    std::size_t groups_found = 0) {
        progress.update({
            {"status", "failed"},
            {"current_item", stage},
            {"errors", errors},
            {"groups_found", groups_found},
        }, true);
    };
    auto complete = [&](const json& manifest) {
        const auto& summary = manifest["summary"];
        const std::size_t groups_found = summary.value("total_groups", std::size_t{0});
        const std::size_t error_count = summary.value("errors", std::size_t{0});
        progress.update({
            {"status", manifest.value("status", "completed")},
            {"current_item", "Detection complete"},
            {"errors", error_count},
            {"groups_found", groups_found},
        }, true);
    };

    set_stage("loading", "Loading inputs");
    if (progress.enabled()) {
        config.error_progress = [&](std::size_t error_count) {
            progress.update({{"errors", error_count}}, false);
        };
    }

    if (storage == StorageMode::Lmdb) {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
        std::cerr << "LMDB catalog support is unavailable: rebuild with LMDB installed, "
                  << "or pass --storage json.\n";
        fail("LMDB support unavailable");
        return 2;
#else
        filededup::CatalogStore store;
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
        std::string open_err;
        if (!store.open(db_path, cat_cfg, &open_err)) {
            std::cerr << "Cannot open LMDB catalog '" << db_path << "': " << open_err
                      << ". Initialize it explicitly with: filededup catalog init --db "
                      << db_path << "\n";
            fail("Opening catalog");
            return 1;
        }

        set_stage("detecting", "Detecting duplicates");
        std::string run_err;
        json manifest = filededup::DuplicateDetectorEngine::run(store, config, &run_err);
        if (manifest.value("status", "") == "failed") {
            std::cerr << "Duplicate detection failed: " << run_err << "\n";
            fail("Saving detection results");
            return 1;
        }

        complete(manifest);
        const auto& s = manifest["summary"];
        std::cout << "Found " << s["total_groups"].get<std::size_t>() << " duplicate groups ("
                  << s["exact_groups"].get<std::size_t>() << " exact, "
                  << s["similar_image_groups"].get<std::size_t>() << " similar_image, "
                  << s["similar_video_groups"].get<std::size_t>() << " similar_video, "
                  << s["similar_audio_groups"].get<std::size_t>() << " similar_audio) -> "
                  << db_path << "\n";
        return 0;
#endif
    }

    if (!inventory_explicitly_set) {
        std::cout << "No --input/--inventory provided; using default input file: " << inv_path << "\n";
    }
    std::ifstream ifs(inv_path);
    if (!ifs) {
        std::cerr << "Cannot open inventory file: " << inv_path << "\n";
        fail("Loading inventory");
        return 1;
    }

    json inv_json;
    try {
        ifs >> inv_json;
    } catch (const std::exception& ex) {
        std::cerr << "Failed to parse inventory JSON (" << inv_path << "): " << ex.what() << "\n";
        fail("Loading inventory");
        return 1;
    }

    json meta_json = nullptr;
    if (fs::exists(meta_path)) {
        std::ifstream mfs(meta_path);
        if (mfs) {
            try {
                mfs >> meta_json;
                config.metadata_source = fs::absolute(meta_path).string();
            } catch (const std::exception& ex) {
                std::cerr << "Failed to parse metadata JSON (" << meta_path << "): " << ex.what() << "\n";
                if (metadata_explicitly_set) {
                    fail("Loading metadata");
                    return 1;
                }
            }
        }
    } else if (metadata_explicitly_set) {
        std::cerr << "Cannot open metadata file: " << meta_path << "\n";
        fail("Loading metadata");
        return 1;
    }

    config.inventory_source = fs::absolute(inv_path).string();

    set_stage("detecting", "Detecting duplicates");
    json manifest = filededup::DuplicateDetectorEngine::run(inv_json, meta_json, config);

    set_stage("saving", "Writing duplicate groups");
    fs::path out_p(out_path);
    if (out_p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_p.parent_path(), ec);
    }

    std::ofstream ofs(out_path);
    if (!ofs) {
        std::cerr << "Cannot write output file: " << out_path << "\n";
        fail("Writing duplicate groups", manifest["summary"].value("errors", std::size_t{0}) + 1,
             manifest["summary"].value("total_groups", std::size_t{0}));
        return 1;
    }
    ofs << manifest.dump(2) << "\n";
    ofs.close();
    if (!ofs) {
        std::cerr << "Failed writing output file: " << out_path << "\n";
        fail("Writing duplicate groups", manifest["summary"].value("errors", std::size_t{0}) + 1,
             manifest["summary"].value("total_groups", std::size_t{0}));
        return 1;
    }

    complete(manifest);
    const auto& s = manifest["summary"];
    std::cout << "Found " << s["total_groups"].get<std::size_t>() << " duplicate groups ("
              << s["exact_groups"].get<std::size_t>() << " exact, "
              << s["similar_image_groups"].get<std::size_t>() << " similar_image, "
              << s["similar_video_groups"].get<std::size_t>() << " similar_video, "
              << s["similar_audio_groups"].get<std::size_t>() << " similar_audio) -> "
              << out_path << "\n";
    return 0;
}
