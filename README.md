# Intelligent File Deduplication & Metadata-Based File Management

Modular C++20 CLI tools for scanning, extracting metadata, detecting exact/similar duplicates, scoring, organizing, renaming, and reporting.

> **Storage migration status:** **Phase M0 is complete.** The LMDB-backed `catalog_store` now provides explicit creation, safe open-existing behavior, indexed CRUD, map growth, multi-process writer support, integrity checks, snapshots, and durable recovery-journal primitives. The normal CLI tools still communicate via JSON manifests (v1.0); **M1** migrates the scanner and metadata extractor (see `plan/Intelligent_File_Deduplication_Development_Plan.md`, Section 13).

## Prerequisites & Setup

### Ubuntu / Debian / Linux Mint

Install build tools, **LMDB** (required for `catalog_store`, `catalog init`, and the M1–M3 tool migrations), and optional media/hashing dependencies:

```bash
sudo apt update
sudo apt install -y \
  build-essential cmake pkg-config \
  liblmdb-dev lmdb-utils python3-lmdb \
  libssl-dev \
  libimage-exiftool-perl ffmpeg \
  python3-pil python3-tabulate
```

- `liblmdb-dev` — C header (`lmdb.h`) and library (`-llmdb`) for `catalog_store`
- `lmdb-utils` — CLI utilities (`mdb_stat`, `mdb_copy`, `mdb_dump`) for inspecting and backing up `.lmdb` catalogs
- `python3-lmdb` — Python bindings for upcoming `tools/display_metadata.py --db` support
- `libssl-dev` — enables hardware-accelerated OpenSSL EVP SHA-256 (falls back to pure C++ FIPS 180-4 if absent)
- `libimage-exiftool-perl` & `ffmpeg` — used by `metadata_extractor` and media similarity detection
- `python3-pil` & `python3-tabulate` — used by `tools/compute_phash.py` and `tools/display_metadata.py`

Verify LMDB is detected:

```bash
pkg-config --modversion lmdb
python3 -c "import lmdb; print(lmdb.__version__)"
```

*(Note: GoogleTest is picked up automatically if installed, e.g. `libgtest-dev`, or fetched via CMake `FetchContent` during configure.)*

## Build & Test

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

To build without tests (skips GoogleTest lookup/fetch):

```bash
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build -j
```

If LMDB is installed in a non-standard prefix, pass `-DCMAKE_PREFIX_PATH=/path/to/lmdb` (or `-DLMDB_INCLUDE_DIR=... -DLMDB_LIBRARY=...`).

### LMDB Catalog Notes

Create a catalog explicitly before using the LMDB-backed APIs or migrated tools:

```bash
./build/filededup catalog init --db filededup.lmdb
```

Initialization is idempotent and does not clear an existing valid catalog. `CatalogStore` defaults to `CatalogOpenMode::OpenExisting`: missing catalogs, missing required files, unsupported schema versions, and invalid environments fail without creating or repairing anything. Creation requires `CatalogOpenMode::CreateIfMissing` or the explicit command above.

The operation journal stores planned operations and durable intents with expected size/SHA-256 identity. Committed `intent` records can be retrieved after restart with `get_operations_requiring_recovery()` and transitioned with `update_operation_status()`; filesystem reconciliation is introduced with the organizer/renamer migration in M3.

- An LMDB catalog is a **directory** (e.g., `filededup.lmdb/`) containing `data.mdb` and `lock.mdb`.
- LMDB enforces a 511-byte key limit; `catalog_store` uses `uint64_t file_id` (`MDB_INTEGERKEY`) as the primary key and indexes arbitrary-length paths via 32-byte `SHA-256(path)` with exact-path verification.
- Inspect or safely back up a catalog using:

```bash
mdb_stat -e filededup.lmdb
mkdir -p filededup_backup.lmdb
mdb_copy -c filededup.lmdb filededup_backup.lmdb
# mdb_copy does not copy lock.mdb; initialize the snapshot's own lock file.
./build/filededup catalog init --db filededup_backup.lmdb
```

## Tools and Parameters

### 1. File Scanner (`build/filededup`)

```bash
./build/filededup [roots...] [options]
```

- `roots...` — directories to scan (default: current directory, or `roots` from `--config`)
- `--config <path>` — load scanner settings from JSON (e.g. `config/settings.json`)
- `--output <path>` — output inventory path (default: `file_inventory.json`)
- `--exclude <pattern>` — exclude files/directories matching glob (repeatable)
- `--include <pattern>` — include only files matching glob (repeatable)
- `--follow-symlinks` — follow symbolic links (default: skip)
- `--hash` — compute SHA-256 content hashes during scan
- `--threads <N>` — worker threads for hashing (default: `1`)
- `--workflow-id <id>` — override generated workflow identifier
- `--log-level <debug|info|warn|error>` — log verbosity (default: `info`)
- `--log-file <path>` — append structured logs to file

### 2. Metadata Extractor (`build/metadata_extractor`)

```bash
./build/metadata_extractor [--input file_inventory.json] [--output file_metadata.json]
```

- `--input` — input inventory (default: `file_inventory.json`)
- `--output, --out` — output metadata path (default: `file_metadata.json`)

### 3. Duplicate Detector (`build/duplicate_detector`)

```bash
./build/duplicate_detector [--inventory file_inventory.json] [--metadata file_metadata.json] [--output duplicate_groups.json] [options]
```

- `--inventory, --input` — input inventory (default: `file_inventory.json`)
- `--metadata` — metadata manifest (default: `file_metadata.json`)
- `--output` — output groups path (default: `duplicate_groups.json`)
- `--threads N`, `--exact-only`, `--no-exact`, `--no-images`, `--no-videos`, `--no-audio`
- Run `./build/duplicate_detector --help` for perceptual/audio threshold flags.

### 4. Duplicate Evaluator (`build/duplicate_evaluator`)

```bash
./build/duplicate_evaluator --groups duplicate_groups.json --inventory file_inventory.json --metadata file_metadata.json [--config config/scoring_rules.json] [--output duplicate_recommendations.json]
```

### 5. File Organizer (`build/file_organizer`)

```bash
./build/file_organizer --inventory file_inventory.json --recommendations duplicate_recommendations.json --review-root File_Review --output file_operations.json [--dry-run]
```

### 6. File Renamer (`build/file_renamer`)

```bash
./build/file_renamer --input file_inventory.json --metadata file_metadata.json [--output rename_operations.json] [--lowercase]
```

### 7. Reporter (`build/reporter`)

```bash
./build/reporter --inventory file_inventory.json --metadata file_metadata.json --groups duplicate_groups.json --recommendations duplicate_recommendations.json --operations file_operations.json --renames rename_operations.json
```

## Metadata Display

```bash
python3 tools/display_metadata.py --input file_metadata.json [--limit N]
```
