#include <nlohmann/json.hpp>
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#include "json_interface.hpp"
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <ostream>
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

enum class OutputFormat {
    Table,
    Csv,
};

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
// One row of --list-files. Every field is display-ready text.
struct ListingRow {
    std::string file_id;
    std::string path;     // full path exactly as stored
    std::string created;  // UTC ISO 8601 from ctime_ns; empty when the catalog holds no timestamp
    std::string sha256;   // first kShortHashChars hex digits of the full SHA-256; empty when absent
};

constexpr std::size_t kShortHashChars = 12;

using RowVisitor = std::function<bool(const ListingRow&)>;
// Calls the visitor once per row, in order. Returns false and sets *err if rows cannot be read.
using RowSource = std::function<bool(const RowVisitor&, std::string*)>;

// Length of the UTF-8 sequence starting at s[i], or 0 when it is malformed: bad continuation
// byte, overlong form, surrogate, beyond U+10FFFF, or truncated. cp receives the code point.
std::size_t utf8_sequence_at(const std::string& s, std::size_t i, uint32_t& cp) {
    const auto lead = static_cast<unsigned char>(s[i]);
    if (lead < 0x80) {
        cp = lead;
        return 1;
    }
    std::size_t len = 0;
    uint32_t min_cp = 0;
    if ((lead & 0xE0) == 0xC0) {
        len = 2;
        cp = lead & 0x1Fu;
        min_cp = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
        len = 3;
        cp = lead & 0x0Fu;
        min_cp = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
        len = 4;
        cp = lead & 0x07u;
        min_cp = 0x10000;
    } else {
        return 0;
    }
    if (i + len > s.size()) return 0;
    for (std::size_t k = 1; k < len; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b & 0x3Fu);
    }
    if (cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return len;
}

// Makes text safe for one table cell. Control characters and malformed bytes become '?', so a
// file never spans several lines and each valid character occupies one column.
std::string table_safe(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        uint32_t cp = 0;
        const std::size_t len = utf8_sequence_at(s, i, cp);
        if (len == 0) {
            out += '?';
            ++i;
            continue;
        }
        const bool control = cp < 0x20 || (cp >= 0x7F && cp <= 0x9F);
        if (control) out += '?';
        else out.append(s, i, len);
        i += len;
    }
    return out;
}

