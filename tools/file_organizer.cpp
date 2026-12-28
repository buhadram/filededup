#include "config.hpp"
#include "json.hpp"
#include "logger.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#include "operation_journal.hpp"
#endif

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

std::string review_subdir_for(const std::string& path) {
    const auto cat = filededup::classify_path_category(path);
    if (cat == "image") return "images";
    if (cat == "video") return "videos";
    if (cat == "audio") return "audio";
    if (cat == "document") return "documents";
    return "other";
}

std::string unique_dest(const fs::path& dir, const std::string& filename) {
    fs::path dest = dir / filename;
    if (!fs::exists(dest)) return dest.string();
    const std::string stem = fs::path(filename).stem().string();
    const std::string ext = fs::path(filename).extension().string();
    int i = 1;
    while (true) {
        dest = dir / (stem + "_" + std::to_string(i++) + ext);
        if (!fs::exists(dest)) return dest.string();
    }
}

bool move_file_simple(const std::string& src, const std::string& dst) {
    std::error_code ec;
    fs::rename(src, dst, ec);
    if (!ec) return true;
    fs::copy_file(src, dst, fs::copy_options::none, ec);
    if (ec) return false;
    if (fs::file_size(src) != fs::file_size(dst)) return false;
    fs::remove(src, ec);
    return !ec;
}

