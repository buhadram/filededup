#include "config.hpp"

#include "json.hpp"

#include <array>
#include <cctype>
#include <fstream>
#include <sstream>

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
                         std::string* error_out) {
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
        if (error_out) *error_out = "Config file '" + path.string() + "' must be a JSON object";
        return false;
    }

    if (!read_string_array(doc, "roots", config.roots, error_out)) return false;
    if (!read_string_array(doc, "exclude_patterns", config.exclude_patterns, error_out)) return false;
    if (!read_string_array(doc, "include_patterns", config.include_patterns, error_out)) return false;

    if (doc.contains("follow_symlinks")) {
        if (!doc.at("follow_symlinks").is_boolean()) {
            if (error_out) *error_out = "Config field 'follow_symlinks' must be a boolean";
            return false;
        }
        config.follow_symlinks = doc.at("follow_symlinks").get<bool>();
    }
    if (doc.contains("ignore_eadir")) {
        if (!doc.at("ignore_eadir").is_boolean()) {
            if (error_out) *error_out = "Config field 'ignore_eadir' must be a boolean";
            return false;
        }
        config.ignore_eadir = doc.at("ignore_eadir").get<bool>();
    }
    if (doc.contains("network_fs_mode")) {
        if (!doc.at("network_fs_mode").is_string()) {
            if (error_out) *error_out = "Config field 'network_fs_mode' must be a string (auto|on|off)";
            return false;
        }
        const auto parsed = parse_network_fs_mode(doc.at("network_fs_mode").get<std::string>());
        if (!parsed.has_value()) {
            if (error_out) *error_out = "Invalid 'network_fs_mode' value (expected auto|on|off)";
            return false;
        }
        config.network_fs = *parsed;
    }
    if (doc.contains("stat_sync")) {
        if (!doc.at("stat_sync").is_string()) {
            if (error_out) *error_out = "Config field 'stat_sync' must be a string (default|dont-sync|force-sync)";
            return false;
        }
        const auto parsed = parse_stat_sync_mode(doc.at("stat_sync").get<std::string>());
        if (!parsed.has_value()) {
            if (error_out) *error_out = "Invalid 'stat_sync' value (expected default|dont-sync|force-sync)";
            return false;
        }
        config.stat_sync = *parsed;
    }
    if (doc.contains("io_retries")) {
        if (!doc.at("io_retries").is_number_unsigned() && !doc.at("io_retries").is_number_integer()) {
            if (error_out) *error_out = "Config field 'io_retries' must be an integer >= 0";
            return false;
        }
        const long long r = doc.at("io_retries").get<long long>();
        if (r < 0) {
            if (error_out) *error_out = "Config field 'io_retries' must be >= 0";
            return false;
        }
        config.io_retries = static_cast<std::size_t>(r);
    }
    if (doc.contains("io_retry_delay_ms")) {
        if (!doc.at("io_retry_delay_ms").is_number_unsigned() && !doc.at("io_retry_delay_ms").is_number_integer()) {
            if (error_out) *error_out = "Config field 'io_retry_delay_ms' must be an integer >= 0";
            return false;
        }
        const long long d = doc.at("io_retry_delay_ms").get<long long>();
        if (d < 0) {
            if (error_out) *error_out = "Config field 'io_retry_delay_ms' must be >= 0";
            return false;
        }
        config.io_retry_delay_ms = static_cast<int>(d);
    }
    if (doc.contains("compute_hash")) {
        if (!doc.at("compute_hash").is_boolean()) {
            if (error_out) *error_out = "Config field 'compute_hash' must be a boolean";
            return false;
        }
        config.compute_hash = doc.at("compute_hash").get<bool>();
    }
    if (doc.contains("threads")) {
        if (!doc.at("threads").is_number_unsigned() && !doc.at("threads").is_number_integer()) {
            if (error_out) *error_out = "Config field 'threads' must be an integer >= 1";
            return false;
        }
        const long long t = doc.at("threads").get<long long>();
        if (t < 1) {
            if (error_out) *error_out = "Config field 'threads' must be >= 1";
            return false;
        }
        config.threads = static_cast<std::size_t>(t);
    }
    if (doc.contains("output_path")) {
        if (!doc.at("output_path").is_string()) {
            if (error_out) *error_out = "Config field 'output_path' must be a string";
            return false;
        }
        config.output_path = doc.at("output_path").get<std::string>();
    }
    if (doc.contains("progress_file")) {
        if (!doc.at("progress_file").is_string()) {
            if (error_out) *error_out = "Config field 'progress_file' must be a string";
            return false;
        }
        config.progress_file = doc.at("progress_file").get<std::string>();
    }
    if (doc.contains("workflow_id")) {
        if (!doc.at("workflow_id").is_string()) {
            if (error_out) *error_out = "Config field 'workflow_id' must be a string";
            return false;
        }
        config.workflow_id = doc.at("workflow_id").get<std::string>();
    }
    if (doc.contains("log_level")) {
        if (!doc.at("log_level").is_string()) {
            if (error_out) *error_out = "Config field 'log_level' must be a string";
            return false;
        }
        const auto parsed = parse_log_level(doc.at("log_level").get<std::string>());
        if (!parsed.has_value()) {
            if (error_out) {
                *error_out = "Invalid 'log_level' value: '" +
                             doc.at("log_level").get<std::string>() + "'";
            }
            return false;
        }
        config.log_level = *parsed;
    }
    if (doc.contains("log_file")) {
        if (!doc.at("log_file").is_string()) {
            if (error_out) *error_out = "Config field 'log_file' must be a string";
            return false;
        }
        config.log_file = doc.at("log_file").get<std::string>();
    }

    return true;
}

bool is_eadir_path(const std::filesystem::path& path) {
    for (const auto& part : path) {
        if (part == "@eaDir") {
            return true;
        }
    }
    return false;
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

bool matches_any_pattern(const std::vector<std::string>& patterns,
                         std::string_view filename,
                         std::string_view relative_path) {
    for (const auto& pattern : patterns) {
        if (matches_glob(pattern, filename)) {
            return true;
        }
        if (!relative_path.empty() && matches_glob(pattern, relative_path)) {
            return true;
        }
    }
    return false;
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
