#pragma once

#include "logger.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace filededup {

// Controls how the scanner treats network-mounted filesystems (CIFS/SMB, NFS).
enum class NetworkFsMode : uint8_t {
    Auto = 0,  // Detect per-root via statfs(2); treat detected network mounts specially.
    On = 1,    // Force network-filesystem behavior on every root.
    Off = 2,   // Disable network-filesystem behavior.
};

// Controls the statx(2) attribute-cache synchronization strategy on Linux.
enum class StatSyncMode : uint8_t {
    AsStat = 0,    // AT_STATX_SYNC_AS_STAT (default; matches stat(2) semantics).
    DontSync = 1,  // AT_STATX_DONT_SYNC (fast cached reads; tolerate stale attributes).
    ForceSync = 2, // AT_STATX_FORCE_SYNC (strict freshness against server-side edits).
};

struct ScannerConfig {
    std::vector<std::string> roots;
    std::vector<std::string> exclude_patterns = {
        ".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"
    };
    std::vector<std::string> include_patterns;
    bool follow_symlinks = false;
    bool compute_hash = true;
    bool track_missing = false;  // Opt-in: mark cataloged-but-absent files as Missing.
    std::size_t threads = 0;  // 0 = auto (see resolve_worker_threads).
    NetworkFsMode network_fs = NetworkFsMode::Auto;
    StatSyncMode stat_sync = StatSyncMode::AsStat;
    std::size_t io_retries = 3;     // Bounded retries for transient ESTALE/network errors.
    int io_retry_delay_ms = 100;    // Initial backoff delay between retries (ms).
    std::string output_path = "file_inventory.json";
    std::string progress_file;
    std::string workflow_id;
    LogLevel log_level = LogLevel::Info;
};

// Loads scanner settings from a JSON configuration file into `config`.
// Only fields present in the JSON object are updated. Patterns in
// exclude_patterns/include_patterns are validated and compiled during loading.
// If the obsolete "ignore_eadir" key is present, *saw_legacy_ignore_eadir is set
// to true when provided; the key itself is ignored.
bool load_scanner_config(const std::filesystem::path& path,
                         ScannerConfig& config,
                         std::string* error_out = nullptr,
                         bool* saw_legacy_ignore_eadir = nullptr);

// Directory containing the running executable, resolved via /proc/self/exe
// (Linux) with an argv[0]-relative fallback. Used to locate installed config
// files relative to the executable so installs relocated with
// `cmake --install <dir> --prefix <prefix>` are honored at runtime.
std::optional<std::filesystem::path> executable_directory(const char* argv0);

// Installed config candidates in preference order: first `filename` under the
// directory `relative_to_bindir` below the executable directory (honors an
// install-time --prefix override), then `filename` under the configure-time
// absolute `baked_dir` as a fallback. Empty strings skip that candidate.
std::vector<std::filesystem::path> installed_config_candidates(
    const char* argv0, std::string_view relative_to_bindir,
    std::string_view baked_dir, const std::string& filename);

// Resolves the scanner's local hashing worker count. `requested > 0` is returned
// as-is; `requested == 0` means auto: max(1, CPU threads - 1).
std::size_t resolve_worker_threads(std::size_t requested);

// Returns true when `path` resides on a network-mounted filesystem (CIFS/SMB or
// NFS) as reported by statfs(2). Returns false when the filesystem cannot be
// determined, so callers may still force network behavior via --network-fs on.
bool is_network_filesystem(const std::filesystem::path& path);

// Parses a CLI/config string into its enum value; returns nullopt on invalid input.
std::optional<NetworkFsMode> parse_network_fs_mode(std::string_view value);
std::optional<StatSyncMode> parse_stat_sync_mode(std::string_view value);

// Glob matching supporting `*` (zero or more characters) and `?` (single character).
bool matches_glob(std::string_view pattern, std::string_view text);

// Holds compiled scanner patterns (case-sensitive globs by default, plus
// `glob:`, `re:`/`regex:`, and `ire:`/`iregex:` prefixed patterns).
class PatternMatcher {
public:
    // Compiles every pattern once; returns false and sets error_out on the first
    // empty or invalid pattern. Error messages name the field, index and pattern.
    bool compile(const std::vector<std::string>& patterns,
                 std::string_view field_name = "patterns",
                 std::string* error_out = nullptr);

    // Returns true if any pattern matches either `filename` or `relative_path`.
    bool matches(std::string_view filename, std::string_view relative_path = {}) const;

    bool empty() const { return patterns_.empty(); }
    std::size_t size() const { return patterns_.size(); }

private:
    struct CompiledPattern {
        bool is_regex = false;
        std::string glob;
        std::regex regex;
    };
    std::vector<CompiledPattern> patterns_;
};

// Returns true if any pattern matches either `filename` or `relative_path`.
bool matches_any_pattern(const std::vector<std::string>& patterns,
                         std::string_view filename,
                         std::string_view relative_path);

// Case-insensitive extension classification returning "image", "video", "audio",
// "document", or "other".
std::string_view classify_extension(std::string_view ext);
std::string_view classify_path_category(const std::filesystem::path& path);

}  // namespace filededup
