#include "config.hpp"

#include "json.hpp"

#include <array>
#include <cctype>
#include <fstream>
#include <sstream>

namespace filededup {

namespace {

using json = nlohmann::json;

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
