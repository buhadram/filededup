#include "config.hpp"
#include <nlohmann/json.hpp>
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

enum class StorageMode {
    Lmdb,
    Json,
};

struct ScoringWeights {
    double w_mc = 0.30;
    double w_od = 0.20;
    double w_res = 0.20;
    double w_fmt = 0.10;
    double w_ir = 0.10;
    double w_fs = 0.05;
    double w_fn = 0.05;
    int gap = 10;
};

std::string lower_ext(const std::string& p) {
    std::string e = fs::path(p).extension().string();
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

double format_score(const std::string& path) {
    const std::string e = lower_ext(path);
    if (e == ".raw" || e == ".dng" || e == ".cr2" || e == ".nef") return 100.0;
    if (e == ".png" || e == ".tif" || e == ".tiff") return 90.0;
    if (e == ".jpg" || e == ".jpeg") return 70.0;
    if (e == ".mp4" || e == ".mov" || e == ".mkv") return 80.0;
    if (e == ".flac" || e == ".wav") return 90.0;
    if (e == ".mp3") return 70.0;
    if (e == ".pdf") return 80.0;
    return 50.0;
}

double filename_quality(const std::string& path) {
    const std::string fnm = fs::path(path).filename().string();
    double fq = 60.0;
    if (fnm.find("IMG_") == std::string::npos && fnm.find("DSC") == std::string::npos) {
        fq = 85.0;
    }
    if (fnm.size() > 20) fq = std::min(100.0, fq + 10.0);
    return fq;
}

ScoringWeights load_weights(const std::string& cfg_path) {
    ScoringWeights sw;
    std::ifstream cfs(cfg_path);
    if (!cfs) return sw;
    json cj;
    try {
        cfs >> cj;
    } catch (...) {
        return sw;
    }
    if (cj.is_object() && cj.contains("weights") && cj["weights"].is_object()) {
        const auto& w = cj["weights"];
        if (w.contains("metadata_completeness")) sw.w_mc = w["metadata_completeness"];
        if (w.contains("original_date")) sw.w_od = w["original_date"];
        if (w.contains("resolution")) sw.w_res = w["resolution"];
        if (w.contains("format_quality")) sw.w_fmt = w["format_quality"];
        if (w.contains("information_richness")) sw.w_ir = w["information_richness"];
        if (w.contains("filesystem_timestamp")) sw.w_fs = w["filesystem_timestamp"];
        if (w.contains("filename_quality")) sw.w_fn = w["filename_quality"];
    }
    if (cj.is_object() && cj.contains("review_score_gap")) {
        sw.gap = cj["review_score_gap"];
    }
    return sw;
}

void print_usage() {
    std::cout
        << "Usage: duplicate_evaluator [options]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>   Storage backend (default: lmdb)\n"
        << "  --db <path>             Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --groups <path>         Duplicate groups manifest for JSON mode\n"
        << "  --inventory <path>      Inventory manifest for JSON mode\n"
        << "  --metadata <path>       Metadata manifest for JSON mode\n"
        << "  --config <path>         Scoring rules JSON (default: config/scoring_rules.json, then installed config or built-in defaults)\n"
        << "  --output <path>         Output recommendations manifest for JSON mode\n"
        << "  -h, --help              Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string groups = "duplicate_groups.json";
    std::string inv = "file_inventory.json";
    std::string meta = "file_metadata.json";
    std::string cfg = "config/scoring_rules.json";
    bool cfg_explicit = false;
    std::string out = "duplicate_recommendations.json";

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
        } else if (a == "--groups" && i + 1 < argc) {
            groups = argv[++i];
        } else if (a == "--inventory" && i + 1 < argc) {
            inv = argv[++i];
        } else if (a == "--metadata" && i + 1 < argc) {
            meta = argv[++i];
        } else if (a == "--config" && i + 1 < argc) {
            cfg = argv[++i];
            cfg_explicit = true;
        } else if (a == "--output" && i + 1 < argc) {
            out = argv[++i];
        } else {
            std::cerr << "Unknown or incomplete argument: " << a << "\n";
            return 2;
        }
    }

    if (!cfg_explicit && !fs::exists(cfg)) {
#ifdef FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR
        constexpr std::string_view relative = FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR;
#else
        constexpr std::string_view relative;
#endif
#ifdef FILEDEDUP_DEFAULT_SYSCONFDIR
        constexpr std::string_view baked = FILEDEDUP_DEFAULT_SYSCONFDIR;
#else
        constexpr std::string_view baked;
#endif
        for (const auto& installed_cfg : filededup::installed_config_candidates(
                 argc > 0 ? argv[0] : nullptr, relative, baked, "scoring_rules.json")) {
            if (fs::exists(installed_cfg)) {
                cfg = installed_cfg.string();
                break;
            }
        }
    }

    const ScoringWeights sw = load_weights(cfg);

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

        // Collect groups first so per-member lookups do not nest MDB_RDONLY txns on the same thread.
        std::vector<filededup::CatalogDuplicateGroup> dup_groups;
        store.for_each_duplicate_group([&](const filededup::CatalogDuplicateGroup& g) {
            dup_groups.push_back(g);
            return true;
        });

        std::vector<filededup::CatalogRecommendation> recs;
        for (const auto& g : dup_groups) {
            if (g.member_file_ids.size() < 2) continue;

            struct MemberData {
                filededup::CatalogFileRecord file;
                std::optional<filededup::CatalogMediaMetadata> meta;
                double mc = 0.0, od = 0.0, res = 0.0, fmt = 0.0, ir = 0.0, fsr = 50.0, fn = 0.0;
                double total = 0.0;
            };
            std::vector<MemberData> members;
            members.reserve(g.member_file_ids.size());

            uint64_t maxpx = 1;
            uint64_t maxsize = 1;
            int64_t oldest_ctime = 0;
            for (uint64_t fid : g.member_file_ids) {
                auto frec = store.get_file_by_id(fid);
                if (!frec) continue;
                MemberData md;
                md.file = std::move(*frec);
                md.meta = store.get_metadata(fid);
                if (md.meta && md.meta->width > 0 && md.meta->height > 0) {
                    const uint64_t px = static_cast<uint64_t>(md.meta->width) *
                                        static_cast<uint64_t>(md.meta->height);
                    if (px > maxpx) maxpx = px;
                }
                if (md.file.size_bytes > maxsize) maxsize = md.file.size_bytes;
                if (md.file.has_birth_time && md.file.ctime_ns > 0 &&
                    (oldest_ctime == 0 || md.file.ctime_ns < oldest_ctime)) {
                    oldest_ctime = md.file.ctime_ns;
                }
                members.push_back(std::move(md));
            }
            if (members.size() < 2) continue;

            for (auto& md : members) {
                if (md.meta) {
                    md.mc = (md.meta->total_field_count > 0)
                                ? (100.0 * md.meta->non_null_field_count / md.meta->total_field_count)
                                : 0.0;
                    md.od = md.meta->date_time_original.empty() ? 0.0 : 100.0;
                    const uint64_t px = (md.meta->width > 0 && md.meta->height > 0)
                                            ? static_cast<uint64_t>(md.meta->width) *
                                                  static_cast<uint64_t>(md.meta->height)
                                            : 1;
                    md.res = 100.0 * static_cast<double>(px) / static_cast<double>(maxpx);
                } else {
                    md.res = 100.0 / static_cast<double>(maxpx);
                }
                md.fmt = format_score(md.file.path);
                md.ir = 100.0 * static_cast<double>(md.file.size_bytes) / static_cast<double>(maxsize);
                if (oldest_ctime > 0 && md.file.has_birth_time && md.file.ctime_ns > 0) {
                    md.fsr = (md.file.ctime_ns == oldest_ctime) ? 100.0 : 50.0;
                } else {
                    md.fsr = 50.0;
                }
                md.fn = filename_quality(md.file.path);
                md.total = sw.w_mc * md.mc + sw.w_od * md.od + sw.w_res * md.res +
                           sw.w_fmt * md.fmt + sw.w_ir * md.ir + sw.w_fs * md.fsr +
                           sw.w_fn * md.fn;
            }

            std::size_t keeper_idx = 0;
            if (g.detection_type == filededup::DetectionType::Exact && oldest_ctime > 0) {
                // Per Section 3.4: for byte-identical files, prefer older filesystem creation/birth time.
                for (std::size_t i = 0; i < members.size(); ++i) {
                    if (members[i].file.has_birth_time &&
                        members[i].file.ctime_ns == oldest_ctime) {
                        keeper_idx = i;
                        break;
                    }
                }
            } else {
                for (std::size_t i = 1; i < members.size(); ++i) {
                    if (members[i].total > members[keeper_idx].total) {
                        keeper_idx = i;
                    }
                }
            }

            const double maxscore = members[keeper_idx].total;
            double second = -1.0;
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (i != keeper_idx && members[i].total > second) second = members[i].total;
            }
            const bool close = (second >= 0.0 && (maxscore - second) <= sw.gap);

            filededup::RecommendationDecision decision = filededup::RecommendationDecision::Duplicate;
            if (g.detection_type != filededup::DetectionType::Exact) {
                decision = filededup::RecommendationDecision::PossibleDuplicate;
            } else if (!g.exact_confidence && close) {
                decision = filededup::RecommendationDecision::Review;
            }

            filededup::CatalogRecommendation rec;
            rec.group_id = g.group_id;
            rec.keep_file_id = members[keeper_idx].file.file_id;
            rec.decision = decision;
            rec.scores.reserve(members.size());

            for (std::size_t i = 0; i < members.size(); ++i) {
                filededup::CatalogMemberScore ms;
                ms.file_id = members[i].file.file_id;
                ms.score = static_cast<int32_t>(std::lround(members[i].total));
                if (i == keeper_idx) {
                    ms.action = filededup::MemberAction::Keep;
                } else if (decision == filededup::RecommendationDecision::Duplicate) {
                    ms.action = filededup::MemberAction::Move;
                } else {
                    ms.action = filededup::MemberAction::Review;
                }
                rec.scores.push_back(ms);
            }

            const auto& k = members[keeper_idx];
            if (g.detection_type == filededup::DetectionType::Exact && oldest_ctime > 0) {
                rec.reasons.push_back("Oldest filesystem birth time among byte-identical files");
            }
            if (k.od == 100.0) rec.reasons.push_back("Original capture date available");
            if (k.res >= 99.0) rec.reasons.push_back("Highest image resolution");
            if (k.mc >= 80.0) rec.reasons.push_back("Metadata completeness");
            if (k.fmt >= 90.0) rec.reasons.push_back("High format quality");
            if (rec.reasons.empty()) rec.reasons.push_back("Highest weighted score");

            recs.push_back(std::move(rec));
        }

        std::string txn_err;
        const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
            if (!batch.clear_recommendations(&txn_err)) return false;
            for (const auto& rec : recs) {
                if (!batch.put_recommendation(rec, &txn_err)) return false;
            }
            return true;
        }, &txn_err);
        if (!ok) {
            std::cerr << "Failed writing recommendations: " << txn_err << "\n";
            return 1;
        }

        std::cout << "Evaluated " << recs.size() << " groups -> " << db_path << "\n";
        return 0;
