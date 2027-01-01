#pragma once

#include <nlohmann/json.hpp>

#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace filededup {

std::string utc_now_iso8601();
std::string format_utc_iso8601(std::time_t seconds);
std::string generate_workflow_id();

// Validates a JSON manifest against the rules in schemas/inventory.schema.json.
bool validate_inventory_manifest(const nlohmann::json& manifest,
                                 std::vector<std::string>* errors_out = nullptr);

bool write_json_manifest(const std::filesystem::path& path,
                         const nlohmann::json& manifest,
                         std::string* error_out = nullptr);

// Atomically writes a JSON document by writing to a sibling temp file and
// renaming it into place so concurrent readers never observe partial output.
bool write_json_atomic(const std::filesystem::path& path,
                       const nlohmann::json& doc,
                       std::string* error_out = nullptr);

bool read_json_manifest(const std::filesystem::path& path,
                        nlohmann::json& out,
                        std::string* error_out = nullptr);

}  // namespace filededup
