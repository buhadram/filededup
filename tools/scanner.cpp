#include "config.hpp"
#include "hashing.hpp"
#include <nlohmann/json.hpp>
#include "json_interface.hpp"
#include "logger.hpp"
#include "progress_writer.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

// statx(2) attribute-cache synchronization flags (stable Linux UAPI values).
// Declared here so the scanner builds against libc headers that do not ship
// <linux/fcntl.h> definitions, while still honoring --stat-sync.
#ifndef AT_STATX_SYNC_TYPE
#define AT_STATX_SYNC_TYPE 0x6000
#endif
#ifndef AT_STATX_SYNC_AS_STAT
#define AT_STATX_SYNC_AS_STAT 0x0000
#endif
#ifndef AT_STATX_DONT_SYNC
#define AT_STATX_DONT_SYNC 0x2000
#endif
#ifndef AT_STATX_FORCE_SYNC
#define AT_STATX_FORCE_SYNC 0x4000
#endif

// True for errors that commonly result from stale file handles or transient
// network hiccups on CIFS/NFS and are worth retrying with backoff.
bool is_transient_stat_error(int err) {
    switch (err) {
        case ESTALE:
        case EAGAIN:
        case EINTR:
        case ETIMEDOUT:
        case ECONNRESET:
            return true;
        default:
            return false;
    }
}

// True for errors that indicate the whole mount may be gone, not just one entry.
bool is_mount_outage_error(int err) {
    switch (err) {
        case ENOTCONN:
        case EHOSTDOWN:
        case EHOSTUNREACH:
        case EIO:
            return true;
        default:
            return false;
    }
}

enum class StorageMode {
    Lmdb,
    Json,
};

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
    int64_t mtime_ns = 0;
    int64_t ctime_ns = 0;
};

struct ScannedEntry {
    std::string file_id;
    fs::path abs_path;
    std::string filename;
    std::string extension;
    FileStatInfo stat_info;
    bool network_fs = false;  // Resides on a CIFS/NFS mount (per-root network-FS mode).
    std::optional<std::string> sha256;
    std::string hash_error;
};

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string ext_of(const std::string& name) {
    auto pos = name.find_last_of('.');
    if (pos == std::string::npos || pos == 0) return "";
    return name.substr(pos);
}

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
filededup::FileCategory to_catalog_category(std::string_view cat) {
    if (cat == "image") return filededup::FileCategory::Image;
    if (cat == "video") return filededup::FileCategory::Video;
    if (cat == "audio") return filededup::FileCategory::Audio;
    if (cat == "document") return filededup::FileCategory::Document;
    return filededup::FileCategory::Other;
}
#endif

bool read_file_stat(const fs::path& path,
                    bool follow_symlinks,
                    filededup::StatSyncMode stat_sync,
                    std::size_t io_retries,
                    int io_retry_delay_ms,
                    FileStatInfo& out,
                    std::string& error_out) {
    int delay_ms = io_retry_delay_ms;
    for (std::size_t attempt = 0;; ++attempt) {
#ifdef __linux__
        unsigned int sync_flag = AT_STATX_SYNC_AS_STAT;
        if (stat_sync == filededup::StatSyncMode::DontSync) {
            sync_flag = AT_STATX_DONT_SYNC;
        } else if (stat_sync == filededup::StatSyncMode::ForceSync) {
            sync_flag = AT_STATX_FORCE_SYNC;
        }
        struct statx stx{};
        const int flags = sync_flag | (follow_symlinks ? 0 : AT_SYMLINK_NOFOLLOW);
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
                out.ctime_ns = static_cast<int64_t>(stx.stx_btime.tv_sec) * 1000000000LL +
                               static_cast<int64_t>(stx.stx_btime.tv_nsec);
            } else if (stx.stx_mask & STATX_CTIME) {
                out.ctime_ns = static_cast<int64_t>(stx.stx_ctime.tv_sec) * 1000000000LL +
                               static_cast<int64_t>(stx.stx_ctime.tv_nsec);
            }
            if (stx.stx_mask & STATX_MTIME) {
                out.has_modified_time = true;
                out.modified_time_sec = static_cast<std::time_t>(stx.stx_mtime.tv_sec);
                out.mtime_ns = static_cast<int64_t>(stx.stx_mtime.tv_sec) * 1000000000LL +
                               static_cast<int64_t>(stx.stx_mtime.tv_nsec);
            }
            return true;
        }
        const int statx_err = errno;
        if (statx_err == ENOSYS || statx_err == EINVAL) {
            // statx unavailable; fall through to the stat(2) fallback below.
        } else if (is_transient_stat_error(statx_err) && attempt < io_retries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            delay_ms *= 2;
            continue;
        } else {
            error_out = std::string("statx failed: ") + std::strerror(statx_err);
            return false;
        }
#endif
        struct stat st{};
        const int rc = follow_symlinks ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st);
        if (rc == 0) {
            out.size_bytes = static_cast<uint64_t>(st.st_size);
            out.permissions = static_cast<uint32_t>(st.st_mode & 07777U);
            out.has_inode = true;
            out.inode = static_cast<uint64_t>(st.st_ino);
            out.has_device_id = true;
            out.device_id = static_cast<uint64_t>(st.st_dev);
            out.has_created_time = false;
            out.has_modified_time = true;
            out.modified_time_sec = st.st_mtime;
            out.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                           static_cast<int64_t>(st.st_mtim.tv_nsec);
            out.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL +
                           static_cast<int64_t>(st.st_ctim.tv_nsec);
            return true;
        }
        const int stat_err = errno;
        if (is_transient_stat_error(stat_err) && attempt < io_retries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            delay_ms *= 2;
            continue;
        }
        error_out = std::string("stat failed: ") + std::strerror(stat_err);
        return false;
    }
}

