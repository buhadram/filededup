#include "config.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef __linux__
#include <sys/statfs.h>
#endif

namespace filededup {

namespace {

using json = nlohmann::json;

#ifdef __linux__
// Linux superblock magic numbers for network filesystems. Defined here to avoid
// depending on <linux/magic.h>, which does not ship uniformly across libc/toolchains.
constexpr long kCifsMagicNumber = 0xFF534D42L;  // cifs.ko
constexpr long kSmb2MagicNumber = 0xFE534D42L;  // smb2/smb3.ko
constexpr long kSmbSuperMagic = 0x517BL;        // legacy smbfs
constexpr long kNfsSuperMagic = 0x6969L;        // nfs.ko
#endif

bool read_string_array(const json& obj,
                       const char* key,
                       std::vector<std::string>& out,
                       std::string* error_out) {
    if (!obj.contains(key)) {
        return true;
    }
    const auto& value = obj.at(key);
    if (!value.is_array()) {
        if (error_out) *error_out = std::string("Config field '") + key + "' must be an array of strings";
        return false;
    }
    std::vector<std::string> parsed;
    parsed.reserve(value.size());
    for (const auto& item : value) {
        if (!item.is_string()) {
            if (error_out) *error_out = std::string("Config field '") + key + "' must contain only strings";
            return false;
        }
        parsed.push_back(item.get<std::string>());
    }
    out = std::move(parsed);
    return true;
}

}  // namespace

bool load_scanner_config(const std::filesystem::path& path,
                         ScannerConfig& config,
                         std::string* error_out,
                         bool* saw_legacy_ignore_eadir) {
    if (saw_legacy_ignore_eadir) {
        *saw_legacy_ignore_eadir = false;
    }
    // Transactional load: a rejected document leaves `config` untouched.
    const ScannerConfig original_config = config;
    const auto fail = [&](const std::string& message) {
        config = original_config;
        if (saw_legacy_ignore_eadir) {
            *saw_legacy_ignore_eadir = false;
        }
        if (error_out) {
            *error_out = "Config file '" + path.string() + "': " + message;
        }
        return false;
    };

    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        if (error_out) *error_out = "Failed to open config file '" + path.string() + "'";
        return false;
    }
    json doc;
    try {
        ifs >> doc;
    } catch (const std::exception& ex) {
        if (error_out) {
            *error_out = "Failed to parse config file '" + path.string() + "': " + ex.what();
        }
        return false;
    }
    if (!doc.is_object()) {
        return fail("must be a JSON object");
    }

    std::string detail;
    if (!read_string_array(doc, "roots", config.roots, &detail) ||
        !read_string_array(doc, "exclude_patterns", config.exclude_patterns, &detail) ||
        !read_string_array(doc, "include_patterns", config.include_patterns, &detail)) {
        return fail(detail);
    }

    PatternMatcher pattern_validator;
    std::string pattern_error;
    if (!pattern_validator.compile(config.exclude_patterns, "exclude_patterns", &pattern_error) ||
        !pattern_validator.compile(config.include_patterns, "include_patterns", &pattern_error)) {
        return fail(pattern_error);
    }

    if (saw_legacy_ignore_eadir && doc.contains("ignore_eadir")) {
        *saw_legacy_ignore_eadir = true;
    }

