#include "catalog_interchange.hpp"
#include "catalog_store.hpp"
#include "config.hpp"
#include <nlohmann/json.hpp>
#include "json_interface.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

filededup::FileCategory to_catalog_category(std::string_view cat) {
    if (cat == "image") return filededup::FileCategory::Image;
    if (cat == "video") return filededup::FileCategory::Video;
    if (cat == "audio") return filededup::FileCategory::Audio;
    if (cat == "document") return filededup::FileCategory::Document;
    return filededup::FileCategory::Other;
}

std::string json_to_string_opt(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_number_float()) return std::to_string(v.get<double>());
    return "";
}

std::optional<int64_t> parse_int64_json(const json& v) {
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number_unsigned()) return static_cast<int64_t>(v.get<uint64_t>());
    if (v.is_number_float()) return static_cast<int64_t>(v.get<double>());
    if (v.is_string()) {
        try { return std::stoll(v.get<std::string>()); } catch (...) { return std::nullopt; }
    }
    return std::nullopt;
}

std::optional<double> parse_double_json(const json& v) {
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        try { return std::stod(v.get<std::string>()); } catch (...) { return std::nullopt; }
    }
    return std::nullopt;
}

std::optional<double> parse_frame_rate_json(const json& v) {
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        const auto slash = s.find('/');
        try {
            if (slash != std::string::npos) {
                const double num = std::stod(s.substr(0, slash));
                const double den = std::stod(s.substr(slash + 1));
                if (den != 0.0) return num / den;
                return std::nullopt;
            }
            return std::stod(s);
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

bool parse_positive_size(const std::string& val, std::size_t& out) {
    try {
        std::size_t idx = 0;
        const long long parsed = std::stoll(val, &idx);
        if (idx != val.size() || parsed < 1) return false;
        out = static_cast<std::size_t>(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

filededup::CatalogMediaMetadata parse_media_metadata(uint64_t file_id, const json& rec) {
    filededup::CatalogMediaMetadata m;
    m.file_id = file_id;
    const bool has_exif = rec.contains("exif") && rec["exif"].is_object();
    const bool has_ff = rec.contains("ffprobe") && rec["ffprobe"].is_object();
    if (has_exif && has_ff) m.raw_source = "both";
    else if (has_exif) m.raw_source = "exiftool";
    else if (has_ff) m.raw_source = "ffprobe";
    else m.raw_source = "none";

    if (!rec.contains("metadata") || !rec["metadata"].is_object()) {
        m.total_field_count = 15;
        return m;
    }
    const auto& mj = rec["metadata"];
    uint16_t present = 0;

    if (mj.contains("width")) {
        if (auto v = parse_int64_json(mj["width"])) { m.width = static_cast<int32_t>(*v); ++present; }
    }
    if (mj.contains("height")) {
        if (auto v = parse_int64_json(mj["height"])) { m.height = static_cast<int32_t>(*v); ++present; }
    }
    if (mj.contains("duration_seconds")) {
        if (auto v = parse_double_json(mj["duration_seconds"])) {
            m.has_duration = true; m.duration_seconds = *v; ++present;
        }
    } else if (mj.contains("duration")) {
        if (auto v = parse_double_json(mj["duration"])) {
            m.has_duration = true; m.duration_seconds = *v; ++present;
        }
    }
    if (mj.contains("frame_rate")) {
        if (auto v = parse_frame_rate_json(mj["frame_rate"])) {
            m.has_frame_rate = true; m.frame_rate = *v; ++present;
        }
    }
    if (mj.contains("audio_bitrate")) {
        if (auto v = parse_int64_json(mj["audio_bitrate"])) { m.audio_bitrate = *v; ++present; }
    }
    if (mj.contains("sample_rate")) {
        if (auto v = parse_int64_json(mj["sample_rate"])) { m.sample_rate = static_cast<int32_t>(*v); ++present; }
    }
    if (mj.contains("date_time_original")) {
        m.date_time_original = json_to_string_opt(mj["date_time_original"]);
        if (!m.date_time_original.empty()) {
            const std::string& d = m.date_time_original;
            m.date_timezone_status = "unknown";
            if (d.back() == 'Z' || d.back() == 'z') {
                m.date_timezone_status = "utc";
            } else {
                for (std::size_t i = d.size(); i-- > 10;) {
                    if (d[i] == '+' || d[i] == '-') {
                        const std::string rest = d.substr(i + 1);
                        if (!rest.empty() && rest.size() <= 5 &&
                            rest.find_first_not_of("0123456789:") == std::string::npos) {
                            m.date_timezone_status = "offset";
                        }
                        break;
                    }
                }
            }
            ++present;
        }
    }
    if (mj.contains("gps_latitude")) {
        if (auto v = parse_double_json(mj["gps_latitude"])) { m.has_gps = true; m.gps_latitude = *v; }
    }
    if (mj.contains("gps_longitude")) {
        if (auto v = parse_double_json(mj["gps_longitude"])) { m.has_gps = true; m.gps_longitude = *v; }
    }
    if (mj.contains("gps_timezone")) {
        m.gps_timezone = json_to_string_opt(mj["gps_timezone"]);
    }
    if (mj.contains("video_codec")) {
        m.video_codec = json_to_string_opt(mj["video_codec"]);
        if (!m.video_codec.empty()) ++present;
    }
    if (mj.contains("audio_codec")) {
        m.audio_codec = json_to_string_opt(mj["audio_codec"]);
        if (!m.audio_codec.empty()) ++present;
    }
    if (mj.contains("make")) {
        m.camera_make = json_to_string_opt(mj["make"]);
        if (!m.camera_make.empty()) ++present;
    }
    if (mj.contains("model")) {
        m.camera_model = json_to_string_opt(mj["model"]);
        if (!m.camera_model.empty()) ++present;
    }
    if (mj.contains("title")) {
        m.title = json_to_string_opt(mj["title"]);
        if (!m.title.empty()) ++present;
    }
    if (mj.contains("artist")) {
        m.artist = json_to_string_opt(mj["artist"]);
        if (!m.artist.empty()) ++present;
    }
    if (mj.contains("album")) {
        m.album = json_to_string_opt(mj["album"]);
        if (!m.album.empty()) ++present;
    }
    if (mj.contains("author")) {
        m.author = json_to_string_opt(mj["author"]);
        if (!m.author.empty()) ++present;
    }
    m.non_null_field_count = present;
    m.total_field_count = 15;
    return m;
}

void print_usage() {
    std::cout
        << "Usage: json_to_db --db <catalog.lmdb> [options]\n"
        << "\n"
        << "Options:\n"
        << "  --db <path>              Target LMDB catalog directory (default: filededup.lmdb)\n"
        << "  --inventory <path>       Legacy inventory JSON manifest to import\n"
        << "  --metadata <path>        Legacy metadata JSON manifest to import\n"
        << "  --catalog <path>         Canonical catalog interchange document from db_to_json.\n"
        << "                           Requires --create and a new --db destination; builds and\n"
        << "                           validates a temporary catalog, then publishes it atomically.\n"
        << "                           Cannot be combined with --inventory, --metadata, or\n"
        << "                           --store-raw-metadata.\n"
        << "  --create                 Create catalog if missing (default: open existing only)\n"
        << "  --store-raw-metadata     Persist raw exif/ffprobe blobs into metadata_raw DBI\n"
        << "  --batch-size <N>         Records per LMDB write transaction (default: 1000)\n"
        << "  -h, --help               Show this help message\n";
}

int run_catalog_import(const std::string& catalog_path, const std::string& db_path) {
    filededup::CatalogRecordCounts counts;
    std::string err;
    if (!filededup::import_catalog_from_json(catalog_path, db_path, &counts, &err)) {
        std::cerr << "Catalog import failed: " << err << "\n";
        return 1;
    }
    std::cout << "Imported catalog " << catalog_path << " -> " << db_path << "\n"
              << "  files=" << counts.files
              << " metadata=" << counts.metadata
              << " raw_metadata=" << counts.raw_metadata
              << " fingerprints=" << counts.fingerprints << "\n"
              << "  duplicate_groups=" << counts.duplicate_groups
              << " recommendations=" << counts.recommendations
              << " operations=" << counts.operations
              << " errors=" << counts.errors << "\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string db_path = "filededup.lmdb";
    std::string inventory_path;
    std::string metadata_path;
    std::string catalog_path;
    bool create_if_missing = false;
    bool store_raw_metadata = false;
    std::size_t batch_size = 1000;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--db") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --db\n"; return 2; }
            db_path = argv[++i];
        } else if (arg == "--inventory") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --inventory\n"; return 2; }
            inventory_path = argv[++i];
        } else if (arg == "--metadata") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --metadata\n"; return 2; }
            metadata_path = argv[++i];
        } else if (arg == "--catalog") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --catalog\n"; return 2; }
            catalog_path = argv[++i];
        } else if (arg == "--create") {
            create_if_missing = true;
        } else if (arg == "--store-raw-metadata") {
            store_raw_metadata = true;
        } else if (arg == "--batch-size") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --batch-size\n"; return 2; }
            if (!parse_positive_size(argv[++i], batch_size)) {
                std::cerr << "Invalid --batch-size value (must be >= 1)\n";
                return 2;
            }
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        }
    }

    if (!catalog_path.empty()) {
        if (!inventory_path.empty() || !metadata_path.empty() || store_raw_metadata) {
            std::cerr << "--catalog cannot be combined with --inventory, --metadata, or --store-raw-metadata\n";
            return 2;
        }
        if (!create_if_missing) {
            std::cerr << "--catalog builds a new catalog and requires --create\n";
            return 2;
        }
        return run_catalog_import(catalog_path, db_path);
    }

    if (inventory_path.empty() && metadata_path.empty()) {
        std::cerr << "Specify at least one of --inventory, --metadata, or --catalog\n";
        return 2;
    }

    filededup::CatalogConfig cfg;
    cfg.open_mode = create_if_missing ? filededup::CatalogOpenMode::CreateIfMissing
                                      : filededup::CatalogOpenMode::OpenExisting;
    filededup::CatalogStore store;
    std::string err;
    if (!store.open(db_path, cfg, &err)) {
        std::cerr << "Failed to open LMDB catalog '" << db_path << "': " << err << "\n";
        return 1;
    }

    std::size_t imported_files = 0;
    std::size_t imported_meta = 0;
    std::unordered_map<std::string, uint64_t> legacy_id_to_lmdb;

    if (!inventory_path.empty()) {
        json inv;
        if (!filededup::read_json_manifest(inventory_path, inv, &err)) {
            std::cerr << err << "\n";
            return 1;
        }
        if (!inv.is_object() || !inv.contains("files") || !inv["files"].is_array()) {
            std::cerr << "Invalid inventory manifest: missing 'files' array\n";
            return 1;
        }

        const auto& files = inv["files"];
        for (std::size_t offset = 0; offset < files.size(); offset += batch_size) {
            const std::size_t end_idx = std::min(offset + batch_size, files.size());
            std::string txn_err;
            std::size_t batch_count = 0;
            std::unordered_map<std::string, uint64_t> batch_ids;
            const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                batch_count = 0;
                batch_ids.clear();
                for (std::size_t i = offset; i < end_idx; ++i) {
                    const auto& f = files[i];
                    const std::string path = f.value("path", "");
                    if (path.empty()) continue;

                    filededup::CatalogFileRecord rec;
                    rec.path = path;
                    if (f.contains("size_bytes") && !f["size_bytes"].is_null()) {
                        if (auto v = parse_int64_json(f["size_bytes"])) {
                            rec.size_bytes = static_cast<uint64_t>(*v);
                        }
                    }
                    if (f.contains("permissions") && !f["permissions"].is_null()) {
                        if (auto v = parse_int64_json(f["permissions"])) {
                            rec.permissions = static_cast<uint32_t>(*v);
                        }
                    }
                    if (f.contains("inode") && !f["inode"].is_null() &&
                        f.contains("device_id") && !f["device_id"].is_null()) {
                        auto ino = parse_int64_json(f["inode"]);
                        auto dev = parse_int64_json(f["device_id"]);
                        if (ino && dev) {
                            rec.has_dev_inode = true;
                            rec.inode = static_cast<uint64_t>(*ino);
                            rec.device_id = static_cast<uint64_t>(*dev);
                        }
                    }
                    rec.category = to_catalog_category(filededup::classify_path_category(path));
                    if (f.contains("sha256") && f["sha256"].is_string()) {
                        if (auto raw = filededup::sha256_hex_to_raw(f["sha256"].get<std::string>())) {
                            rec.has_full_sha256 = true;
                            rec.full_sha256 = *raw;
                            rec.hash_state = filededup::HashState::Full;
                        }
                    }
                    const uint64_t fid = batch.upsert_file(rec, &txn_err);
                    if (fid == 0) return false;
                    const std::string legacy_id = f.value("file_id", "");
                    if (!legacy_id.empty()) {
                        batch_ids[legacy_id] = fid;
                    }
                    ++batch_count;
                }
                return true;
            }, &txn_err);
            if (!ok) {
                std::cerr << "Inventory import failed: " << txn_err << "\n";
                return 1;
            }
            imported_files += batch_count;
            for (auto& kv : batch_ids) {
                legacy_id_to_lmdb[kv.first] = kv.second;
            }
        }
    }

    if (!metadata_path.empty()) {
        json meta_doc;
        if (!filededup::read_json_manifest(metadata_path, meta_doc, &err)) {
            std::cerr << err << "\n";
            return 1;
        }
        if (!meta_doc.is_object() || !meta_doc.contains("files") || !meta_doc["files"].is_array()) {
            std::cerr << "Invalid metadata manifest: missing 'files' array\n";
            return 1;
        }

        const auto& files = meta_doc["files"];
        for (std::size_t offset = 0; offset < files.size(); offset += batch_size) {
            const std::size_t end_idx = std::min(offset + batch_size, files.size());
            struct ResolvedMeta {
                uint64_t existing_fid = 0;
                bool existing_has_hash = false;
                std::string path;
                const json* rec_json = nullptr;
            };
            std::vector<ResolvedMeta> chunk;
            chunk.reserve(end_idx - offset);
            for (std::size_t i = offset; i < end_idx; ++i) {
                ResolvedMeta r;
                r.rec_json = &files[i];
                r.path = files[i].value("path", "");
                if (!r.path.empty()) {
                    if (auto existing = store.find_file_by_path(r.path)) {
                        r.existing_fid = existing->file_id;
                        r.existing_has_hash = existing->has_full_sha256 &&
                                              existing->hash_state == filededup::HashState::Full;
                    }
                }
                if (r.existing_fid == 0) {
                    const std::string legacy_id = files[i].value("file_id", "");
                    auto it = legacy_id_to_lmdb.find(legacy_id);
                    if (it != legacy_id_to_lmdb.end()) {
                        r.existing_fid = it->second;
                        if (auto existing = store.get_file_by_id(r.existing_fid)) {
                            r.existing_has_hash = existing->has_full_sha256 &&
                                                  existing->hash_state == filededup::HashState::Full;
                        }
                    }
                }
                chunk.push_back(std::move(r));
            }

            std::string txn_err;
            std::size_t batch_count = 0;
            const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                batch_count = 0;
                for (const auto& item : chunk) {
                    const json& rec_json = *item.rec_json;
                    uint64_t fid = item.existing_fid;
                    if (fid == 0 && !item.path.empty()) {
                        filededup::CatalogFileRecord new_rec;
                        new_rec.path = item.path;
                        new_rec.category = to_catalog_category(filededup::classify_path_category(item.path));
                        fid = batch.upsert_file(new_rec, &txn_err);
                        if (fid == 0) return false;
                    }
                    if (fid == 0) continue;

                    bool has_hash = item.existing_has_hash;
                    if (rec_json.contains("sha256") && rec_json["sha256"].is_string()) {
                        if (auto raw = filededup::sha256_hex_to_raw(rec_json["sha256"].get<std::string>())) {
                            if (!batch.set_sha256(fid, *raw, &txn_err)) return false;
                            has_hash = true;
                        }
                    }

                    const auto meta_rec = parse_media_metadata(fid, rec_json);
                    if (!batch.put_metadata(meta_rec, &txn_err)) return false;

                    if (store_raw_metadata) {
                        const bool has_exif = rec_json.contains("exif") && !rec_json["exif"].is_null();
                        const bool has_ff = rec_json.contains("ffprobe") && !rec_json["ffprobe"].is_null();
                        if (has_exif || has_ff) {
                            filededup::CatalogRawMetadata raw;
                            raw.file_id = fid;
                            if (has_exif) {
                                const std::string s = rec_json["exif"].dump();
                                raw.exif_blob.assign(s.begin(), s.end());
                            }
                            if (has_ff) {
                                const std::string s = rec_json["ffprobe"].dump();
                                raw.ffprobe_blob.assign(s.begin(), s.end());
                            }
                            if (!batch.put_raw_metadata(raw, &txn_err)) return false;
                        }
                    }

                    if (has_hash) {
                        if (!batch.set_meta_state(fid, filededup::MetadataState::Done, &txn_err)) {
                            return false;
                        }
                    }
                    ++batch_count;
                }
                return true;
            }, &txn_err);
            if (!ok) {
                std::cerr << "Metadata import failed: " << txn_err << "\n";
                return 1;
            }
            imported_meta += batch_count;
        }
    }

    std::cout << "Imported " << imported_files << " inventory records and "
              << imported_meta << " metadata records -> " << db_path << "\n";
    return 0;
}