bool parse_positive_size(const std::string& val, std::size_t& out) {
    try {
        std::size_t idx = 0;
        const long long parsed = std::stoll(val, &idx);
        if (idx != val.size() || parsed < 1) {
            return false;
        }
        out = static_cast<std::size_t>(parsed);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// Resolves the effective network-filesystem mode for a single scan root.
bool root_is_network_fs(const std::string& root, filededup::NetworkFsMode mode) {
    if (mode == filededup::NetworkFsMode::On) return true;
    if (mode == filededup::NetworkFsMode::Off) return false;
    return filededup::is_network_filesystem(root);
}

const char* network_fs_mode_name(filededup::NetworkFsMode mode) {
    switch (mode) {
        case filededup::NetworkFsMode::On: return "on";
        case filededup::NetworkFsMode::Off: return "off";
        case filededup::NetworkFsMode::Auto: return "auto";
    }
    return "auto";
}

const char* stat_sync_mode_name(filededup::StatSyncMode mode) {
    switch (mode) {
        case filededup::StatSyncMode::DontSync: return "dont-sync";
        case filededup::StatSyncMode::ForceSync: return "force-sync";
        case filededup::StatSyncMode::AsStat: return "default";
    }
    return "default";
}

class ProgressReporter {
public:
    ProgressReporter(std::string path, std::string workflow_id, filededup::Logger& logger)
        : writer_(std::move(path), "file_scanner", std::move(workflow_id), logger) {}

    void start() {
        status_ = "scanning";
        flush(true);
    }

    void set_root(const std::string& root) {
        current_root_ = root;
        current_directory_ = root;
        flush(true);
    }

    void set_directory(const std::string& dir) {
        current_directory_ = dir;
        flush(false);
    }

    void record_file(const std::string& dir, std::size_t errors_count) {
        ++files_scanned_;
        current_directory_ = dir;
        errors_ = errors_count;
        flush(false);
    }

    void set_errors(std::size_t errors_count) {
        errors_ = errors_count;
    }

    void set_phase(const std::string& phase, std::size_t errors_count) {
        status_ = phase;
        errors_ = errors_count;
        flush(true);
    }

    // Thread-safe heartbeat for the hashing phase, called from hashing
    // workers. `done` counts completed hashes in this phase. The writer
    // itself is internally synchronized and throttled; the counters read
    // here are atomics and no traversal mutator runs during hashing.
    void hashing_progress(std::size_t done, std::size_t total,
                          const std::string& current, std::size_t errors_count) {
        writer_.update({
            {"status", "hashing"},
            {"files_scanned", files_scanned_.load()},
            {"current_directory", current},
            {"current_root", current_root_},
            {"errors", errors_count},
            {"counter_label", "Files Hashed"},
            {"items_done", done},
            {"items_total", total},
            {"current_label", "Current File"},
            {"current_item", current},
        }, false);
    }

    void finish(const std::string& final_status, std::size_t errors_count) {
        status_ = final_status;
        errors_ = errors_count;
        flush(true);
    }

private:
    void flush(bool force) {
        writer_.update({
            {"status", status_},
            {"files_scanned", files_scanned_.load()},
            {"current_directory", current_directory_},
            {"current_root", current_root_},
            {"errors", errors_.load()},
            {"counter_label", "Files Scanned"},
            {"items_done", files_scanned_.load()},
            {"items_total", nullptr},
            {"current_label", "Current Subdirectory"},
            {"current_item", current_directory_},
        }, force);
    }

    filededup::ProgressWriter writer_;
    std::string status_ = "idle";
    std::string current_root_;
    std::string current_directory_;
    std::atomic<std::size_t> files_scanned_{0};
    std::atomic<std::size_t> errors_{0};
};

// Directory containing the running executable, used to resolve the installed
// settings relative to it so installs relocated with
// `cmake --install <dir> --prefix <prefix>` are found at runtime.
std::optional<fs::path> executable_directory(const char* argv0) {
    std::error_code ec;
    const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec && exe.is_absolute() && exe.has_parent_path()) {
        return exe.parent_path();
    }
    if (argv0 != nullptr && *argv0 != '\0') {
        const fs::path arg_path(argv0);
        if (arg_path.has_parent_path()) {
            ec.clear();  // Drop the read_symlink error before the argv[0] fallback.
            const fs::path abs_path =
                arg_path.is_absolute() ? arg_path : fs::absolute(arg_path, ec);
            if (!ec && abs_path.has_parent_path()) {
                return abs_path.parent_path();
            }
        }
    }
    return std::nullopt;
}

// Installed settings.json candidates in preference order: first relative to
// the executable location (honors an install-time --prefix override), then
// the configure-time absolute sysconfdir as a fallback.
std::vector<fs::path> installed_settings_candidates(const char* argv0) {
    std::vector<fs::path> candidates;
    const auto append = [&candidates](fs::path path) {
        path = path.lexically_normal();
        if (std::find(candidates.begin(), candidates.end(), path) == candidates.end()) {
            candidates.push_back(std::move(path));
        }
    };
#ifdef FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR
    if (const auto exe_dir = executable_directory(argv0); exe_dir.has_value()) {
        append(*exe_dir / FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR / "settings.json");
    }
#endif
#ifdef FILEDEDUP_DEFAULT_SYSCONFDIR
    append(fs::path(FILEDEDUP_DEFAULT_SYSCONFDIR) / "settings.json");
#endif
    return candidates;
}

void print_usage(const char* argv0 = nullptr) {
    const auto candidates = installed_settings_candidates(argv0);
    std::string installed_settings = "<installation root>/etc/filededup/settings.json";
    bool found_existing = false;
    for (const auto& candidate : candidates) {
        std::error_code ec;
        const auto status = fs::symlink_status(candidate, ec);
        if (!ec && status.type() != fs::file_type::not_found) {
            installed_settings = candidate.string();
            found_existing = true;
            break;
        }
    }
    if (!found_existing && !candidates.empty()) {
        installed_settings = candidates.back().string();
    }
    std::cout
        << "Usage: filededup [roots...] [options]\n"
        << "       filededup catalog init [--db filededup.lmdb]\n"
        << "       filededup catalog check [--db filededup.lmdb] [--json]\n"
        << "\n"
        << "Options:\n"
        << "  --storage <lmdb|json>    Storage backend (default: lmdb)\n"
        << "  --db <path>              Existing LMDB catalog path (default: filededup.lmdb)\n"
        << "  --batch-size <N>         LMDB write batch size (default: 1000)\n"
        << "  --config <path>          Scanner settings JSON (default lookup:\n"
        << "                           ${HOME}/.config/filededup/settings.json, then "
        << installed_settings << ", then built-in defaults)\n"
        << "  --output <path>          Output inventory manifest for JSON mode (default: file_inventory.json)\n"
        << "  --progress-file <path>   Atomically write live scan progress JSON for monitoring\n"
        << "  --follow-symlinks        Follow symbolic links during traversal\n"
        << "  --network-fs <mode>      Network filesystem mode: auto|on|off (default: auto)\n"
        << "  --stat-sync <mode>       statx cache sync: default|dont-sync|force-sync (default: default)\n"
        << "  --io-retries <N>         Retries for transient ESTALE/network errors (default: 3)\n"
        << "  --io-retry-delay-ms <N>  Initial backoff delay between retries (default: 100)\n"
        << "  --no-hash                Skip SHA-256 hashing during scan (hashing is on by default)\n"
        << "  --track-missing          Mark cataloged files absent after a completed scan as missing (LMDB only)\n"
        << "  --threads <N>            Local-file hashing workers; network files use 1 (default: auto = CPU threads - 1)\n"
        << "  --workflow-id <id>       Override generated workflow identifier\n"
        << "  --log-level <level>      Log level: debug|info|warn|error (default: info)\n"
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
            std::cout << "Usage: filededup catalog init [--db filededup.lmdb]\n"
                      << "       filededup catalog check [--db filededup.lmdb] [--json]\n";
            return argc < 3 ? 2 : 0;
        }
        const std::string subcmd = argv[2];
        if (subcmd == "check") {
            std::string db = "filededup.lmdb";
            bool json_output = false;
            for (int i = 3; i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg == "--db" && i + 1 < argc) {
                    db = argv[++i];
                } else if (arg == "--json") {
                    json_output = true;
                } else if (arg == "--help" || arg == "-h") {
                    std::cout << "Usage: filededup catalog check [--db filededup.lmdb] [--json]\n";
                    return 0;
                } else {
                    std::cerr << "Unknown or incomplete catalog check argument: " << arg << "\n";
                    return 2;
                }
            }
            filededup::CatalogConfig config;
            config.open_mode = filededup::CatalogOpenMode::OpenExisting;
            config.read_only = true;
            filededup::CatalogStore store;
            std::string error;
            if (!store.open(db, config, &error)) {
                std::cerr << "Cannot open LMDB catalog '" << db << "': " << error
                          << ". Initialize it explicitly with: filededup catalog init --db "
                          << db << "\n";
                return 1;
            }
            const auto report = store.check_integrity();
            if (json_output) {
                json out_json = {
                    {"db", db},
                    {"ok", report.ok},
                    {"file_count", report.file_count},
                    {"metadata_count", report.metadata_count},
                    {"operation_count", report.operation_count},
                    {"error_count", report.error_count},
                    {"issues", report.issues},
                };
                std::cout << out_json.dump(2) << "\n";
            } else {
                std::cout << "Catalog integrity: " << (report.ok ? "OK" : "FAILED")
                          << " (" << db << ")\n"
                          << "  files:      " << report.file_count << "\n"
                          << "  metadata:   " << report.metadata_count << "\n"
                          << "  operations: " << report.operation_count << "\n"
                          << "  errors:     " << report.error_count << "\n";
                for (const auto& issue : report.issues) {
                    std::cout << "  issue: " << issue << "\n";
                }
            }
            return report.ok ? 0 : 1;
        }
        if (subcmd != "init") {
            std::cerr << "Unknown catalog command '" << subcmd
                      << "'. Use 'filededup catalog init --db <path>' or "
                      << "'filededup catalog check --db <path>'.\n";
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
    bool config_explicit = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argc > 0 ? argv[0] : nullptr);
            return 0;
        }
        if (arg == "--config") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --config\n";
                return 2;
            }
            config_path = argv[++i];
            config_explicit = true;
        }
    }

    filededup::ScannerConfig config;
    std::string loaded_config = "builtin-defaults";
    bool saw_legacy_ignore_eadir = false;
    std::string cfg_err;
    if (config_explicit) {
        if (!filededup::load_scanner_config(config_path, config, &cfg_err,
                                            &saw_legacy_ignore_eadir)) {
            std::cerr << cfg_err << "\n";
            return 2;
        }
        loaded_config = config_path;
    } else {
        std::vector<fs::path> config_candidates;
        if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
            config_candidates.emplace_back(
                fs::path(home) / ".config" / "filededup" / "settings.json");
        }
        for (auto& candidate : installed_settings_candidates(argc > 0 ? argv[0] : nullptr)) {
            config_candidates.push_back(std::move(candidate));
        }
        for (const auto& candidate : config_candidates) {
            std::error_code stat_ec;
            const auto status = fs::symlink_status(candidate, stat_ec);
            if (stat_ec) {
                if (stat_ec == std::errc::no_such_file_or_directory) {
                    continue;
                }
                std::cerr << "Cannot access config file '" << candidate.string()
                          << "': " << stat_ec.message() << "\n";
                return 2;
            }
            if (status.type() == fs::file_type::not_found) {
                continue;
            }
            // symlink_status (not exists()) so a dangling symlink counts as a
            // present-but-invalid candidate and fails fast below.
            if (!filededup::load_scanner_config(candidate, config, &cfg_err,
                                                &saw_legacy_ignore_eadir)) {
                std::cerr << cfg_err << "\n";
                return 2;
            }
            loaded_config = candidate.string();
            break;
        }
    }

    StorageMode storage = StorageMode::Lmdb;
    std::string db_path = "filededup.lmdb";
    std::size_t batch_size = 1000;
    std::vector<std::string> cli_roots;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config") {
            ++i;  // already parsed
        } else if (arg == "--storage") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --storage\n";
                return 2;
            }
            const std::string val = argv[++i];
            if (val == "lmdb") {
                storage = StorageMode::Lmdb;
            } else if (val == "json") {
                storage = StorageMode::Json;
            } else {
                std::cerr << "Invalid --storage value: " << val << " (expected lmdb|json)\n";
                return 2;
            }
        } else if (arg == "--db") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --db\n";
                return 2;
            }
            db_path = argv[++i];
        } else if (arg == "--batch-size") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --batch-size\n";
                return 2;
            }
            const std::string val = argv[++i];
            if (!parse_positive_size(val, batch_size)) {
                std::cerr << "Invalid --batch-size value: " << val << " (must be an integer >= 1)\n";
                return 2;
            }
        } else if (arg == "--output") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --output\n";
                return 2;
            }
            config.output_path = argv[++i];
        } else if (arg == "--progress-file") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --progress-file\n";
                return 2;
            }
            config.progress_file = argv[++i];
        } else if (arg == "--follow-symlinks") {
            config.follow_symlinks = true;
        } else if (arg == "--network-fs") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --network-fs\n";
                return 2;
            }
            const std::string val = argv[++i];
            const auto parsed = filededup::parse_network_fs_mode(val);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --network-fs value: " << val << " (expected auto|on|off)\n";
                return 2;
            }
            config.network_fs = *parsed;
        } else if (arg == "--stat-sync") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --stat-sync\n";
                return 2;
            }
            const std::string val = argv[++i];
            const auto parsed = filededup::parse_stat_sync_mode(val);
            if (!parsed.has_value()) {
                std::cerr << "Invalid --stat-sync value: " << val
                          << " (expected default|dont-sync|force-sync)\n";
                return 2;
            }
            config.stat_sync = *parsed;
        } else if (arg == "--io-retries") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --io-retries\n";
                return 2;
            }
            const std::string val = argv[++i];
            if (!parse_positive_size(val, config.io_retries)) {
                std::cerr << "Invalid --io-retries value: " << val << " (must be an integer >= 1)\n";
                return 2;
            }
        } else if (arg == "--io-retry-delay-ms") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --io-retry-delay-ms\n";
                return 2;
            }
            const std::string val = argv[++i];
            try {
                std::size_t idx = 0;
                const long long parsed = std::stoll(val, &idx);
                if (idx != val.size() || parsed < 0) {
                    std::cerr << "Invalid --io-retry-delay-ms value: " << val
                              << " (must be an integer >= 0)\n";
                    return 2;
                }
                config.io_retry_delay_ms = static_cast<int>(parsed);
            } catch (const std::exception&) {
                std::cerr << "Invalid --io-retry-delay-ms value: " << val
                          << " (must be an integer >= 0)\n";
                return 2;
            }
        } else if (arg == "--no-hash") {
            config.compute_hash = false;
        } else if (arg == "--track-missing") {
            config.track_missing = true;
        } else if (arg == "--threads") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --threads\n";
                return 2;
            }
            const std::string val = argv[++i];
            if (!parse_positive_size(val, config.threads)) {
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
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        } else {
            cli_roots.push_back(arg);
        }
    }

    if (config.track_missing && storage == StorageMode::Json) {
        std::cerr << "--track-missing requires --storage lmdb\n";
        return 2;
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
    const std::size_t worker_threads =
        filededup::resolve_worker_threads(config.threads);

    filededup::PatternMatcher exclude_matcher;
    filededup::PatternMatcher include_matcher;
    std::string pattern_err;
    if (!exclude_matcher.compile(config.exclude_patterns, "exclude_patterns", &pattern_err) ||
        !include_matcher.compile(config.include_patterns, "include_patterns", &pattern_err)) {
        std::cerr << pattern_err << "\n";
        return 2;
    }

    filededup::Logger logger;
    logger.set_app_name("filededup");
    logger.set_level(config.log_level);
    const bool debug_logging = config.log_level == filededup::LogLevel::Debug;
    if (saw_legacy_ignore_eadir) {
        logger.warn("scanner", "Config key 'ignore_eadir' is obsolete and ignored; "
                               "@eaDir is excluded only when it appears in exclude_patterns");
    }

    ProgressReporter progress(config.progress_file, config.workflow_id, logger);

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
    filededup::CatalogStore store;
#endif
    if (storage == StorageMode::Lmdb) {
#ifndef FILEDEDUP_HAVE_CATALOG_STORE
        std::cerr << "LMDB catalog support is unavailable: rebuild with LMDB installed, "
                  << "or pass --storage json.\n";
        return 2;
#else
        filededup::CatalogConfig cat_cfg;
        cat_cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
        std::string open_err;
        if (!store.open(db_path, cat_cfg, &open_err)) {
            logger.error("scanner", "Cannot open LMDB catalog '" + db_path + "': " + open_err +
                                    ". Initialize it explicitly with: filededup catalog init --db " +
                                    db_path);
            progress.finish("failed", 1);
            return 1;
        }
#endif
    }

    logger.info("scanner", "Starting scan workflow_id=" + config.workflow_id +
                           " storage=" + (storage == StorageMode::Lmdb ? "lmdb" : "json") +
                           " config=" + loaded_config +
                           " roots=" + std::to_string(config.roots.size()) +
                           " exclude_patterns=" +
                           std::to_string(config.exclude_patterns.size()) +
                           " include_patterns=" +
                           std::to_string(config.include_patterns.size()) +
                           " hash=" + (config.compute_hash ? "true" : "false") +
                           " threads=" + std::to_string(worker_threads) +
                           (config.threads != worker_threads
                                ? " threads_requested=" + std::to_string(config.threads)
                                : std::string()) +
                           " network_fs=" + network_fs_mode_name(config.network_fs) +
                           " stat_sync=" + stat_sync_mode_name(config.stat_sync) +
                           " io_retries=" + std::to_string(config.io_retries) +
                           " track_missing=" + (config.track_missing ? "true" : "false"));

    progress.start();

    std::vector<ScannedEntry> entries;
    json errors = json::array();
    json manifest_roots = json::array();
    int next_id = 1;

    fs::directory_options dir_opts = fs::directory_options::skip_permission_denied;
    if (config.follow_symlinks) {
        dir_opts |= fs::directory_options::follow_directory_symlink;
    }

    // Roots resolved to absolute form for the missing-tracking prefix check:
    // catalog paths are stored absolute while a CLI root may be relative (".").
    std::vector<fs::path> abs_roots;
    for (const auto& root : config.roots) {
        std::error_code abs_ec;
        fs::path abs = fs::absolute(root, abs_ec);
        abs_roots.push_back(abs_ec ? fs::path(root) : abs);
    }

    // True only while every scan root completes; a skipped or aborted root
    // disables missing-file tracking so an unreachable subtree is never
    // mistaken for mass deletion.
    bool roots_complete = true;

    for (const auto& root : config.roots) {
        manifest_roots.push_back(root);
        progress.set_root(root);
        bool root_excluded = false;
        for (const auto& component : fs::path(root)) {
            const std::string name = component.string();
            // Skip non-filename components: "" (trailing slash), "." (current
            // directory), and "/" (filesystem root) must never match.
            if (name.empty() || name == "." || name == "/") {
                continue;
            }
            if (exclude_matcher.matches(name)) {
                root_excluded = true;
                break;
            }
        }
        if (root_excluded) {
            logger.info("scanner", "Skipping root '" + root +
                                   "': excluded by exclude_patterns");
            roots_complete = false;
            continue;
        }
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
            progress.set_errors(errors.size());
            roots_complete = false;
            continue;
        }

        const bool net_fs = root_is_network_fs(root, config.network_fs);
        if (net_fs && config.network_fs == filededup::NetworkFsMode::Auto) {
            logger.info("scanner", "Detected network filesystem (CIFS/NFS) for root '" + root +
                                   "': enabling remount-safe diffing and stale-handle retries");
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
            progress.set_errors(errors.size());
            roots_complete = false;
            continue;
        }

        // Consecutive transient errors while walking one root suggest a mount outage.
        std::size_t consecutive_transient = 0;
        const std::size_t outage_threshold = std::max<std::size_t>(config.io_retries, 1);

        const fs::recursive_directory_iterator end;
        for (; it != end; it.increment(iter_ec)) {
            if (iter_ec) {
                const int e = iter_ec.value();
                const std::string msg = iter_ec.message();
                if (is_transient_stat_error(e) || is_mount_outage_error(e)) {
                    ++consecutive_transient;
                } else {
                    consecutive_transient = 0;
                }
                if (consecutive_transient >= outage_threshold) {
                    logger.error("scanner", "Aborting root '" + root +
                                            "' after repeated network/mount errors: " + msg);
                    errors.push_back({
                        {"file_id", ""},
                        {"path", root},
                        {"stage", "scan"},
                        {"message", "Aborted root after repeated network/mount errors: " + msg}
                    });
                    roots_complete = false;
                    break;
                }
                logger.warn("scanner", "Traversal error under '" + root + "': " + msg);
                errors.push_back({
                    {"file_id", ""},
                    {"path", root},
                    {"stage", "scan"},
                    {"message", msg}
                });
                iter_ec.clear();
                continue;
            }
            consecutive_transient = 0;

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
                if (exclude_matcher.matches(filename, match_rel)) {
                    it.disable_recursion_pending();
                    logger.debug("scanner", "Excluding directory: " + p.string());
                    continue;
                }
                if (debug_logging) {
                    logger.debug("scanner", "Scanning directory: " + p.string());
                }
                progress.set_directory(p.string());
                continue;
            }

            std::error_code reg_ec;
            if (!it->is_regular_file(reg_ec) || reg_ec) {
                continue;
            }

            if (exclude_matcher.matches(filename, match_rel)) {
                logger.debug("scanner", "Excluding file: " + p.string());
                continue;
            }
            if (!config.include_patterns.empty() &&
                !include_matcher.matches(filename, match_rel)) {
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
            if (!read_file_stat(abs_path, config.follow_symlinks, config.stat_sync,
                                config.io_retries, config.io_retry_delay_ms, stat_info, stat_err)) {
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
            entry.network_fs = net_fs;
            if (debug_logging) {
                logger.debug("scanner", "Scanning file: " + entry.abs_path.string());
            }
            if ((entries.size() + 1) % 10000 == 0) {
                logger.info("scanner",
                            "Scanned " + std::to_string(entries.size() + 1) +
                                " files so far (current: " + entry.abs_path.string() + ")");
            }
            entries.push_back(std::move(entry));
            const fs::path parent_dir = p.parent_path();
            progress.record_file(parent_dir.empty() ? "." : parent_dir.string(), errors.size());
        }
    }

#ifdef FILEDEDUP_HAVE_CATALOG_STORE
    if (storage == StorageMode::Lmdb) {
        std::size_t added = 0;
        std::size_t updated = 0;
        std::size_t moved = 0;
        std::size_t unchanged = 0;
        std::unordered_set<uint64_t> claimed_moved_ids;
        // File ids observed during this run (unchanged/updated/moved); the
        // missing-tracking pass treats everything else under the scanned
        // roots as a candidate for ScanStatus::Missing.
        std::unordered_set<uint64_t> seen_ids;

        struct PendingWrite {
            filededup::CatalogFileRecord record;
            bool needs_hash = false;
            bool network_fs = false;  // On CIFS/NFS: larger read buffer and one hash worker.
            std::string hash_error;
        };
        std::vector<PendingWrite> to_write;
        std::vector<std::size_t> hash_indices;
        to_write.reserve(entries.size());

        for (const auto& entry : entries) {
            const std::string path_str = entry.abs_path.string();
            const auto cat = to_catalog_category(filededup::classify_extension(entry.extension));
            const auto& st = entry.stat_info;
            const bool has_dev_ino = st.has_device_id && st.has_inode;

            auto existing = store.find_file_by_path(path_str);
            if (existing.has_value()) {
                const bool dev_ino_match =
                    (!has_dev_ino && !existing->has_dev_inode) ||
                    (has_dev_ino && existing->has_dev_inode &&
                     existing->device_id == st.device_id &&
                     existing->inode == st.inode);
                // On network mounts device_id/inode are remount-volatile, so match on
                // (path, size_bytes, mtime_ns) alone to avoid invalidating cached hashes
                // and metadata after every remount/reboot.
                const bool unchanged_file =
                    (entry.network_fs || dev_ino_match) &&
                    existing->size_bytes == st.size_bytes &&
                    existing->mtime_ns == st.mtime_ns;

                if (unchanged_file) {
                    seen_ids.insert(existing->file_id);
                    // Refresh birth-time provenance even though the content is
                    // unchanged: legacy records may decode with
                    // has_birth_time=false while statx reports a real birth
                    // time here, and the evaluator keys off the flag. A record
                    // previously marked Missing is also reactivated here.
                    const bool provenance_stale =
                        existing->has_birth_time != st.has_created_time ||
                        existing->ctime_ns != st.ctime_ns;
                    const bool status_stale =
                        existing->scan_status != filededup::ScanStatus::Active;
                    const bool needs_hash =
                        config.compute_hash && !existing->has_full_sha256;
                    if (needs_hash || provenance_stale || status_stale) {
                        PendingWrite pw;
                        pw.record = *existing;
                        pw.record.ctime_ns = st.ctime_ns;
                        pw.record.has_birth_time = st.has_created_time;
                        pw.record.permissions = st.permissions;
                        pw.record.category = cat;
                        pw.record.scan_status = filededup::ScanStatus::Active;
                        pw.network_fs = entry.network_fs;
                        pw.needs_hash = needs_hash;
                        if (needs_hash) {
                            hash_indices.push_back(to_write.size());
                        }
                        to_write.push_back(std::move(pw));
                        ++updated;
                    } else {
                        ++unchanged;
                    }
                    continue;
                }

                // Modified file at same path: keep file_id, reset metadata & cached hashes.
                seen_ids.insert(existing->file_id);
                filededup::CatalogFileRecord rec;
                rec.file_id = existing->file_id;
                rec.path = path_str;
                rec.size_bytes = st.size_bytes;
                rec.has_dev_inode = has_dev_ino;
                rec.device_id = st.device_id;
                rec.inode = st.inode;
                rec.mtime_ns = st.mtime_ns;
                rec.ctime_ns = st.ctime_ns;
                rec.has_birth_time = st.has_created_time;
                rec.permissions = st.permissions;
                rec.category = cat;
                rec.scan_status = filededup::ScanStatus::Active;
                rec.metadata_state = filededup::MetadataState::Pending;
                rec.hash_state = filededup::HashState::Pending;
                PendingWrite pw;
                pw.record = std::move(rec);
                pw.network_fs = entry.network_fs;
                if (config.compute_hash) {
                    pw.needs_hash = true;
                    hash_indices.push_back(to_write.size());
                }
                to_write.push_back(std::move(pw));
                ++updated;
                continue;
            }

            // Not found by path: check if moved/renamed via (device_id, inode).
            // Disabled on network mounts where device_id/inode are not stable across
            // remounts and synthesized inodes can produce false matches.
            std::optional<filededup::CatalogFileRecord> moved_match;
            if (has_dev_ino && !entry.network_fs) {
                const auto candidates = store.find_files_by_dev_inode(st.device_id, st.inode);
                for (uint64_t cid : candidates) {
                    if (claimed_moved_ids.count(cid) != 0) continue;
                    auto cand = store.get_file_by_id(cid);
                    if (!cand.has_value()) continue;
                    if (cand->size_bytes != st.size_bytes || cand->mtime_ns != st.mtime_ns) continue;
                    std::error_code ex_ec;
                    if (!fs::exists(cand->path, ex_ec)) {
                        moved_match = std::move(*cand);
                        claimed_moved_ids.insert(cid);
                        break;
                    }
                }
            }

            if (moved_match.has_value()) {
                seen_ids.insert(moved_match->file_id);
                filededup::CatalogFileRecord rec = *moved_match;
                rec.path = path_str;
                rec.ctime_ns = st.ctime_ns;
                rec.has_birth_time = st.has_created_time;
                rec.permissions = st.permissions;
                rec.category = cat;
                rec.scan_status = filededup::ScanStatus::Active;
                PendingWrite pw;
                pw.record = std::move(rec);
                pw.network_fs = entry.network_fs;
                if (config.compute_hash && !pw.record.has_full_sha256) {
                    pw.needs_hash = true;
                    hash_indices.push_back(to_write.size());
                }
                to_write.push_back(std::move(pw));
                ++moved;
                continue;
            }

            // New file.
            filededup::CatalogFileRecord rec;
            rec.file_id = 0;
            rec.path = path_str;
            rec.size_bytes = st.size_bytes;
            rec.has_dev_inode = has_dev_ino;
            rec.device_id = st.device_id;
            rec.inode = st.inode;
            rec.mtime_ns = st.mtime_ns;
            rec.ctime_ns = st.ctime_ns;
            rec.has_birth_time = st.has_created_time;
            rec.permissions = st.permissions;
            rec.category = cat;
            rec.scan_status = filededup::ScanStatus::Active;
            rec.metadata_state = filededup::MetadataState::Pending;
            rec.hash_state = filededup::HashState::Pending;
            PendingWrite pw;
            pw.record = std::move(rec);
            pw.network_fs = entry.network_fs;
            if (config.compute_hash) {
                pw.needs_hash = true;
                hash_indices.push_back(to_write.size());
            }
            to_write.push_back(std::move(pw));
            ++added;
        }

        if (!hash_indices.empty()) {
            progress.set_phase("hashing", errors.size());
            const auto hash_work = filededup::partition_hash_work(
                hash_indices.size(), [&](std::size_t k) {
                    return to_write[hash_indices[k]].network_fs;
                });
            logger.info(
                "scanner",
                "Computing SHA-256 hashes: total=" + std::to_string(hash_indices.size()) +
                    " local=" + std::to_string(hash_work.local_indices.size()) +
                    " local_threads=" +
                    (hash_work.local_indices.empty() ? "0" : std::to_string(worker_threads)) +
                    " network=" + std::to_string(hash_work.network_indices.size()) +
                    " network_threads=" +
                    (hash_work.network_indices.empty()
                         ? "0"
                         : std::to_string(filededup::kNetworkHashThreads)));
            std::atomic<std::size_t> hashed_done{0};
            std::atomic<std::size_t> hash_failures{0};
            filededup::parallel_for_hash_work(hash_work, worker_threads, [&](std::size_t k) {
                PendingWrite& pw = to_write[hash_indices[k]];
                if (debug_logging) {
                    logger.debug("scanner", "Hashing file: " + pw.record.path);
                }
                std::string hash_err;
                auto hex = filededup::sha256_file_full(
                    pw.record.path,
                    pw.network_fs ? filededup::kNetworkHashBufferBytes : 0,
                    &hash_err);
                if (hex.has_value()) {
                    auto raw = filededup::sha256_hex_to_raw(*hex);
                    if (raw.has_value()) {
                        pw.record.has_full_sha256 = true;
                        pw.record.full_sha256 = *raw;
                        pw.record.hash_state = filededup::HashState::Full;
                    } else {
                        pw.hash_error = "Invalid SHA-256 digest returned";
                        pw.record.hash_state = filededup::HashState::Error;
                    }
                } else {
                    pw.hash_error = hash_err.empty() ? "SHA-256 computation failed" : hash_err;
                    pw.record.hash_state = filededup::HashState::Error;
                }
                if (!pw.hash_error.empty()) ++hash_failures;
                const std::size_t done = hashed_done.fetch_add(1) + 1;
                progress.hashing_progress(done, hash_indices.size(), pw.record.path,
                                          errors.size() + hash_failures.load());
                if (done % 100 == 0 || done == hash_indices.size()) {
                    logger.info("scanner",
                                "Hashing progress: " + std::to_string(done) + "/" +
                                    std::to_string(hash_indices.size()) +
                                    " files (current: " + pw.record.path + ")");
                }
            });
        }

        std::vector<filededup::CatalogErrorRecord> cat_errors;
        cat_errors.reserve(errors.size());
        const int64_t ts_ns = now_ns();
        for (const auto& e : errors) {
            filededup::CatalogErrorRecord err_rec;
            err_rec.created_at_ns = ts_ns;
            err_rec.tool = "file_scanner";
            err_rec.stage = e.value("stage", "scan");
            err_rec.path = e.value("path", "");
            err_rec.message = e.value("message", "");
            cat_errors.push_back(std::move(err_rec));
        }

        std::string txn_err;
        // Opt-in missing-file reconciliation, before the walk results are
        // committed: the catalog still holds the previous run's state, so the
        // records added by this run cannot be misread as "missing", while
        // records absent from this run and not seen (unchanged/updated/moved)
        // under a scanned root are exactly the deleted files.
        std::size_t missing = 0;
        if (config.track_missing) {
            if (!roots_complete) {
                logger.warn("scanner", "Missing-file tracking skipped: one or more "
                                       "scan roots did not complete");
            } else {
                std::vector<filededup::CatalogFileRecord> missing_recs;
                store.for_each_file([&](const filededup::CatalogFileRecord& rec) {
                    if (rec.scan_status != filededup::ScanStatus::Active) return true;
                    if (seen_ids.count(rec.file_id) != 0) return true;
                    bool under_root = false;
                    for (const auto& ar : abs_roots) {
                        const std::string& a = ar.string();
                        if (rec.path == a ||
                            (rec.path.size() > a.size() &&
                             rec.path.compare(0, a.size(), a) == 0 &&
                             rec.path[a.size()] == '/')) {
                            under_root = true;
                            break;
                        }
                    }
                    if (!under_root) return true;
                    missing_recs.push_back(rec);
                    return true;
                });
                missing = missing_recs.size();
                if (!missing_recs.empty()) {
                    const bool ok =
                        store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                            for (auto& rec : missing_recs) {
                                rec.scan_status = filededup::ScanStatus::Missing;
                                if (batch.upsert_file(rec, &txn_err) == 0) return false;
                            }
                            return true;
                        }, &txn_err);
                    if (!ok) {
                        logger.error("scanner", "LMDB missing-mark write failed: " + txn_err);
                        progress.finish("failed", errors.size() + 1);
                        return 1;
                    }
                    logger.info("scanner",
                                "Marked missing files: " + std::to_string(missing));
                }
            }
        }

        progress.set_phase("writing", errors.size());
        for (std::size_t offset = 0; offset < to_write.size(); offset += batch_size) {
            const std::size_t end_idx = std::min(offset + batch_size, to_write.size());
            const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                for (std::size_t idx = offset; idx < end_idx; ++idx) {
                    const uint64_t assigned_id = batch.upsert_file(to_write[idx].record, &txn_err);
                    if (assigned_id == 0) {
                        return false;
                    }
                    if (!to_write[idx].hash_error.empty()) {
                        filededup::CatalogErrorRecord err_rec;
                        err_rec.file_id = assigned_id;
                        err_rec.created_at_ns = ts_ns;
                        err_rec.tool = "file_scanner";
                        err_rec.stage = "hash";
                        err_rec.path = to_write[idx].record.path;
                        err_rec.message = to_write[idx].hash_error;
                        if (batch.append_error(err_rec, &txn_err) == 0) {
                            return false;
                        }
                    }
                }
                return true;
            }, &txn_err);
            if (!ok) {
                logger.error("scanner", "LMDB write failed: " + txn_err);
                progress.finish("failed", errors.size() + 1);
                return 1;
            }
        }

        std::size_t hash_errors = 0;
        for (const auto& pw : to_write) {
            if (!pw.hash_error.empty()) ++hash_errors;
        }
        const std::size_t total_errors = cat_errors.size() + hash_errors;

        const bool meta_ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
            for (const auto& err_rec : cat_errors) {
                if (batch.append_error(err_rec, &txn_err) == 0) {
                    return false;
                }
            }
            if (!batch.set_meta_string("last_scan_workflow_id", config.workflow_id, &txn_err)) {
                return false;
            }
            if (!batch.set_meta_string("last_scan_at", filededup::utc_now_iso8601(), &txn_err)) {
                return false;
            }
            return true;
        }, &txn_err);
        if (!meta_ok) {
            logger.error("scanner", "LMDB metadata/error write failed: " + txn_err);
            progress.finish("failed", total_errors + 1);
            return 1;
        }

        progress.finish(total_errors == 0 ? "completed" : "completed_with_errors", total_errors);
        logger.info("scanner", "LMDB scan complete db=" + db_path +
                               " added=" + std::to_string(added) +
                               " updated=" + std::to_string(updated) +
                               " moved=" + std::to_string(moved) +
                               " unchanged=" + std::to_string(unchanged) +
                               " missing=" + std::to_string(missing) +
                               " errors=" + std::to_string(total_errors));
        std::cout << "Scanned " << entries.size() << " files -> " << db_path
                  << " (added=" << added << ", updated=" << updated
                  << ", moved=" << moved << ", unchanged=" << unchanged
                  << ", missing=" << missing
                  << ", errors=" << total_errors << ")\n";
        return 0;
    }
