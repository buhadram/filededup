#include "json.hpp"
#include "json_interface.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#include "operation_journal.hpp"
#endif

#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

enum class DateSource {
    Embedded,
    FilesystemCreated,
    FilesystemModified,
};

bool normalize_date_string(std::string raw, std::string& out) {
    if (raw.empty()) return false;
    for (auto& c : raw) {
        if (c == ':' || c == 'T' || c == ' ' || c == '-' || c == 'Z') c = ' ';
    }
    std::istringstream iss(raw);
    int Y = 0, Mo = 0, D = 0, h = 0, mi = 0, s = 0;
    if (!(iss >> Y >> Mo >> D >> h >> mi >> s)) return false;
    if (Y < 1900 || Mo < 1 || Mo > 12 || D < 1 || D > 31) return false;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d_%02d-%02d-%02d", Y, Mo, D, h, mi, s);
    out = buf;
    return true;
}

bool format_ns_date(int64_t ns, std::string& out) {
    if (ns <= 0) return false;
    const std::time_t sec = static_cast<std::time_t>(ns / 1000000000LL);
    std::tm tm{};
    gmtime_r(&sec, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tm);
    out = buf;
    return true;
}

bool parse_embedded_date_json(const json& m, std::string& out) {
    if (!m.is_object()) return false;
    std::string raw;
    if (m.contains("metadata") && m["metadata"].is_object()) {
        const auto& mm = m["metadata"];
        for (const auto* k : {"date_time_original", "create_date", "media_create_date",
                              "creation_date", "creation_time", "recorded_date"}) {
            if (mm.contains(k) && mm[k].is_string()) {
                raw = mm[k].get<std::string>();
                break;
            }
        }
    }
    if (raw.empty() && m.contains("exif") && m["exif"].is_object()) {
        const auto& e = m["exif"];
        for (const auto* k : {"DateTimeOriginal", "CreateDate", "MediaCreateDate", "CreationDate"}) {
            if (e.contains(k) && e[k].is_string()) {
                raw = e[k].get<std::string>();
                break;
            }
        }
    }
    return normalize_date_string(raw, out);
}