    if (doc.contains("follow_symlinks")) {
        if (!doc.at("follow_symlinks").is_boolean()) {
            return fail("Config field 'follow_symlinks' must be a boolean");
        }
        config.follow_symlinks = doc.at("follow_symlinks").get<bool>();
    }
    if (doc.contains("network_fs_mode")) {
        if (!doc.at("network_fs_mode").is_string()) {
            return fail("Config field 'network_fs_mode' must be a string (auto|on|off)");
        }
        const auto parsed = parse_network_fs_mode(doc.at("network_fs_mode").get<std::string>());
        if (!parsed.has_value()) {
            return fail("Invalid 'network_fs_mode' value (expected auto|on|off)");
        }
        config.network_fs = *parsed;
    }
    if (doc.contains("stat_sync")) {
        if (!doc.at("stat_sync").is_string()) {
            return fail("Config field 'stat_sync' must be a string (default|dont-sync|force-sync)");
        }
        const auto parsed = parse_stat_sync_mode(doc.at("stat_sync").get<std::string>());
        if (!parsed.has_value()) {
            return fail("Invalid 'stat_sync' value (expected default|dont-sync|force-sync)");
        }
        config.stat_sync = *parsed;
    }
    if (doc.contains("io_retries")) {
        if (!doc.at("io_retries").is_number_unsigned() && !doc.at("io_retries").is_number_integer()) {
            return fail("Config field 'io_retries' must be an integer >= 0");
        }
        const long long r = doc.at("io_retries").get<long long>();
        if (r < 0) {
            return fail("Config field 'io_retries' must be >= 0");
        }
        config.io_retries = static_cast<std::size_t>(r);
    }
    if (doc.contains("io_retry_delay_ms")) {
        if (!doc.at("io_retry_delay_ms").is_number_unsigned() && !doc.at("io_retry_delay_ms").is_number_integer()) {
            return fail("Config field 'io_retry_delay_ms' must be an integer >= 0");
        }
        const long long d = doc.at("io_retry_delay_ms").get<long long>();
        if (d < 0) {
            return fail("Config field 'io_retry_delay_ms' must be >= 0");
        }
        config.io_retry_delay_ms = static_cast<int>(d);
    }
    if (doc.contains("compute_hash")) {
        if (!doc.at("compute_hash").is_boolean()) {
            return fail("Config field 'compute_hash' must be a boolean");
        }
        config.compute_hash = doc.at("compute_hash").get<bool>();
    }
    if (doc.contains("track_missing")) {
        if (!doc.at("track_missing").is_boolean()) {
            return fail("Config field 'track_missing' must be a boolean");
        }
        config.track_missing = doc.at("track_missing").get<bool>();
    }
    if (doc.contains("threads")) {
        if (!doc.at("threads").is_number_unsigned() && !doc.at("threads").is_number_integer()) {
            return fail("Config field 'threads' must be an integer >= 0");
        }
        const long long t = doc.at("threads").get<long long>();
        if (t < 0) {
            return fail("Config field 'threads' must be >= 0 (0 = auto)");
        }
        config.threads = static_cast<std::size_t>(t);
    }
    if (doc.contains("output_path")) {
        if (!doc.at("output_path").is_string()) {
            return fail("Config field 'output_path' must be a string");
        }
        config.output_path = doc.at("output_path").get<std::string>();
    }
    if (doc.contains("progress_file")) {
        if (!doc.at("progress_file").is_string()) {
            return fail("Config field 'progress_file' must be a string");
        }
        config.progress_file = doc.at("progress_file").get<std::string>();
    }
    if (doc.contains("workflow_id")) {
        if (!doc.at("workflow_id").is_string()) {
            return fail("Config field 'workflow_id' must be a string");
        }
        config.workflow_id = doc.at("workflow_id").get<std::string>();
    }
    if (doc.contains("log_level")) {
        if (!doc.at("log_level").is_string()) {
            return fail("Config field 'log_level' must be a string");
        }
        const auto parsed = parse_log_level(doc.at("log_level").get<std::string>());
        if (!parsed.has_value()) {
            return fail("Invalid 'log_level' value: '" +
                        doc.at("log_level").get<std::string>() + "'");
        }
        config.log_level = *parsed;
    }

    return true;
}

