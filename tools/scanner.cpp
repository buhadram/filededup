#include "config.hpp"
#include "hashing.hpp"
#include "json.hpp"
#include "json_interface.hpp"
#include "logger.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct FileStatInfo {
    uint64_t size_bytes = 0;
    uint32_t permissions = 0;
    bool has_inode = false;
    uint64_t inode = 0;
    bool has_device_id = false;
    uint64_t device_id = 0;
    bool has_created_time = false;
    std::time_t created_time_sec = 0;
    bool has_modified_time = false;
    std::time_t modified_time_sec = 0;
};

struct ScannedEntry {
    std::string file_id;
    fs::path abs_path;
    std::string filename;
    std::string extension;
    FileStatInfo stat_info;
    std::optional<std::string> sha256;
    std::string hash_error;
};

std::string ext_of(const std::string& name) {
    auto pos = name.find_last_of('.');
    if (pos == std::string::npos || pos == 0) return "";
    return name.substr(pos);
}

bool read_file_stat(const fs::path& path,
                    bool follow_symlinks,
                    FileStatInfo& out,
                    std::string& error_out) {
#ifdef __linux__
    struct statx stx{};
    const int flags = follow_symlinks ? 0 : AT_SYMLINK_NOFOLLOW;
    const unsigned int mask = STATX_BASIC_STATS | STATX_BTIME;
    if (::statx(AT_FDCWD, path.c_str(), flags, mask, &stx) == 0) {
        out.size_bytes = static_cast<uint64_t>(stx.stx_size);
        out.permissions = static_cast<uint32_t>(stx.stx_mode & 07777U);
        if (stx.stx_mask & STATX_INO) {
            out.has_inode = true;
            out.inode = static_cast<uint64_t>(stx.stx_ino);
        }
        out.has_device_id = true;
        out.device_id = static_cast<uint64_t>(makedev(stx.stx_dev_major, stx.stx_dev_minor));
        if ((stx.stx_mask & STATX_BTIME) && stx.stx_btime.tv_sec > 0) {
            out.has_created_time = true;
            out.created_time_sec = static_cast<std::time_t>(stx.stx_btime.tv_sec);
        }
        if (stx.stx_mask & STATX_MTIME) {
            out.has_modified_time = true;
            out.modified_time_sec = static_cast<std::time_t>(stx.stx_mtime.tv_sec);
        }
        return true;
    }
    if (errno != ENOSYS && errno != EINVAL) {
        error_out = std::string("statx failed: ") + std::strerror(errno);
        return false;
    }
#endif
    struct stat st{};
    const int rc = follow_symlinks ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st);
    if (rc != 0) {
        error_out = std::string("stat failed: ") + std::strerror(errno);
        return false;
    }
    out.size_bytes = static_cast<uint64_t>(st.st_size);
    out.permissions = static_cast<uint32_t>(st.st_mode & 07777U);
    out.has_inode = true;
    out.inode = static_cast<uint64_t>(st.st_ino);
    out.has_device_id = true;
    out.device_id = static_cast<uint64_t>(st.st_dev);
    out.has_created_time = false;
    out.has_modified_time = true;
    out.modified_time_sec = st.st_mtime;
    return true;
}