std::string build_new_name(const std::string& dateprefix,
                           const std::string& origname,
                           bool lowercase) {
    std::string newname = dateprefix + "_" + origname;
    if (lowercase) {
        for (char& c : newname) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return newname;
}

std::string unique_dest(const fs::path& dir, const std::string& desired) {
    fs::path target = dir / desired;
    if (!fs::exists(target)) return target.string();
    const std::string stem = fs::path(desired).stem().string();
    const std::string ext = fs::path(desired).extension().string();
    int i = 1;
    while (true) {
        target = dir / (stem + "_" + std::to_string(i++) + ext);
        if (!fs::exists(target)) return target.string();
    }
}

void print_usage() {
    std::cout
        << "Usage: file_renamer [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>          Storage backend (default: lmdb)\n"
        << "  --db <path>                    Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --input <path>                 Inventory manifest for JSON mode\n"
        << "  --metadata <path>              Metadata manifest for JSON mode\n"
        << "  --output <path>                Rename operations manifest for JSON mode\n"
        << "  --suggestions <path>           Missing-date suggestions JSON (default: rename_suggestions.json)\n"
        << "  --date-source <src>            embedded|filesystem-created|filesystem-modified (default: embedded)\n"
        << "  --lowercase                    Lowercase full renamed filename including extension\n"
        << "  --dry-run                      Record planned renames without mutating files\n"
        << "  -h, --help                     Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv = "file_inventory.json";
    std::string meta = "file_metadata.json";
    std::string out = "rename_operations.json";
    std::string suggestions_path = "rename_suggestions.json";
    DateSource date_source = DateSource::Embedded;
    std::string date_source_name = "embedded";
    bool lowercase = false;
    bool dryrun = false;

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
        } else if (a == "--input" && i + 1 < argc) {
            inv = argv[++i];
        } else if (a == "--metadata" && i + 1 < argc) {
            meta = argv[++i];
        } else if (a == "--output" && i + 1 < argc) {
            out = argv[++i];
        } else if (a == "--suggestions" && i + 1 < argc) {
            suggestions_path = argv[++i];
        } else if (a == "--date-source" && i + 1 < argc) {
            const std::string val = argv[++i];
            date_source_name = val;
            if (val == "embedded") date_source = DateSource::Embedded;
            else if (val == "filesystem-created") date_source = DateSource::FilesystemCreated;
            else if (val == "filesystem-modified") date_source = DateSource::FilesystemModified;
            else {
                std::cerr << "Invalid --date-source value: " << val
                          << " (expected embedded|filesystem-created|filesystem-modified)\n";
                return 2;
            }
        } else if (a == "--lowercase") {
            lowercase = true;
        } else if (a == "--dry-run") {
            dryrun = true;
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

        if (!dryrun) {
            const auto rec_sum = filededup::reconcile_pending_operations(store, "rename");
            if (rec_sum.completed || rec_sum.needs_review || rec_sum.failed) {
                std::cout << "Reconciled pending rename operations: completed="
                          << rec_sum.completed << ", needs_review=" << rec_sum.needs_review
                          << ", failed=" << rec_sum.failed << "\n";
            }
        }

        std::vector<filededup::CatalogFileRecord> files;
        store.for_each_file([&](const filededup::CatalogFileRecord& rec) {
            files.push_back(rec);
            return true;
        });

        json suggestions = json::array();
        std::size_t renamed = 0, planned = 0, skipped = 0, failed = 0, needs_review = 0;

        for (const auto& rec : files) {
            std::string dateprefix;
            bool has_date = false;
            if (date_source == DateSource::Embedded) {
                if (auto meta_rec = store.get_metadata(rec.file_id)) {
                    has_date = normalize_date_string(meta_rec->date_time_original, dateprefix);
                }
            } else if (date_source == DateSource::FilesystemCreated) {
                has_date = format_ns_date(rec.ctime_ns, dateprefix);
            } else {
                has_date = format_ns_date(rec.mtime_ns, dateprefix);
            }

            if (!has_date) {
                std::string cand_date;
                std::string cand_source = "none";
                if (format_ns_date(rec.ctime_ns, cand_date)) {
                    cand_source = "filesystem-created";
                } else if (format_ns_date(rec.mtime_ns, cand_date)) {
                    cand_source = "filesystem-modified";
                }
                const std::string origname = fs::path(rec.path).filename().string();
                suggestions.push_back({
                    {"file_id", rec.file_id},
                    {"path", rec.path},
                    {"reason", "No valid date from selected source: " + date_source_name},
                    {"candidate_name", cand_date.empty() ? json(nullptr)
                                                         : json(build_new_name(cand_date, origname, lowercase))},
                    {"candidate_date_source", cand_source},
                    {"suggestion_only", true}
                });
                filededup::CatalogOperation skip_op;
                skip_op.file_id = rec.file_id;
                skip_op.workflow = "rename";
                skip_op.status = filededup::CatalogOperationStatus::Planned;
                skip_op.old_path = rec.path;
                skip_op.new_path = rec.path;
                skip_op.reason = "skipped:no_usable_date";
                store.append_operation(skip_op);
                ++skipped;
                continue;
            }

            const std::string origname = fs::path(rec.path).filename().string();
            const std::string newname = build_new_name(dateprefix, origname, lowercase);
            const std::string dst = unique_dest(fs::path(rec.path).parent_path(), newname);
            const std::string reason = date_source_name + (lowercase ? ";lowercase" : "");
            const auto outcome = filededup::execute_journaled_move(
                store, rec, dst, "rename", reason, dryrun);
            switch (outcome) {
                case filededup::JournalMoveOutcome::Planned: ++planned; break;
                case filededup::JournalMoveOutcome::Completed: ++renamed; break;
                case filededup::JournalMoveOutcome::Failed: ++failed; break;
                case filededup::JournalMoveOutcome::NeedsReview: ++needs_review; break;
            }
        }

        if (!suggestions.empty()) {
            json smanifest = {
                {"schema_version", "1.0"},
                {"tool", "file_renamer"},
                {"date_source", date_source_name},
                {"suggestions", std::move(suggestions)}
            };
            std::string write_err;
            if (!filededup::write_json_manifest(suggestions_path, smanifest, &write_err)) {
                std::cerr << "Warning: failed writing suggestions file: " << write_err << "\n";
            }
        }

        std::cout << "Rename operations: " << files.size()
                  << " (date_source=" << date_source_name
                  << ", lowercase=" << lowercase
                  << ", dry_run=" << dryrun
                  << ", renamed=" << renamed
                  << ", planned=" << planned
                  << ", skipped=" << skipped
                  << ", needs_review=" << needs_review
                  << ", failed=" << failed << ") -> " << db_path << "\n";
        return 0;
#endif
    }

    // JSON mode (--storage json)
    std::ifstream ifs(inv);
    json ij;
    if (ifs) ifs >> ij;
    std::ifstream mfs(meta);
    json mj;
    if (mfs) mfs >> mj;

    std::map<std::string, json> id2meta;
    if (mj.is_object() && mj.contains("files")) {
        for (auto& f : mj["files"]) id2meta[f["file_id"].get<std::string>()] = f;
    }

    json ops = json::array();
    json suggestions = json::array();
    if (ij.contains("files")) {
        for (auto& f : ij["files"]) {
            std::string fid = f["file_id"].get<std::string>();
            std::string path = f["path"].get<std::string>();
            json m = id2meta.count(fid) ? id2meta[fid] : json(nullptr);
            std::string dateprefix;
            bool has_date = false;
            if (date_source == DateSource::Embedded) {
                has_date = parse_embedded_date_json(m, dateprefix);
            } else if (date_source == DateSource::FilesystemCreated &&
                       f.contains("filesystem") && f["filesystem"].contains("created_time") &&
                       f["filesystem"]["created_time"].is_object()) {
                has_date = normalize_date_string(
                    f["filesystem"]["created_time"].value("value", ""), dateprefix);
            } else if (date_source == DateSource::FilesystemModified &&
                       f.contains("filesystem") && f["filesystem"].contains("modified_time") &&
                       f["filesystem"]["modified_time"].is_object()) {
                has_date = normalize_date_string(
                    f["filesystem"]["modified_time"].value("value", ""), dateprefix);
            }

            if (!has_date) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "skipped"},
                    {"reason", "No valid date from selected source: " + date_source_name}
                });
                suggestions.push_back({
                    {"file_id", fid},
                    {"path", path},
                    {"reason", "No valid date from selected source: " + date_source_name},
                    {"suggestion_only", true}
                });
                continue;
            }
            const std::string origname = fs::path(path).filename().string();
            const std::string newname = build_new_name(dateprefix, origname, lowercase);
            const std::string dst = unique_dest(fs::path(path).parent_path(), newname);
            if (dryrun) {
                ops.push_back({
                    {"file_id", fid},
                    {"status", "planned"},
                    {"old_path", path},
                    {"new_path", dst},
                    {"metadata_source", date_source_name}
                });
                continue;
            }
            std::error_code ec;
            fs::rename(path, dst, ec);
            json o;
            o["file_id"] = fid;
            o["status"] = ec ? "failed" : "renamed";
            o["old_path"] = path;
            o["new_path"] = dst;
            o["metadata_source"] = date_source_name;
            if (ec) o["reason"] = ec.message();
            ops.push_back(o);
        }
    }

    if (!suggestions.empty()) {
        json smanifest = {
            {"schema_version", "1.0"},
            {"tool", "file_renamer"},
            {"date_source", date_source_name},
            {"suggestions", std::move(suggestions)}
        };
        filededup::write_json_manifest(suggestions_path, smanifest);
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "file_renamer";
    manifest["date_source"] = date_source_name;
    manifest["lowercase"] = lowercase;
    manifest["dry_run"] = dryrun;
    manifest["operations"] = ops;
    std::ofstream ofs(out);
    ofs << manifest.dump(2) << "\n";
    std::cout << "Rename operations: " << ops.size() << " (lowercase=" << lowercase << ") -> " << out << "\n";
    return 0;
}