// Number of code points in UTF-8 text (continuation bytes do not count).
std::size_t code_points(const std::string& s) {
    std::size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

std::string padded(const std::string& text, std::size_t width, bool right_align) {
    const std::size_t used = code_points(text);
    const std::string fill(used < width ? width - used : 0, ' ');
    return right_align ? fill + text : text + fill;
}

// Quotes a CSV field per RFC 4180 when it contains a comma, quote, CR, or LF.
std::string csv_field(const std::string& value) {
    if (value.find_first_of(",\"\r\n") == std::string::npos) return value;
    std::string quoted = "\"";
    for (const char c : value) {
        if (c == '"') quoted += '"';
        quoted += c;
    }
    return quoted + '"';
}

// Table cells in column order: file_id, path, created, sha256.
std::array<std::string, 4> table_cells(const ListingRow& row) {
    return {row.file_id, table_safe(row.path), row.created, row.sha256};
}

// Two passes over the same row source: the first measures column widths, the second prints.
// Nothing is buffered, so memory does not grow with the number of files.
bool write_table(const RowSource& rows, std::ostream& out, std::string* err) {
    const std::array<std::string, 4> headers{"file_id", "path", "created", "sha256"};
    constexpr std::array<bool, 4> right_align{true, false, false, false};

    std::array<std::size_t, 4> width{};
    for (std::size_t c = 0; c < headers.size(); ++c) width[c] = headers[c].size();

    const bool measured = rows(
        [&](const ListingRow& row) {
            const auto cells = table_cells(row);
            for (std::size_t c = 0; c < cells.size(); ++c) {
                width[c] = std::max(width[c], code_points(cells[c]));
            }
            return true;
        },
        err);
    if (!measured) return false;

    const auto rule = [&] {
        out << '+';
        for (const std::size_t w : width) out << std::string(w + 2, '-') << '+';
        out << '\n';
    };
    const auto line = [&](const std::array<std::string, 4>& cells) {
        out << '|';
        for (std::size_t c = 0; c < cells.size(); ++c) {
            out << ' ' << padded(cells[c], width[c], right_align[c]) << " |";
        }
        out << '\n';
    };

    rule();
    line(headers);
    rule();
    const bool printed = rows(
        [&](const ListingRow& row) {
            line(table_cells(row));
            return true;
        },
        err);
    if (!printed) return false;
    rule();
    return true;
}

bool write_csv(const RowSource& rows, std::ostream& out, std::string* err) {
    out << "file_id,path,created,sha256\n";
    return rows(
        [&](const ListingRow& row) {
            out << csv_field(row.file_id) << ',' << csv_field(row.path) << ',' << csv_field(row.created) << ','
                << csv_field(row.sha256) << '\n';
            return true;
        },
        err);
}

ListingRow listing_row(const filededup::CatalogFileRecord& rec) {
    ListingRow row;
    row.file_id = std::to_string(rec.file_id);
    row.path = rec.path;
    // Display full (absolute) paths: absolutize any legacy relative paths
    // stored by older organizer runs against the current directory.
    if (!row.path.empty() && std::filesystem::path(row.path).is_relative()) {
        std::error_code ec;
        const auto abs_path = std::filesystem::absolute(row.path, ec);
        if (!ec) row.path = abs_path.lexically_normal().string();
    }
    // ctime_ns is the birth time when the filesystem reports it, otherwise the inode change time.
    if (rec.ctime_ns > 0) {
        row.created = filededup::format_utc_iso8601(static_cast<std::time_t>(rec.ctime_ns / 1000000000));
    }
    if (rec.has_full_sha256) {
        row.sha256 = filededup::sha256_raw_to_hex(rec.full_sha256).substr(0, kShortHashChars);
    }
    return row;
}
#endif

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
        << "  --list-files              List every catalog file (LMDB only) instead of the summary\n"
        << "  --format <table|csv>      Output format for --list-files (default: table)\n"
        << "  --missing                 With --list-files: list only files marked missing (LMDB only)\n"
        << "  -h, --help                Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::string inv = "file_inventory.json", meta = "file_metadata.json", groups = "duplicate_groups.json";
    std::string recs = "duplicate_recommendations.json", ops = "file_operations.json", ren = "rename_operations.json";
    bool list_files = false;
    bool missing_only = false;
    std::optional<OutputFormat> format_arg;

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
        } else if (a == "--list-files") {
            list_files = true;
        } else if (a == "--missing") {
            missing_only = true;
        } else if (a == "--format" && i + 1 < argc) {
            const std::string val = argv[++i];
            if (val == "table") format_arg = OutputFormat::Table;
            else if (val == "csv") format_arg = OutputFormat::Csv;
            else {
                std::cerr << "Invalid --format value: " << val << " (expected table|csv)\n";
                return 2;
            }
        } else {
            std::cerr << "Unknown or incomplete argument: " << a << "\n";
            return 2;
        }
    }

    if (format_arg && !list_files) {
        std::cerr << "--format requires --list-files\n";
        return 2;
    }
    if (missing_only && !list_files) {
        std::cerr << "--missing requires --list-files\n";
        return 2;
    }
    if (list_files && storage == StorageMode::Json) {
        std::cerr << "--list-files requires --storage lmdb\n";
        return 2;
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

        if (list_files) {
            const OutputFormat format = format_arg.value_or(OutputFormat::Table);
            std::string read_err;
            auto snapshot = store.begin_read(&read_err);
            if (!snapshot) {
                std::cerr << "Cannot read LMDB catalog '" << db_path << "': " << read_err << "\n";
                return 1;
            }
            // Both passes of the table writer read through this one snapshot.
            const RowSource rows = [&](const RowVisitor& visit, std::string* err) {
                return snapshot->for_each_file(
                    [&](const filededup::CatalogFileRecord& rec) {
                        if (missing_only &&
                            rec.scan_status != filededup::ScanStatus::Missing) {
                            return true;  // skip non-missing rows
                        }
                        return visit(listing_row(rec));
                    },
                    err);
            };
            const bool ok = format == OutputFormat::Csv ? write_csv(rows, std::cout, &read_err)
                                                        : write_table(rows, std::cout, &read_err);
            if (!ok) {
                std::cerr << "Cannot list files in LMDB catalog '" << db_path << "': " << read_err << "\n";
                return 1;
            }
            return 0;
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
