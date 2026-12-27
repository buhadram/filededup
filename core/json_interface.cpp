#include "json_interface.hpp"

#include "hashing.hpp"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <unistd.h>

namespace filededup {

namespace {

using json = nlohmann::json;

void add_error(std::vector<std::string>* errors_out, const std::string& msg) {
    if (errors_out) {
        errors_out->push_back(msg);
    }
}

bool is_valid_file_id(const std::string& id) {
    if (id.size() < 11 || !id.starts_with("file_")) {
        return false;
    }
    for (std::size_t i = 5; i < id.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(id[i]))) {
            return false;
        }
    }
    return true;
}

bool is_lowercase_sha256_hex(const std::string& hex) {
    if (hex.size() != 64) {
        return false;
    }
    for (char ch : hex) {
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_lower_hex = (ch >= 'a' && ch <= 'f');
        if (!is_digit && !is_lower_hex) {
            return false;
        }
    }
    return true;
}

bool is_nonneg_int_json(const json& value) {
    if (value.is_number_unsigned()) {
        return true;
    }
    if (value.is_number_integer()) {
        return value.get<long long>() >= 0;
    }
    return false;
}

bool validate_timestamp_field(const json& fs_obj,
                              const char* key,
                              const std::string& prefix,
                              std::vector<std::string>* errors_out) {
    if (!fs_obj.contains(key)) {
        add_error(errors_out, prefix + " missing required field '" + key + "'");
        return false;
    }
    const auto& val = fs_obj.at(key);
    if (val.is_null()) {
        return true;
    }
    if (!val.is_object()) {
        add_error(errors_out, prefix + "." + key + " must be an object or null");
        return false;
    }
    bool ok = true;
    if (!val.contains("value") || !val.at("value").is_string() ||
        val.at("value").get<std::string>().empty()) {
        add_error(errors_out, prefix + "." + key + ".value must be a non-empty string");
        ok = false;
    }
    if (!val.contains("timezone_status") || !val.at("timezone_status").is_string()) {
        add_error(errors_out, prefix + "." + key + ".timezone_status must be a string");
        ok = false;
    } else {
        const std::string tz = val.at("timezone_status").get<std::string>();
        if (tz != "utc" && tz != "local" && tz != "offset" && tz != "unknown") {
            add_error(errors_out, prefix + "." + key + ".timezone_status has invalid value '" + tz + "'");
            ok = false;
        }
    }
    return ok;
}

}  // namespace

std::string format_utc_iso8601(std::time_t seconds) {
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string utc_now_iso8601() {
    const auto now = std::chrono::system_clock::now();
    return format_utc_iso8601(std::chrono::system_clock::to_time_t(now));
}

std::string generate_workflow_id() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char ts_buf[32];
    std::strftime(ts_buf, sizeof(ts_buf), "%Y%m%dT%H%M%SZ", &tm);

    std::random_device rd;
    const unsigned int suffix = rd();
    char hex_buf[16];
    std::snprintf(hex_buf, sizeof(hex_buf), "%08x", suffix);
    return std::string(ts_buf) + "-" + hex_buf;
}

