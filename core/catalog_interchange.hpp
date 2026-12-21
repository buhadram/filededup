#pragma once

#include "catalog_store.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace filededup {

// Canonical LMDB <-> JSON catalog interchange (Tool 8). The document is described by
// schemas/catalog.schema.json and is written/read as a stream, so memory stays bounded by
// the largest single record rather than by the catalog size.
inline constexpr const char* kCatalogInterchangeFormat = "filededup-catalog";
inline constexpr const char* kCatalogInterchangeSchemaVersion = "1.0";
inline constexpr const char* kCatalogInterchangeToolVersion = "1.0.0";

// Number of primary records of each type, in document order.
struct CatalogRecordCounts {
    uint64_t files = 0;
    uint64_t metadata = 0;
    uint64_t raw_metadata = 0;
    uint64_t fingerprints = 0;
    uint64_t duplicate_groups = 0;
    uint64_t recommendations = 0;
    uint64_t operations = 0;
    uint64_t errors = 0;
};

// Exports every primary record of one consistent read snapshot. Derived secondary-index DBIs
// are not exported. The store is only read. The document is written to a temporary sibling file,
// fsynced, and renamed onto `output` only after it is complete. Any stored record that cannot be
// decoded, or any value that cannot be represented in JSON, fails the export instead of being
// skipped. A stored ID counter that does not exceed the largest ID in its table (possible in
// catalogs written before the store kept allocators ahead of explicit IDs) is exported as one past
// that ID, and each such change is described in `notes_out`.
bool export_catalog_to_json(const CatalogStore& store,
                            const std::filesystem::path& output,
                            CatalogRecordCounts* counts_out = nullptr,
                            std::string* error_out = nullptr,
                            std::vector<std::string>* notes_out = nullptr);

// Builds a new catalog at `dest` from an interchange document. `dest` must not exist. The catalog
// is built in a temporary sibling directory, every record and reference is validated while
// streaming, the declared counts and ID counters are checked, and CatalogStore::check_integrity()
// must pass. Only then is the directory renamed to `dest`. Failures leave neither `dest` nor the
// temporary directory behind.
bool import_catalog_from_json(const std::filesystem::path& input,
                              const std::filesystem::path& dest,
                              CatalogRecordCounts* counts_out = nullptr,
                              std::string* error_out = nullptr);

}  // namespace filededup
