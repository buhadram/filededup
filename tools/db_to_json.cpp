#include "catalog_interchange.hpp"
#include "catalog_store.hpp"

#include <iostream>
#include <string>

namespace {

void print_usage() {
    std::cout
        << "Usage: db_to_json [--db <catalog.lmdb>] [--output <file_catalog.json>]\n"
        << "\n"
        << "Exports a consistent snapshot of an existing LMDB catalog to a versioned JSON document\n"
        << "that json_to_db --catalog can recreate. The catalog is opened read-only and is never\n"
        << "created or modified.\n"
        << "\n"
        << "Options:\n"
        << "  --db <path>              Existing LMDB catalog directory (default: filededup.lmdb)\n"
        << "  --output <path>          Interchange document to write (default: file_catalog.json)\n"
        << "  -h, --help               Show this help message\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string db_path = "filededup.lmdb";
    std::string output_path = "file_catalog.json";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--db") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --db\n"; return 2; }
            db_path = argv[++i];
        } else if (arg == "--output") {
            if (i + 1 >= argc) { std::cerr << "Missing value for --output\n"; return 2; }
            output_path = argv[++i];
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        }
    }

    filededup::CatalogConfig cfg;
    cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
    cfg.read_only = true;
    filededup::CatalogStore store;
    std::string err;
    if (!store.open(db_path, cfg, &err)) {
        std::cerr << "Failed to open LMDB catalog '" << db_path << "': " << err << "\n";
        return 1;
    }

    filededup::CatalogRecordCounts counts;
    std::vector<std::string> notes;
    if (!filededup::export_catalog_to_json(store, output_path, &counts, &err, &notes)) {
        std::cerr << "Export failed: " << err << "\n";
        return 1;
    }

    std::cout << "Exported catalog " << db_path << " -> " << output_path << "\n"
              << "  files=" << counts.files
              << " metadata=" << counts.metadata
              << " raw_metadata=" << counts.raw_metadata
              << " fingerprints=" << counts.fingerprints << "\n"
              << "  duplicate_groups=" << counts.duplicate_groups
              << " recommendations=" << counts.recommendations
              << " operations=" << counts.operations
              << " errors=" << counts.errors << "\n";
    for (const auto& note : notes) std::cout << "  note: " << note << "\n";
    return 0;
}