void print_usage() {
    std::cout
        << "Usage: filededup [roots...] [options]\n"
        << "       filededup catalog init [--db filededup.lmdb]\n"
        << "\n"
        << "Options:\n"
        << "  --config <path>          Load scanner settings from JSON config file\n"
        << "  --output <path>          Output inventory manifest (default: file_inventory.json)\n"
        << "  --exclude <pattern>      Exclude files/directories matching glob (repeatable)\n"
        << "  --include <pattern>      Include only files matching glob (repeatable)\n"
        << "  --follow-symlinks        Follow symbolic links during traversal\n"
        << "  --hash                   Compute SHA-256 content hashes during scan\n"
        << "  --threads <N>            Worker threads for hashing (default: 1)\n"
        << "  --workflow-id <id>       Override generated workflow identifier\n"
        << "  --log-level <level>      Log level: debug|info|warn|error (default: info)\n"
        << "  --log-file <path>        Append logs to file\n"
        << "  -h, --help               Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "catalog") {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
        std::cerr << "Catalog support is unavailable: rebuild with LMDB installed.\n";
        return 2;
#else
        if (argc < 3 || std::string(argv[2]) == "--help" || std::string(argv[2]) == "-h") {
            std::cout << "Usage: filededup catalog init [--db filededup.lmdb]\n";
            return argc < 3 ? 2 : 0;
        }
        if (std::string(argv[2]) != "init") {
            std::cerr << "Unknown catalog command. Use 'filededup catalog init --db <path>'.\n";
            return 2;
        }
        std::string db = "filededup.lmdb";
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--db" && i + 1 < argc) {
                db = argv[++i];
            } else if (arg == "--help" || arg == "-h") {
                std::cout << "Usage: filededup catalog init [--db filededup.lmdb]\n";
                return 0;
            } else {
                std::cerr << "Unknown or incomplete catalog init argument: " << arg << "\n";
                return 2;
            }
        }
        filededup::CatalogConfig config;
        config.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
        filededup::CatalogStore store;
        std::string error;
        if (!store.open(db, config, &error)) {
            std::cerr << "Failed to initialize catalog: " << error << "\n";
            return 1;
        }
        std::cout << "Initialized LMDB catalog: " << db << "\n";
        return 0;
