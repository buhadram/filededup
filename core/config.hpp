#pragma once

#include "logger.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace filededup {

struct ScannerConfig {
    std::vector<std::string> roots;
    std::vector<std::string> exclude_patterns;
    std::vector<std::string> include_patterns;
    bool follow_symlinks = false;
    bool ignore_eadir = true;
    bool compute_hash = false;
    std::size_t threads = 1;
    std::string output_path = "file_inventory.json";
    std::string workflow_id;
    LogLevel log_level = LogLevel::Info;
    std::string log_file;
};

// Loads scanner settings from a JSON configuration file into `config`.
// Only fields present in the JSON object are updated.
bool load_scanner_config(const std::filesystem::path& path,
                         ScannerConfig& config,
                         std::string* error_out = nullptr);

// Returns true if `path` has a component named exactly "@eaDir" (Synology DSM
// system-metadata directory) at any depth, including the trailing component.
bool is_eadir_path(const std::filesystem::path& path);

// Glob matching supporting `*` (zero or more characters) and `?` (single character).
bool matches_glob(std::string_view pattern, std::string_view text);

// Returns true if any pattern matches either `filename` or `relative_path`.
bool matches_any_pattern(const std::vector<std::string>& patterns,
                         std::string_view filename,
                         std::string_view relative_path);

// Case-insensitive extension classification returning "image", "video", "audio",
// "document", or "other".
std::string_view classify_extension(std::string_view ext);
std::string_view classify_path_category(const std::filesystem::path& path);

}  // namespace filededup
