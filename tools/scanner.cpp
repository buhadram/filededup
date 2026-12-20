#include "json.hpp"
#ifdef FILEDEDUP_HAVE_CATALOG_STORE
#include "catalog_store.hpp"
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string iso_time(const fs::file_time_type& t) {
    auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

static std::string ext_of(const std::string& name) {
    auto pos = name.find_last_of('.');
    if (pos == std::string::npos) return "";
    return name.substr(pos);
}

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

    std::vector<std::string> roots;
    std::string out = "file_inventory.json";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::cout << "Usage: filededup [roots...] [--output file_inventory.json]\n"
                         "       filededup catalog init [--db filededup.lmdb]\n";
            return 0;
        }
        if (a == "--output" && i + 1 < argc) { out = argv[++i]; }
        else roots.push_back(a);
    }
    if (roots.empty()) roots.push_back(".");

    json files = json::array();
    int id = 1;
    for (auto& root : roots) {
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied);
             it != fs::recursive_directory_iterator(); ++it) {
            if (it->is_symlink()) { it.disable_recursion_pending(); continue; }
            if (!it->is_regular_file()) continue;
            std::error_code ec;
            auto st = it->status(ec);
            if (ec) continue;
            auto& p = it->path();
            std::string filename = p.filename().string();
            json f;
            char buf[32];
            std::snprintf(buf, sizeof(buf), "file_%06d", id++);
            f["file_id"] = buf;
            f["path"] = fs::absolute(p).string();
            f["filename"] = filename;
            f["extension"] = ext_of(filename);
            f["size_bytes"] = (long long)fs::file_size(p, ec);
            f["filesystem"] = json::object();
            auto ft = fs::last_write_time(p, ec);
            f["filesystem"]["modified_time"] = ec ? nullptr : json{{"value", iso_time(ft)}, {"timezone_status", "unknown"}};
            // created time not portable; record modified as proxy? keep null
            f["filesystem"]["created_time"] = nullptr;
            f["permissions"] = (int)(st.permissions());
            f["sha256"] = nullptr;
            f["metadata_status"] = "pending";
            files.push_back(f);
        }
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "file_scanner";
    manifest["files"] = files;
    std::ofstream ofs(out);
    ofs << manifest.dump(2);
    std::cout << "Scanned " << files.size() << " files -> " << out << "\n";
    return 0;
}