std::optional<std::filesystem::path> executable_directory(const char* argv0) {
    namespace fs = std::filesystem;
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

std::vector<std::filesystem::path> installed_config_candidates(
    const char* argv0, std::string_view relative_to_bindir,
    std::string_view baked_dir, const std::string& filename) {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    const auto append = [&candidates](fs::path path) {
        path = path.lexically_normal();
        if (std::find(candidates.begin(), candidates.end(), path) == candidates.end()) {
            candidates.push_back(std::move(path));
        }
    };
    if (!relative_to_bindir.empty()) {
        if (const auto exe_dir = executable_directory(argv0); exe_dir.has_value()) {
            append(*exe_dir / fs::path(relative_to_bindir) / filename);
        }
    }
    if (!baked_dir.empty()) {
        append(fs::path(baked_dir) / filename);
    }
    return candidates;
}

std::size_t resolve_worker_threads(std::size_t requested) {
    if (requested > 0) {
        return requested;
    }
    const unsigned hw = std::thread::hardware_concurrency();  // 0 when undetectable
    return static_cast<std::size_t>(hw == 0 ? 1 : (hw > 1 ? hw - 1 : 1));
}

bool is_network_filesystem(const std::filesystem::path& path) {
#ifdef __linux__
    struct statfs sfs{};
    if (::statfs(path.c_str(), &sfs) != 0) {
        return false;  // Cannot determine; callers may still force via --network-fs on.
    }
    switch (sfs.f_type) {
        case kCifsMagicNumber:
        case kSmb2MagicNumber:
        case kSmbSuperMagic:
        case kNfsSuperMagic:
            return true;
        default:
            return false;
    }
#else
    (void)path;
    return false;
#endif
}

std::optional<NetworkFsMode> parse_network_fs_mode(std::string_view value) {
    if (value == "auto") return NetworkFsMode::Auto;
    if (value == "on") return NetworkFsMode::On;
    if (value == "off") return NetworkFsMode::Off;
    return std::nullopt;
}

std::optional<StatSyncMode> parse_stat_sync_mode(std::string_view value) {
    if (value == "default" || value == "as-stat") return StatSyncMode::AsStat;
    if (value == "dont-sync") return StatSyncMode::DontSync;
    if (value == "force-sync") return StatSyncMode::ForceSync;
    return std::nullopt;
}

bool matches_glob(std::string_view pattern, std::string_view text) {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star_idx = std::string_view::npos;
    std::size_t match_idx = 0;

    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star_idx = p;
            match_idx = t;
            ++p;
        } else if (star_idx != std::string_view::npos) {
            p = star_idx + 1;
            ++match_idx;
            t = match_idx;
        } else {
            return false;
        }
    }

    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

bool PatternMatcher::compile(const std::vector<std::string>& patterns,
                             std::string_view field_name,
                             std::string* error_out) {
    std::vector<CompiledPattern> compiled;
    compiled.reserve(patterns.size());

    const auto fail = [&](std::size_t index, const std::string& pattern,
                          const std::string& reason) {
        if (error_out) {
            *error_out = "Invalid pattern '" + pattern + "' in '" +
                         std::string(field_name) + "' at index " +
                         std::to_string(index) + ": " + reason;
        }
        return false;
    };

    for (std::size_t index = 0; index < patterns.size(); ++index) {
        const std::string& pattern = patterns[index];
        if (pattern.empty()) {
            return fail(index, pattern, "pattern must not be empty");
        }

        CompiledPattern entry;
        if (pattern.starts_with("glob:")) {
            entry.glob = pattern.substr(5);
            if (entry.glob.empty()) {
                return fail(index, pattern, "glob expression must not be empty");
            }
        } else if (pattern.starts_with("re:") || pattern.starts_with("regex:") ||
                   pattern.starts_with("ire:") || pattern.starts_with("iregex:")) {
            std::string_view expression;
            bool case_insensitive = false;
            if (pattern.starts_with("iregex:")) {
                expression = std::string_view(pattern).substr(7);
                case_insensitive = true;
            } else if (pattern.starts_with("ire:")) {
                expression = std::string_view(pattern).substr(4);
                case_insensitive = true;
            } else if (pattern.starts_with("regex:")) {
                expression = std::string_view(pattern).substr(6);
            } else {
                expression = std::string_view(pattern).substr(3);
            }
            if (expression.empty()) {
                return fail(index, pattern, "regex expression must not be empty");
            }

            std::regex_constants::syntax_option_type flags =
                std::regex_constants::ECMAScript | std::regex_constants::optimize;
            if (case_insensitive) {
                flags = flags | std::regex_constants::icase;
            }
            try {
                entry.regex = std::regex(std::string(expression), flags);
            } catch (const std::regex_error& ex) {
                return fail(index, pattern,
                            std::string("invalid regular expression: ") + ex.what());
            }
            entry.is_regex = true;
        } else {
            entry.glob = pattern;
        }
        compiled.push_back(std::move(entry));
    }

    patterns_ = std::move(compiled);
    return true;
}