#endif
    }

    // JSON mode (--storage json)
    std::ifstream gfs(groups);
    json gj;
    if (gfs) gfs >> gj;
    std::ifstream ifs(inv);
    json ij;
    if (ifs) ifs >> ij;
    std::ifstream mfs(meta);
    json mj;
    if (mfs) mfs >> mj;

    std::map<std::string, std::string> id2path;
    std::map<std::string, long long> id2size;
    if (ij.contains("files")) {
        for (auto& f : ij["files"]) {
            id2path[f["file_id"]] = f["path"];
            id2size[f["file_id"]] = f.value("size_bytes", 0);
        }
    }
    std::map<std::string, json> id2meta;
    if (mj.is_object() && mj.contains("files")) {
        for (auto& f : mj["files"]) {
            if (f.contains("file_id") && f["file_id"].is_string()) {
                id2meta[f["file_id"].get<std::string>()] = f;
            }
        }
    }

    json recs = json::array();
    if (gj.contains("duplicate_groups")) {
        for (auto& g : gj["duplicate_groups"]) {
            std::string gid = g["group_id"];
            std::string dtype = g.value("detection_type", "exact");
            std::vector<std::string> ids;
            for (auto& id : g["files"]) ids.push_back(id.get<std::string>());

            std::map<std::string, double> mc, od, res, fmt, ir, fsr, fn, score;
            long long maxpx = 1;
            long long maxsize = 1;
            for (auto& id : ids) {
                auto mit = id2meta.find(id);
                long long px = 1;
                if (mit != id2meta.end() && mit->second.contains("metadata") &&
                    mit->second["metadata"].is_object()) {
                    auto& mm = mit->second["metadata"];
                    if (mm.contains("width") && mm.contains("height")) {
                        try {
                            px = static_cast<long long>(mm["width"].get<double>()) *
                                 static_cast<long long>(mm["height"].get<double>());
                        } catch (...) {}
                    }
                }
                if (px > maxpx) maxpx = px;
                if (id2size[id] > maxsize) maxsize = id2size[id];
            }
            for (auto& id : ids) {
                auto mit = id2meta.find(id);
                json m = (mit != id2meta.end()) ? mit->second : json(nullptr);
                int cnt = 0, total = 0;
                if (m.is_object() && m.contains("metadata") && m["metadata"].is_object()) {
                    for (auto it = m["metadata"].begin(); it != m["metadata"].end(); ++it) {
                        total++;
                        if (!it.value().is_null()) cnt++;
                    }
                }
                mc[id] = (total > 0) ? (100.0 * cnt / total) : 0.0;
                bool hasdate = (m.is_object() && m.contains("metadata") && m["metadata"].is_object() &&
                                m["metadata"].contains("date_time_original") &&
                                !m["metadata"]["date_time_original"].is_null());
                od[id] = hasdate ? 100.0 : 0.0;
                long long px = 1;
                if (m.is_object() && m.contains("metadata") && m["metadata"].is_object() &&
                    m["metadata"].contains("width") && m["metadata"].contains("height")) {
                    try {
                        px = static_cast<long long>(m["metadata"]["width"].get<double>()) *
                             static_cast<long long>(m["metadata"]["height"].get<double>());
                    } catch (...) {}
                }
                res[id] = 100.0 * px / maxpx;
                fmt[id] = format_score(id2path[id]);
                ir[id] = 100.0 * id2size[id] / maxsize;
                fsr[id] = 50.0;
                fn[id] = filename_quality(id2path[id]);
                score[id] = sw.w_mc * mc[id] + sw.w_od * od[id] + sw.w_res * res[id] +
                            sw.w_fmt * fmt[id] + sw.w_ir * ir[id] + sw.w_fs * fsr[id] +
                            sw.w_fn * fn[id];
            }

            std::string keeper = ids[0];
            for (auto& id : ids) if (score[id] > score[keeper]) keeper = id;

            double maxscore = score[keeper];
            double second = -1;
            for (auto& id : ids) if (id != keeper && score[id] > second) second = score[id];
            bool close = (second >= 0 && (maxscore - second) <= sw.gap);

            std::vector<std::string> moveids;
            for (auto& id : ids) if (id != keeper) moveids.push_back(id);

            std::string decision;
            if (dtype.rfind("similar_", 0) == 0) decision = "POSSIBLE_DUPLICATE";
            else if (dtype == "exact") decision = "DUPLICATE";
            else decision = close ? "REVIEW" : "DUPLICATE";

            if (decision == "REVIEW" || decision == "POSSIBLE_DUPLICATE") moveids.clear();

            json r;
            r["group_id"] = gid;
            r["keep_file_id"] = keeper;
            r["move_file_ids"] = moveids;
            r["decision"] = decision;
            r["scores"] = json::object();
            for (auto& id : ids) r["scores"][id] = static_cast<int>(std::round(score[id]));
            r["reason"] = json::array();
            if (od[keeper] == 100) r["reason"].push_back("Original capture date available");
            if (res[keeper] >= 99) r["reason"].push_back("Highest image resolution");
            if (mc[keeper] >= 80) r["reason"].push_back("Metadata completeness");
            if (fmt[keeper] >= 90) r["reason"].push_back("High format quality");
            if (r["reason"].empty()) r["reason"].push_back("Highest weighted score");
            recs.push_back(r);
        }
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "duplicate_evaluator";
    manifest["recommendations"] = recs;
    std::ofstream ofs(out);
    if (!ofs) {
        std::cerr << "Cannot write output file: " << out << "\n";
        return 1;
    }
    ofs << manifest.dump(2) << "\n";
    ofs.close();
    if (!ofs) {
        std::cerr << "Failed writing output file: " << out << "\n";
        return 1;
    }
    std::cout << "Evaluated " << recs.size() << " groups -> " << out << "\n";
    return 0;
}