#endif

    // JSON mode (--storage json)
    if (config.compute_hash && !entries.empty()) {
        progress.set_phase("hashing", errors.size());
        const auto hash_work = filededup::partition_hash_work(
            entries.size(), [&](std::size_t idx) { return entries[idx].network_fs; });
        logger.info(
            "scanner",
            "Computing SHA-256 hashes: total=" + std::to_string(entries.size()) +
                " local=" + std::to_string(hash_work.local_indices.size()) +
                " local_threads=" +
                (hash_work.local_indices.empty() ? "0" : std::to_string(worker_threads)) +
                " network=" + std::to_string(hash_work.network_indices.size()) +
                " network_threads=" +
                (hash_work.network_indices.empty()
                     ? "0"
                     : std::to_string(filededup::kNetworkHashThreads)));
        const std::size_t hash_total = hash_work.local_indices.size() +
                                       hash_work.network_indices.size();
        std::atomic<std::size_t> hashed_done{0};
        std::atomic<std::size_t> hash_failures{0};
        filededup::parallel_for_hash_work(hash_work, worker_threads, [&](std::size_t idx) {
            if (debug_logging) {
                logger.debug("scanner",
                             "Hashing file: " + entries[idx].abs_path.string());
            }
            std::string hash_err;
            auto digest = filededup::sha256_file_full(
                entries[idx].abs_path,
                entries[idx].network_fs ? filededup::kNetworkHashBufferBytes : 0,
                &hash_err);
            if (digest.has_value()) {
                entries[idx].sha256 = std::move(*digest);
            } else {
                entries[idx].hash_error = hash_err.empty() ? "SHA-256 computation failed" : hash_err;
            }
            if (!entries[idx].hash_error.empty()) ++hash_failures;
            const std::size_t done = hashed_done.fetch_add(1) + 1;
            progress.hashing_progress(done, hash_total, entries[idx].abs_path.string(),
                                      errors.size() + hash_failures.load());
            if (done % 100 == 0 || done == hash_total) {
                logger.info("scanner",
                            "Hashing progress: " + std::to_string(done) + "/" +
                                std::to_string(hash_total) +
                                " files (current: " + entries[idx].abs_path.string() + ")");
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
        progress.finish("failed", errors.size() + validation_errors.size());
        return 1;
    }

    progress.set_phase("writing", manifest["errors"].size());
    std::string write_err;
    if (!filededup::write_json_manifest(config.output_path, manifest, &write_err)) {
        logger.error("scanner", write_err);
        progress.finish("failed", manifest["errors"].size() + 1);
        return 1;
    }

    progress.finish(manifest["errors"].empty() ? "completed" : "completed_with_errors",
                    manifest["errors"].size());
    logger.info("scanner", "Scanned " + std::to_string(manifest["files"].size()) +
                           " files (" + std::to_string(manifest["errors"].size()) +
                           " errors) -> " + config.output_path);
    std::cout << "Scanned " << manifest["files"].size() << " files -> " << config.output_path << "\n";
    return 0;
}