#endif
    }

    // First pass: check --help and locate --config so config loads before CLI overrides.
    std::string config_path;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        }
        if (arg == "--config") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --config\n";
                return 2;
            }
            config_path = argv[++i];
        }
    }

    filededup::ScannerConfig config;
    if (!config_path.empty()) {
        std::string cfg_err;
        if (!filededup::load_scanner_config(config_path, config, &cfg_err)) {
            std::cerr << cfg_err << "\n";
            return 2;
        }
    }

    std::vector<std::string> cli_roots;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config") {
            ++i;  // already parsed
        } else if (arg == "--output") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --output\n";
                return 2;
            }
            config.output_path = argv[++i];
        } else if (arg == "--exclude") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --exclude\n";
                return 2;
            }
            config.exclude_patterns.push_back(argv[++i]);
        } else if (arg == "--include") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --include\n";
                return 2;
            }
            config.include_patterns.push_back(argv[++i]);
        } else if (arg == "--follow-symlinks") {
            config.follow_symlinks = true;
        } else if (arg == "--hash") {
            config.compute_hash = true;
        } else if (arg == "--threads") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --threads\n";
                return 2;
            }
            const std::string val = argv[++i];
            try {
                std::size_t idx = 0;
                const long long parsed = std::stoll(val, &idx);
                if (idx != val.size() || parsed < 1) {
                    throw std::invalid_argument("threads must be >= 1");
                }
                config.threads = static_cast<std::size_t>(parsed);
            } catch (const std::exception&) {
                std::cerr << "Invalid --threads value: " << val << " (must be an integer >= 1)\n";
                return 2;
            }
        } else if (arg == "--workflow-id") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --workflow-id\n";
                return 2;
            }
            config.workflow_id = argv[++i];
        } else if (arg == "--log-level") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --log-level\n";
                return 2;
            }
            const std::string val = argv[++i];
            const auto parsed = filededup::parse_log_level(val);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --log-level value: " << val
                          << " (expected debug|info|warn|error)\n";
                return 2;
            }
            config.log_level = *parsed;
        } else if (arg == "--log-file") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --log-file\n";
                return 2;
            }
            config.log_file = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown option: " << arg << "\n";
            return 2;
        } else {
            cli_roots.push_back(arg);
        }
    }

    if (!cli_roots.empty()) {
        config.roots = std::move(cli_roots);
    }
    if (config.roots.empty()) {
        config.roots.push_back(".");
    }
    if (config.workflow_id.empty()) {
        config.workflow_id = filededup::generate_workflow_id();
    }

    filededup::Logger logger;
    logger.set_level(config.log_level);
    if (!config.log_file.empty()) {
        std::string log_err;
        if (!logger.set_file(config.log_file, &log_err)) {
            std::cerr << log_err << "\n";
            return 2;
        }
    }

    logger.info("scanner", "Starting scan workflow_id=" + config.workflow_id +
                           " roots=" + std::to_string(config.roots.size()) +
                           " hash=" + (config.compute_hash ? "true" : "false") +
                           " threads=" + std::to_string(config.threads));

    std::vector<ScannedEntry> entries;
    json errors = json::array();
    json manifest_roots = json::array();
    int next_id = 1;

    fs::directory_options dir_opts = fs::directory_options::skip_permission_denied;
    if (config.follow_symlinks) {
        dir_opts |= fs::directory_options::follow_directory_symlink;
    }

    for (const auto& root : config.roots) {
        manifest_roots.push_back(root);
        std::error_code root_ec;
        if (!fs::exists(root, root_ec) || root_ec) {
            const std::string msg = root_ec ? root_ec.message() : "Root path does not exist";
            logger.error("scanner", "Skipping root '" + root + "': " + msg);
            errors.push_back({
                {"file_id", ""},
                {"path", root},
                {"stage", "scan"},
                {"message", msg}
            });
            continue;
        }

        std::error_code iter_ec;
        fs::recursive_directory_iterator it(root, dir_opts, iter_ec);
        if (iter_ec) {
            logger.error("scanner", "Failed to open root '" + root + "': " + iter_ec.message());
            errors.push_back({
                {"file_id", ""},
                {"path", root},
                {"stage", "scan"},
                {"message", iter_ec.message()}
            });
            continue;
        }

        const fs::recursive_directory_iterator end;
        for (; it != end; it.increment(iter_ec)) {
            if (iter_ec) {
                logger.warn("scanner", "Traversal error under '" + root + "': " + iter_ec.message());
                errors.push_back({
                    {"file_id", ""},
                    {"path", root},
                    {"stage", "scan"},
                    {"message", iter_ec.message()}
                });
                iter_ec.clear();
                continue;
            }

            const fs::path& p = it->path();
            const std::string filename = p.filename().string();
            std::error_code rel_ec;
            const std::string rel_path = fs::relative(p, root, rel_ec).generic_string();
            const std::string match_rel = rel_ec ? filename : rel_path;

            std::error_code sym_ec;
            const bool is_symlink = it->is_symlink(sym_ec);
            if (!config.follow_symlinks && is_symlink) {
                it.disable_recursion_pending();
                logger.debug("scanner", "Skipping symlink: " + p.string());
                continue;
            }

            std::error_code dir_ec;
            if (it->is_directory(dir_ec) && !dir_ec) {
                if (filededup::matches_any_pattern(config.exclude_patterns, filename, match_rel)) {
                    it.disable_recursion_pending();
                    logger.debug("scanner", "Excluding directory: " + p.string());
                }
                continue;
            }

            std::error_code reg_ec;
            if (!it->is_regular_file(reg_ec) || reg_ec) {
                continue;
            }

            if (filededup::matches_any_pattern(config.exclude_patterns, filename, match_rel)) {
                logger.debug("scanner", "Excluding file: " + p.string());
                continue;
            }
            if (!config.include_patterns.empty() &&
                !filededup::matches_any_pattern(config.include_patterns, filename, match_rel)) {
                logger.debug("scanner", "Skipping non-included file: " + p.string());
                continue;
            }

            std::error_code abs_ec;
            fs::path abs_path = fs::absolute(p, abs_ec);
            if (abs_ec) {
                abs_path = p;
            }

            char id_buf[32];
            std::snprintf(id_buf, sizeof(id_buf), "file_%06d", next_id++);

            FileStatInfo stat_info;
            std::string stat_err;
            if (!read_file_stat(abs_path, config.follow_symlinks, stat_info, stat_err)) {
                logger.warn("scanner", "Failed to stat '" + abs_path.string() + "': " + stat_err);
                errors.push_back({
                    {"file_id", id_buf},
                    {"path", abs_path.string()},
                    {"stage", "stat"},
                    {"message", stat_err}
                });
                continue;
            }

            ScannedEntry entry;
            entry.file_id = id_buf;
            entry.abs_path = std::move(abs_path);
            entry.filename = filename;
            entry.extension = ext_of(filename);
            entry.stat_info = stat_info;
            entries.push_back(std::move(entry));
        }
    }

    if (config.compute_hash && !entries.empty()) {
        logger.info("scanner", "Computing SHA-256 hashes for " +
                               std::to_string(entries.size()) + " files using " +
                               std::to_string(config.threads) + " thread(s)");
        filededup::parallel_for(entries.size(), config.threads, [&](std::size_t idx) {
            std::string hash_err;
            auto digest = filededup::sha256_file_full(entries[idx].abs_path, &hash_err);
            if (digest.has_value()) {
                entries[idx].sha256 = std::move(*digest);
            } else {
                entries[idx].hash_error = hash_err.empty() ? "SHA-256 computation failed" : hash_err;
            }
        });
    }

    json files = json::array();
    for (const auto& entry : entries) {
        if (!entry.hash_error.empty()) {
            logger.warn("scanner", "Hash failed for '" + entry.abs_path.string() +
                                   "': " + entry.hash_error);
            errors.push_back({
                {"file_id", entry.file_id},
                {"path", entry.abs_path.string()},
                {"stage", "hash"},
                {"message", entry.hash_error}
            });
        }

        json fs_obj = json::object();
        if (entry.stat_info.has_created_time) {
            fs_obj["created_time"] = {
                {"value", filededup::format_utc_iso8601(entry.stat_info.created_time_sec)},
                {"timezone_status", "utc"}
            };
        } else {
            fs_obj["created_time"] = nullptr;
        }
        if (entry.stat_info.has_modified_time) {
            fs_obj["modified_time"] = {
                {"value", filededup::format_utc_iso8601(entry.stat_info.modified_time_sec)},
                {"timezone_status", "utc"}
            };
        } else {
            fs_obj["modified_time"] = nullptr;
        }

        json f;
        f["file_id"] = entry.file_id;
        f["path"] = entry.abs_path.string();
        f["filename"] = entry.filename;
        f["extension"] = entry.extension;
        f["size_bytes"] = entry.stat_info.size_bytes;
        f["filesystem"] = std::move(fs_obj);
        f["permissions"] = entry.stat_info.permissions;
        f["inode"] = entry.stat_info.has_inode ? json(entry.stat_info.inode) : json(nullptr);
        f["device_id"] = entry.stat_info.has_device_id ? json(entry.stat_info.device_id) : json(nullptr);
        f["sha256"] = entry.sha256.has_value() ? json(*entry.sha256) : json(nullptr);
        f["metadata_status"] = "pending";
        files.push_back(std::move(f));
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["workflow_id"] = config.workflow_id;
    manifest["tool"] = "file_scanner";
    manifest["created_at"] = filededup::utc_now_iso8601();
    manifest["status"] = errors.empty() ? "completed" : "completed_with_errors";
    manifest["roots"] = std::move(manifest_roots);
    manifest["files"] = std::move(files);
    manifest["errors"] = std::move(errors);

    std::vector<std::string> validation_errors;
    if (!filededup::validate_inventory_manifest(manifest, &validation_errors)) {
        for (const auto& ve : validation_errors) {
            logger.error("scanner", "Manifest validation error: " + ve);
        }
        return 1;
    }

    std::string write_err;
    if (!filededup::write_json_manifest(config.output_path, manifest, &write_err)) {
        logger.error("scanner", write_err);
        return 1;
    }

    logger.info("scanner", "Scanned " + std::to_string(manifest["files"].size()) +
                           " files (" + std::to_string(manifest["errors"].size()) +
                           " errors) -> " + config.output_path);
    std::cout << "Scanned " << manifest["files"].size() << " files -> " << config.output_path << "\n";
    return 0;
}