bool PatternMatcher::matches(std::string_view filename,
                             std::string_view relative_path) const {
    const auto matches_text = [](const CompiledPattern& pattern, std::string_view text) {
        if (pattern.is_regex) {
            try {
                return std::regex_search(text.begin(), text.end(), pattern.regex);
            } catch (const std::exception&) {
                // Match-time regex failures (e.g. complexity limits on huge
                // inputs) must not abort a scan mid-traversal.
                return false;
            }
        }
        return matches_glob(pattern.glob, text);
    };

    for (const auto& pattern : patterns_) {
        if (matches_text(pattern, filename)) {
            return true;
        }
        if (!relative_path.empty() && matches_text(pattern, relative_path)) {
            return true;
        }
    }
    return false;
}

bool matches_any_pattern(const std::vector<std::string>& patterns,
                         std::string_view filename,
                         std::string_view relative_path) {
    PatternMatcher matcher;
    std::string error;
    if (!matcher.compile(patterns, "patterns", &error)) {
        // Legacy helper has no error channel: fall back to per-pattern
        // compilation so one invalid regex does not hide valid globs.
        for (const auto& pattern : patterns) {
            PatternMatcher single;
            std::string single_error;
            if (single.compile({pattern}, "patterns", &single_error) &&
                single.matches(filename, relative_path)) {
                return true;
            }
        }
        return false;
    }
    return matcher.matches(filename, relative_path);
}

std::string_view classify_extension(std::string_view ext) {
    std::string lower;
    lower.reserve(ext.size());
    for (char ch : ext) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    static constexpr std::array<std::string_view, 20> kImages = {
        ".jpg", ".jpeg", ".png", ".gif", ".bmp", ".tif", ".tiff", ".webp",
        ".heic", ".heif", ".raw", ".cr2", ".cr3", ".nef", ".arw", ".dng",
        ".orf", ".rw2", ".pgm", ".ppm"
    };
    static constexpr std::array<std::string_view, 13> kVideos = {
        ".mp4", ".mov", ".mkv", ".avi", ".wmv", ".flv", ".webm", ".m4v",
        ".mpg", ".mpeg", ".3gp", ".mts", ".m2ts"
    };
    static constexpr std::array<std::string_view, 10> kAudio = {
        ".mp3", ".flac", ".wav", ".aac", ".m4a", ".ogg", ".opus", ".wma",
        ".aiff", ".alac"
    };
    static constexpr std::array<std::string_view, 14> kDocuments = {
        ".pdf", ".doc", ".docx", ".odt", ".rtf", ".txt", ".md", ".csv",
        ".xls", ".xlsx", ".ods", ".ppt", ".pptx", ".odp"
    };
    for (auto e : kImages) if (lower == e) return "image";
    for (auto e : kVideos) if (lower == e) return "video";
    for (auto e : kAudio) if (lower == e) return "audio";
    for (auto e : kDocuments) if (lower == e) return "document";
    return "other";
}

std::string_view classify_path_category(const std::filesystem::path& path) {
    return classify_extension(path.extension().string());
}

}  // namespace filededup