void print_usage() {
    std::cout
        << "Usage: file_organizer [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>     Storage backend (default: lmdb)\n"
        << "  --db <path>               Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --inventory <path>        Inventory manifest for JSON mode\n"
        << "  --recommendations <path>  Recommendations manifest for JSON mode\n"
        << "  --review-root <path>      Destination review directory (default: File_Review)\n"
        << "  --output <path>           Output operations manifest for JSON mode\n"
        << "  --dry-run                 Record planned operations without moving files\n"
        << "  --log-level <level>       Log level: debug|info|warn|error (default: info)\n"
        << "  --log-file <path>         Append logs to file\n"
        << "  -h, --help                Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv = "file_inventory.json";
    std::string recs = "duplicate_recommendations.json";
    std::string review = "File_Review";
    std::string out = "file_operations.json";
    bool dryrun = false;
    filededup::LogLevel log_level = filededup::LogLevel::Info;
    std::string log_file;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            print_usage();
            return 0;
        } else if (a == "--storage" && i + 1 < argc) {
            const std::string val = argv[++i];
            if (val == "lmdb") storage = StorageMode::Lmdb;
            else if (val == "json") storage = StorageMode::Json;
            else {
                std::cerr << "Invalid --storage value: " << val << " (expected lmdb|json)\n";
                return 2;
            }
        } else if (a == "--db" && i + 1 < argc) {
            db_path = argv[++i];
        } else if (a == "--inventory" && i + 1 < argc) {
            inv = argv[++i];
        } else if (a == "--recommendations" && i + 1 < argc) {
            recs = argv[++i];
        } else if (a == "--review-root" && i + 1 < argc) {
            review = argv[++i];
        } else if (a == "--output" && i + 1 < argc) {
            out = argv[++i];
        } else if (a == "--dry-run") {
            dryrun = true;
        } else if (a == "--log-level") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --log-level\n"; return 2; }
            auto parsed = filededup::parse_log_level(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --log-level value (expected debug|info|warn|error)\n";
                return 2;
            }
            log_level = *parsed;
        } else if (a == "--log-file") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --log-file\n"; return 2; }
            log_file = argv[++i];
        } else {
            std::cerr << "Unknown or incomplete argument: " << a << "\n";
            return 2;
        }
    }

    filededup::Logger logger;
    logger.set_level(log_level);
    if (!log_file.empty()) {
        std::string log_err;
        if (!logger.set_file(log_file, &log_err)) {
            std::cerr << log_err << "\n";
            return 2;
        }
    }

    // Store absolute destination paths in the catalog/journal so downstream
    // tools (reporter, list_duplicates.py) display full paths instead of a
    // relative "File_Review/..." prefix.
    {
        std::error_code ec;
        const fs::path abs_review = fs::absolute(fs::path(review), ec);
        if (!ec) review = abs_review.lexically_normal().string();
    }

    logger.info("organizer", std::string("Starting organize: storage=") +
                                     (storage == StorageMode::Lmdb ? "lmdb" : "json") +
                                     " dry_run=" + (dryrun ? "1" : "0") +
                                     " review_root=" + review);

    if (storage == StorageMode::Lmdb) {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
        std::cerr << "LMDB catalog support is unavailable: rebuild with LMDB installed, "
                  << "or pass --storage json.\n";
        return 2;
#else
        filededup::CatalogStore store;
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
        std::string open_err;
        if (!store.open(db_path, cat_cfg, &open_err)) {
            logger.error("organizer", "Cannot open LMDB catalog '" + db_path + "': " + open_err +
                                          ". Initialize it explicitly with: filededup catalog init --db " +
                                          db_path);
            return 1;
        }

        if (!dryrun) {
            const auto rec_sum = filededup::reconcile_pending_operations(store, "organize");
            if (rec_sum.completed || rec_sum.needs_review || rec_sum.failed) {
                const std::string msg = "Reconciled pending organize operations: completed=" +
                                        std::to_string(rec_sum.completed) +
                                        ", needs_review=" + std::to_string(rec_sum.needs_review) +
                                        ", failed=" + std::to_string(rec_sum.failed);
                std::cout << msg << "\n";
                logger.info("organizer", msg);
            }
        }

        std::unordered_set<uint64_t> scheduled;
        std::vector<std::pair<uint64_t, std::string>> targets;

        store.for_each_recommendation([&](const filededup::CatalogRecommendation& r) {
            if (r.decision != filededup::RecommendationDecision::Duplicate) return true;
            for (const auto& ms : r.scores) {
                if (ms.action == filededup::MemberAction::Move &&
                    scheduled.insert(ms.file_id).second) {
                    targets.emplace_back(ms.file_id, "duplicate");
                }
            }
            return true;
        });

        for (uint64_t fid : store.find_files_by_size(0)) {
            if (scheduled.insert(fid).second) {
                targets.emplace_back(fid, "zero_byte");
            }
        }

        {
            std::size_t dup_targets = 0, zero_targets = 0;
            for (const auto& t : targets) {
                if (t.second == "zero_byte") ++zero_targets;
                else ++dup_targets;
            }
            logger.info("organizer", "Organize targets: duplicates=" + std::to_string(dup_targets) +
                                         " zero_byte=" + std::to_string(zero_targets));
        }

        if (!dryrun && !targets.empty()) {
            fs::create_directories(fs::path(review) / "duplicates" / "images");
            fs::create_directories(fs::path(review) / "duplicates" / "videos");
            fs::create_directories(fs::path(review) / "duplicates" / "audio");
            fs::create_directories(fs::path(review) / "duplicates" / "documents");
            fs::create_directories(fs::path(review) / "duplicates" / "other");
            fs::create_directories(fs::path(review) / "zero_size");
        }

        std::size_t planned = 0, completed = 0, failed = 0, needs_review = 0;
        for (const auto& [fid, reason] : targets) {
            auto frec = store.get_file_by_id(fid);
            if (!frec) continue;
            fs::path subdir = (reason == "zero_byte")
                                  ? (fs::path(review) / "zero_size")
                                  : (fs::path(review) / "duplicates" / review_subdir_for(frec->path));
            const std::string dst = unique_dest(subdir, fs::path(frec->path).filename().string());
            std::string move_detail;
            const auto outcome = filededup::execute_journaled_move(
                store, *frec, dst, "organize", reason, dryrun, &move_detail);
            switch (outcome) {
                case filededup::JournalMoveOutcome::Planned:
                    ++planned;
                    logger.debug("organizer", "planned: " + frec->path + " -> " + dst);
                    break;
                case filededup::JournalMoveOutcome::Completed:
                    ++completed;
                    logger.debug("organizer", "moved: " + frec->path + " -> " + dst);
                    break;
                case filededup::JournalMoveOutcome::Failed:
                    ++failed;
                    logger.error("organizer", "move failed (" + reason + "): " + frec->path +
                                                  " -> " + dst +
                                                  (move_detail.empty() ? "" : ": " + move_detail));
                    break;
                case filededup::JournalMoveOutcome::NeedsReview:
                    ++needs_review;
                    logger.warn("organizer", "needs review (" + reason + "): " + frec->path +
                                                 " -> " + dst +
                                                 (move_detail.empty() ? "" : ": " + move_detail));
                    break;
            }
        }

        const std::string summary = "Operations: " + std::to_string(targets.size()) +
                                    " (dry_run=" + (dryrun ? "1" : "0") +
                                    ", planned=" + std::to_string(planned) +
                                    ", completed=" + std::to_string(completed) +
                                    ", needs_review=" + std::to_string(needs_review) +
                                    ", failed=" + std::to_string(failed) + ") -> " + db_path;
        std::cout << summary << "\n";
        logger.info("organizer", summary);
        return 0;
#endif
    }

    // JSON mode (--storage json)
    std::ifstream ifs(inv);
    json ij;
    if (ifs) ifs >> ij;
    std::ifstream rfs(recs);
    json rj;
    if (rfs) rfs >> rj;

    std::map<std::string, std::string> id2path;
    if (ij.contains("files")) {
        for (auto& f : ij["files"]) {
            id2path[f["file_id"]] = f["path"];
        }
    }

    std::vector<std::string> tomove;
    std::unordered_set<std::string> seen_ids;
    if (rj.contains("recommendations")) {
        for (auto& r : rj["recommendations"]) {
            if (r.contains("move_file_ids")) {
                for (auto& id : r["move_file_ids"]) {
                    const std::string s = id.get<std::string>();
                    if (seen_ids.insert(s).second) tomove.push_back(s);
                }
            }
        }
    }
    std::vector<std::string> zerobyte;
    if (ij.contains("files")) {
        for (auto& f : ij["files"]) {
            if (f.value("size_bytes", 0) == 0) {
                const std::string s = f["file_id"].get<std::string>();
                if (seen_ids.insert(s).second) zerobyte.push_back(s);
            }
        }
    }

    if (!dryrun) {
        fs::create_directories(review + "/duplicates/images");
        fs::create_directories(review + "/duplicates/videos");
        fs::create_directories(review + "/duplicates/audio");
        fs::create_directories(review + "/duplicates/documents");
        fs::create_directories(review + "/duplicates/other");
        fs::create_directories(review + "/zero_size");
    }

    json ops = json::array();
    auto record = [&](const std::string& fid, const std::string& oldp, const std::string& newp,
                      const std::string& status, const std::string& reason) {
        ops.push_back({
            {"file_id", fid},
            {"status", status},
            {"old_path", oldp},
            {"new_path", newp},
            {"reason", reason}
        });
    };

    for (auto& fid : tomove) {
        std::string src = id2path[fid];
        std::string subdir = review + "/duplicates/" + review_subdir_for(src);
        if (!dryrun) fs::create_directories(subdir);
        std::string dst = unique_dest(subdir, fs::path(src).filename().string());
        if (dryrun) record(fid, src, dst, "planned", "duplicate");
        else if (move_file_simple(src, dst)) record(fid, src, dst, "moved", "duplicate");
        else {
            record(fid, src, dst, "failed", "move error");
            logger.error("organizer", "move failed (duplicate): " + src + " -> " + dst);
        }
    }
    for (auto& fid : zerobyte) {
        std::string src = id2path[fid];
        std::string subdir = review + "/zero_size";
        if (!dryrun) fs::create_directories(subdir);
        std::string dst = unique_dest(subdir, fs::path(src).filename().string());
        if (dryrun) record(fid, src, dst, "planned", "zero_byte");
        else if (move_file_simple(src, dst)) record(fid, src, dst, "moved", "zero_byte");
        else {
            record(fid, src, dst, "failed", "move error");
            logger.error("organizer", "move failed (zero_byte): " + src + " -> " + dst);
        }
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "file_organizer";
    manifest["dry_run"] = dryrun;
    manifest["operations"] = ops;
    std::ofstream ofs(out);
    ofs << manifest.dump(2) << "\n";
    const std::string summary = "Operations: " + std::to_string(ops.size()) +
                                " (dry_run=" + (dryrun ? "1" : "0") + ") -> " + out;
    std::cout << summary << "\n";
    logger.info("organizer", summary);
    return 0;
}
