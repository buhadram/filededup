#include "json.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using json = nlohmann::json;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

std::size_t arrsize(const json& j, const char* k) {
    if (j.is_object() && j.contains(k) && j[k].is_array()) return j[k].size();
    return 0;
}

void print_usage() {
    std::cout
        << "Usage: reporter [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>     Storage backend (default: lmdb)\n"
        << "  --db <path>               Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --inventory <path>        Inventory manifest for JSON mode\n"
        << "  --metadata <path>         Metadata manifest for JSON mode\n"
        << "  --groups <path>           Duplicate groups manifest for JSON mode\n"
        << "  --recommendations <path>  Recommendations manifest for JSON mode\n"
        << "  --operations <path>       Organizer operations manifest for JSON mode\n"
        << "  --renames <path>          Renamer operations manifest for JSON mode\n"
        << "  -h, --help                Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv = "file_inventory.json", meta = "file_metadata.json", groups = "duplicate_groups.json";
    std::string recs = "duplicate_recommendations.json", ops = "file_operations.json", ren = "rename_operations.json";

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
        } else if (a == "--metadata" && i + 1 < argc) {
            meta = argv[++i];
        } else if (a == "--groups" && i + 1 < argc) {
            groups = argv[++i];
        } else if (a == "--recommendations" && i + 1 < argc) {
            recs = argv[++i];
        } else if (a == "--operations" && i + 1 < argc) {
            ops = argv[++i];
        } else if (a == "--renames" && i + 1 < argc) {
            ren = argv[++i];
        } else {
            std::cerr << "Unknown or incomplete argument: " << a << "\n";
            return 2;
        }
    }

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
            std::cerr << "Cannot open LMDB catalog '" << db_path << "': " << open_err
                      << ". Initialize it explicitly with: filededup catalog init --db "
                      << db_path << "\n";
            return 1;
        }

        const std::size_t files_scanned = static_cast<std::size_t>(store.count_files());
        const std::size_t zero_byte = store.find_files_by_size(0).size();

        std::size_t exact_groups = 0, similar_groups = 0;
        store.for_each_duplicate_group([&](const filededup::CatalogDuplicateGroup& g) {
            if (g.detection_type == filededup::DetectionType::Exact) ++exact_groups;
            else ++similar_groups;
            return true;
        });

        std::size_t dup_candidates = 0, manual_review = 0;
        store.for_each_recommendation([&](const filededup::CatalogRecommendation& r) {
            if (r.decision == filededup::RecommendationDecision::Review) ++manual_review;
            for (const auto& ms : r.scores) {
                if (ms.action == filededup::MemberAction::Move) ++dup_candidates;
            }
            return true;
        });

        std::size_t renamed = 0, no_date = 0, moved = 0, op_failed = 0, needs_review = 0;
        store.for_each_operation([&](const filededup::CatalogOperation& op) {
            if (op.workflow == "rename") {
                if (op.status == filededup::CatalogOperationStatus::Completed) ++renamed;
                else if (op.reason == "skipped:no_usable_date") ++no_date;
            } else if (op.workflow == "organize") {
                if (op.status == filededup::CatalogOperationStatus::Completed) ++moved;
            }
            if (op.status == filededup::CatalogOperationStatus::Failed) ++op_failed;
            else if (op.status == filededup::CatalogOperationStatus::NeedsReview) ++needs_review;
            return true;
        });

        std::size_t logged_errors = 0;
        store.for_each_error([&](const filededup::CatalogErrorRecord&) {
            ++logged_errors;
            return true;
        });

        std::cout << "FILE MANAGEMENT SUMMARY\n";
        std::cout << "=======================\n";
        std::cout << "Total files scanned:          " << files_scanned << "\n";
        std::cout << "Exact duplicate groups:       " << exact_groups << "\n";
        std::cout << "Similar media groups:         " << similar_groups << "\n";
        std::cout << "Duplicate files identified:   " << dup_candidates << "\n";
        std::cout << "Zero-byte files:              " << zero_byte << "\n";
        std::cout << "Files renamed:                " << renamed << "\n";
        std::cout << "Files without date metadata:  " << no_date << "\n";
        std::cout << "Files moved to review:        " << moved << "\n";
        std::cout << "Manual review required:       " << manual_review << "\n";
        std::cout << "Operations needing review:    " << needs_review << "\n";
        std::cout << "Operation errors:             " << op_failed << "\n";
        std::cout << "Logged errors:                " << logged_errors << "\n";
        return 0;
#endif
    }

    auto load = [&](const std::string& p) {
        std::ifstream f(p);
        json j;
        if (f) f >> j;
        return j;
    };
    json I = load(inv), G = load(groups), R = load(recs), O = load(ops), N = load(ren);

    std::size_t files_scanned = arrsize(I, "files");
    std::size_t exact_groups = 0, similar_groups = 0;
    if (G.is_object() && G.contains("duplicate_groups")) {
        for (auto& g : G["duplicate_groups"]) {
            if (g.value("detection_type", "") == "exact") exact_groups++;
            else similar_groups++;
        }
    }
    std::size_t dup_candidates = 0;
    if (R.is_object() && R.contains("recommendations")) {
        for (auto& r : R["recommendations"]) {
            if (r.contains("move_file_ids")) dup_candidates += r["move_file_ids"].size();
        }
    }
    std::size_t zero_byte = 0;
    if (I.is_object() && I.contains("files")) {
        for (auto& f : I["files"]) if (f.value("size_bytes", 0) == 0) zero_byte++;
    }
    std::size_t renamed = 0, no_date = 0;
    if (N.is_object() && N.contains("operations")) {
        for (auto& o : N["operations"]) {
            if (o.value("status", "") == "renamed") renamed++;
            if (o.value("status", "") == "skipped") no_date++;
        }
    }
    std::size_t moved = 0, errors = 0;
    if (O.is_object() && O.contains("operations")) {
        for (auto& o : O["operations"]) {
            if (o.value("status", "") == "moved") moved++;
            if (o.value("status", "") == "failed") errors++;
        }
    }
    std::size_t manual_review = 0;
    if (R.is_object() && R.contains("recommendations")) {
        for (auto& r : R["recommendations"]) {
            if (r.value("decision", "") == "REVIEW") manual_review++;
        }
    }

    std::cout << "FILE MANAGEMENT SUMMARY\n";
    std::cout << "=======================\n";
    std::cout << "Total files scanned:          " << files_scanned << "\n";
    std::cout << "Exact duplicate groups:       " << exact_groups << "\n";
    std::cout << "Similar media groups:         " << similar_groups << "\n";
    std::cout << "Duplicate files identified:   " << dup_candidates << "\n";
    std::cout << "Zero-byte files:              " << zero_byte << "\n";
    std::cout << "Files renamed:                " << renamed << "\n";
    std::cout << "Files without date metadata:  " << no_date << "\n";
    std::cout << "Files moved to review:        " << moved << "\n";
    std::cout << "Manual review required:       " << manual_review << "\n";
    std::cout << "Operation errors:             " << errors << "\n";
    return 0;
}