bool validate_inventory_manifest(const json& manifest,
                                 std::vector<std::string>* errors_out) {
    bool ok = true;
    if (!manifest.is_object()) {
        add_error(errors_out, "Manifest root must be a JSON object");
        return false;
    }

    if (!manifest.contains("schema_version") || !manifest.at("schema_version").is_string() ||
        manifest.at("schema_version").get<std::string>() != "1.0") {
        add_error(errors_out, "Field 'schema_version' must be string \"1.0\"");
        ok = false;
    }
    if (!manifest.contains("workflow_id") || !manifest.at("workflow_id").is_string() ||
        manifest.at("workflow_id").get<std::string>().empty()) {
        add_error(errors_out, "Field 'workflow_id' must be a non-empty string");
        ok = false;
    }
    if (!manifest.contains("tool") || !manifest.at("tool").is_string() ||
        manifest.at("tool").get<std::string>() != "file_scanner") {
        add_error(errors_out, "Field 'tool' must be string \"file_scanner\"");
        ok = false;
    }
    if (!manifest.contains("created_at") || !manifest.at("created_at").is_string() ||
        manifest.at("created_at").get<std::string>().empty()) {
        add_error(errors_out, "Field 'created_at' must be a non-empty ISO-8601 string");
        ok = false;
    }
    if (!manifest.contains("status") || !manifest.at("status").is_string()) {
        add_error(errors_out, "Field 'status' must be a string");
        ok = false;
    } else {
        const std::string status = manifest.at("status").get<std::string>();
        if (status != "completed" && status != "completed_with_errors" && status != "failed") {
            add_error(errors_out, "Field 'status' has invalid value '" + status + "'");
            ok = false;
        }
    }

    if (manifest.contains("roots")) {
        if (!manifest.at("roots").is_array()) {
            add_error(errors_out, "Field 'roots' must be an array of strings");
            ok = false;
        } else {
            for (std::size_t i = 0; i < manifest.at("roots").size(); ++i) {
                if (!manifest.at("roots")[i].is_string()) {
                    add_error(errors_out, "roots[" + std::to_string(i) + "] must be a string");
                    ok = false;
                }
            }
        }
    }

    if (!manifest.contains("files") || !manifest.at("files").is_array()) {
        add_error(errors_out, "Field 'files' must be an array");
        ok = false;
    } else {
        const auto& files = manifest.at("files");
        for (std::size_t i = 0; i < files.size(); ++i) {
            const std::string prefix = "files[" + std::to_string(i) + "]";
            const auto& f = files[i];
            if (!f.is_object()) {
                add_error(errors_out, prefix + " must be an object");
                ok = false;
                continue;
            }
            if (!f.contains("file_id") || !f.at("file_id").is_string() ||
                !is_valid_file_id(f.at("file_id").get<std::string>())) {
                add_error(errors_out, prefix + ".file_id must match ^file_[0-9]{6,}$");
                ok = false;
            }
            for (const char* str_field : {"path", "filename", "extension"}) {
                if (!f.contains(str_field) || !f.at(str_field).is_string()) {
                    add_error(errors_out, prefix + "." + str_field + " must be a string");
                    ok = false;
                }
            }
            if (!f.contains("size_bytes") || !is_nonneg_int_json(f.at("size_bytes"))) {
                add_error(errors_out, prefix + ".size_bytes must be a non-negative integer");
                ok = false;
            }
            if (!f.contains("permissions") || !is_nonneg_int_json(f.at("permissions"))) {
                add_error(errors_out, prefix + ".permissions must be a non-negative integer");
                ok = false;
            }
            for (const char* opt_int : {"inode", "device_id"}) {
                if (!f.contains(opt_int)) {
                    add_error(errors_out, prefix + " missing required field '" + opt_int + "'");
                    ok = false;
                } else if (!f.at(opt_int).is_null() && !is_nonneg_int_json(f.at(opt_int))) {
                    add_error(errors_out, prefix + "." + opt_int + " must be a non-negative integer or null");
                    ok = false;
                }
            }
            if (!f.contains("filesystem") || !f.at("filesystem").is_object()) {
                add_error(errors_out, prefix + ".filesystem must be an object");
                ok = false;
            } else {
                const auto& fs_obj = f.at("filesystem");
                if (!validate_timestamp_field(fs_obj, "created_time", prefix + ".filesystem", errors_out)) {
                    ok = false;
                }
                if (!validate_timestamp_field(fs_obj, "modified_time", prefix + ".filesystem", errors_out)) {
                    ok = false;
                }
            }
            if (!f.contains("sha256")) {
                add_error(errors_out, prefix + " missing required field 'sha256'");
                ok = false;
            } else if (!f.at("sha256").is_null()) {
                if (!f.at("sha256").is_string() ||
                    !is_lowercase_sha256_hex(f.at("sha256").get<std::string>())) {
                    add_error(errors_out, prefix + ".sha256 must be a 64-char lowercase hex string or null");
                    ok = false;
                }
            }
            if (!f.contains("metadata_status") || !f.at("metadata_status").is_string()) {
                add_error(errors_out, prefix + ".metadata_status must be a string");
                ok = false;
            } else {
                const std::string ms = f.at("metadata_status").get<std::string>();
                if (ms != "pending" && ms != "done" && ms != "error" && ms != "skipped") {
                    add_error(errors_out, prefix + ".metadata_status has invalid value '" + ms + "'");
                    ok = false;
                }
            }
        }
    }

    if (!manifest.contains("errors") || !manifest.at("errors").is_array()) {
        add_error(errors_out, "Field 'errors' must be an array");
        ok = false;
    } else {
        const auto& errs = manifest.at("errors");
        for (std::size_t i = 0; i < errs.size(); ++i) {
            const std::string prefix = "errors[" + std::to_string(i) + "]";
            const auto& e = errs[i];
            if (!e.is_object()) {
                add_error(errors_out, prefix + " must be an object");
                ok = false;
                continue;
            }
            for (const char* field : {"file_id", "path", "stage", "message"}) {
                if (!e.contains(field) || !e.at(field).is_string()) {
                    add_error(errors_out, prefix + "." + field + " must be a string");
                    ok = false;
                }
            }
        }
    }

    return ok;
}

bool write_json_manifest(const std::filesystem::path& path,
                         const json& manifest,
                         std::string* error_out) {
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error_out) {
                *error_out = "Failed to create output directory '" +
                             path.parent_path().string() + "': " + ec.message();
            }
            return false;
        }
    }
    std::ofstream ofs(path);
    if (!ofs.is_open()) {
        if (error_out) *error_out = "Failed to open output file '" + path.string() + "'";
        return false;
    }
    ofs << manifest.dump(2) << "\n";
    ofs.flush();
    if (!ofs.good()) {
        if (error_out) *error_out = "Failed to write output file '" + path.string() + "'";
        return false;
    }
    return true;
}

bool write_json_atomic(const std::filesystem::path& path,
                       const json& doc,
                       std::string* error_out) {
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error_out) {
                *error_out = "Failed to create directory '" +
                             path.parent_path().string() + "': " + ec.message();
            }
            return false;
        }
    }

    const std::filesystem::path tmp_path =
        path.string() + ".tmp." + std::to_string(static_cast<long long>(::getpid()));

    {
        std::ofstream ofs(tmp_path, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!ofs.is_open()) {
            if (error_out) *error_out = "Failed to open temporary file '" + tmp_path.string() + "'";
            return false;
        }
        ofs << doc.dump(2) << "\n";
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            if (error_out) *error_out = "Failed to write temporary file '" + tmp_path.string() + "'";
            return false;
        }
    }

    std::error_code ren_ec;
    std::filesystem::rename(tmp_path, path, ren_ec);
    if (ren_ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        if (error_out) {
            *error_out = "Failed to rename '" + tmp_path.string() + "' to '" +
                         path.string() + "': " + ren_ec.message();
        }
        return false;
    }
    return true;
}

bool read_json_manifest(const std::filesystem::path& path,
                        json& out,
                        std::string* error_out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        if (error_out) *error_out = "Failed to open JSON file '" + path.string() + "'";
        return false;
    }
    try {
        ifs >> out;
    } catch (const std::exception& ex) {
        if (error_out) {
            *error_out = "Failed to parse JSON file '" + path.string() + "': " + ex.what();
        }
        return false;
    }
    return true;
}

}  // namespace filededup
