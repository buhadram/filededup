# Intelligent File Deduplication & Metadata-Based File Management

Modular C++20 CLI tools for scanning, extracting metadata, detecting exact/similar duplicates, scoring, organizing, renaming, and reporting.

> **Storage migration status:** **Phases M0–M5 are complete.** All 7 C++ tools (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`) and `tools/display_metadata.py` now default to `--storage lmdb` (`--db filededup.lmdb`, opening existing catalogs only) with `--storage json` retained for legacy manifests, plus `db_to_json` and `json_to_db` (legacy imports and the `--catalog` interchange import), `filededup catalog check`, `benchmark_catalog`, CI (`.github/workflows/ci.yml`), and measured 10k/100k/1M benchmarks (`reports/m4_benchmark_report.md`).

## Table of Contents

- [Prerequisites & Setup](#prerequisites--setup)
  - [Ubuntu / Debian / Linux Mint](#ubuntu--debian--linux-mint)
- [Build & Test](#build--test)
  - [Build types (Release, Debug, …)](#build-types-release-debug-)
  - [LMDB Catalog Notes](#lmdb-catalog-notes)
- [Installation (Linux)](#installation-linux)
  - [Installed Directory Layout](#installed-directory-layout)
  - [Verify Installation](#verify-installation)
  - [Docker on Synology DS923+](#docker-on-synology-ds923)
  - [Custom Prefix & Staged Install](#custom-prefix--staged-install)
  - [Uninstall](#uninstall)
- [Step-by-Step for Beginners](#step-by-step-for-beginners)
  - [Step 1: Install and build (one time)](#step-1-install-and-build-one-time)
  - [Step 2: Create the catalog (one time)](#step-2-create-the-catalog-one-time)
  - [Step 3: Scan your folders](#step-3-scan-your-folders)
  - [Step 4: (Recommended) Extract metadata](#step-4-recommended-extract-metadata)
  - [Step 5: Find duplicates](#step-5-find-duplicates)
  - [Step 6: Look at what was found](#step-6-look-at-what-was-found)
  - [Step 7: Decide which copy to keep](#step-7-decide-which-copy-to-keep)
  - [Step 8: Move the extra copies to a review folder ⚠️](#step-8-move-the-extra-copies-to-a-review-folder-)
  - [Step 9: (Optional) Rename files by date ⚠️](#step-9-optional-rename-files-by-date-)
  - [Safety checklist](#safety-checklist)
- [Tools and Parameters](#tools-and-parameters)
  - [Which tool does what](#which-tool-does-what)
  - [Optional: live progress monitoring](#optional-live-progress-monitoring)
  - [Optional short name: filescanner](#optional-short-name-filescanner)
  - [1. File Scanner (build/filededup)](#1-file-scanner-buildfilededup)
    - [Include and exclude patterns](#include-and-exclude-patterns)
  - [2. Metadata Extractor (build/metadata_extractor)](#2-metadata-extractor-buildmetadata_extractor)
  - [JSON-to-LMDB Import Utility (build/json_to_db)](#json-to-lmdb-import-utility-buildjson_to_db)
  - [Catalog Interchange (build/db_to_json, build/json_to_db --catalog)](#catalog-interchange-builddb_to_json-buildjson_to_db---catalog)
  - [Benchmark Harness (build/benchmark_catalog)](#benchmark-harness-buildbenchmark_catalog)
  - [3. Duplicate Detector (build/duplicate_detector)](#3-duplicate-detector-buildduplicate_detector)
  - [4. Duplicate Evaluator (build/duplicate_evaluator)](#4-duplicate-evaluator-buildduplicate_evaluator)
  - [5. File Organizer (build/file_organizer)](#5-file-organizer-buildfile_organizer)
  - [6. File Renamer (build/file_renamer)](#6-file-renamer-buildfile_renamer)
  - [7. Reporter (build/reporter)](#7-reporter-buildreporter)
  - [Listing duplicate groups (tools/list_duplicates.py)](#listing-duplicate-groups-toolslist_duplicatespy)
    - [Listing zero-size files (for deletion with rm)](#listing-zero-size-files-for-deletion-with-rm)
- [Log formatting (`tools/jsonlogfmt`)](#log-formatting-toolsjsonlogfmt)
- [Metadata Display](#metadata-display)
- [Live Progress Monitor](#live-progress-monitor)
  - [Start the server and scanner](#start-the-server-and-scanner)
  - [Monitor duplicate detection](#monitor-duplicate-detection)
  - [Access the monitor](#access-the-monitor)
  - [API response](#api-response)
  - [Server options and remote access](#server-options-and-remote-access)
  - [Known limitations](#known-limitations)


## Prerequisites & Setup

### Ubuntu / Debian / Linux Mint

Install build tools, **LMDB** (required for `catalog_store`, `catalog init`, and the M1–M3 tool migrations), and optional media/hashing dependencies:

```bash
sudo apt update
sudo apt install -y \
  build-essential cmake pkg-config \
  liblmdb-dev lmdb-utils python3-lmdb \
  nlohmann-json3-dev \
  libssl-dev \
  libimage-exiftool-perl ffmpeg \
  python3-pil python3-tabulate
```

- `liblmdb-dev` — C header (`lmdb.h`) and library (`-llmdb`) for `catalog_store`
- `nlohmann-json3-dev` — the **nlohmann/json** library (external, installed by the user) used for all JSON parsing/serialization; `find_package(nlohmann_json)` is required at configure time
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

nlohmann/json is a **required** dependency: install it before configuring
(Debian/Ubuntu: `sudo apt install nlohmann-json3-dev`; see
[Prerequisites & Setup](#prerequisites--setup)). Configure fails with a clear
`find_package(nlohmann_json)` error if it is missing.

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

### Build types (Release, Debug, …)

The build type selects the compiler flags. Pass it at **configure** time (with `cmake -S . -B ...`), not at `make`/build time:

| `-DCMAKE_BUILD_TYPE=` | Flags | Use it for |
| --- | --- | --- |
| `Release` (default when unset) | `-O3 -DNDEBUG` | Normal use, benchmarks, installs — fastest binaries |
| `RelWithDebInfo` | `-O2 -g -DNDEBUG` | Optimized binaries that still have debug symbols |
| `Debug` | `-g` | Debuggers (`gdb`, `lldb`), sanitizers; slowest |
| `MinSizeRel` | `-Os -DNDEBUG` | Smallest binaries (limited disk/embedded targets) |

Release is the default: if you configure without `-DCMAKE_BUILD_TYPE`, CMake prints `CMAKE_BUILD_TYPE not set, defaulting to Release` and builds `-O3`. Multi-config generators (Visual Studio, Xcode) have no configure-time build type; pick the config when building, e.g. `cmake --build build --config Debug`.

```bash
# Release (also the default)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# Debug (debug symbols, no optimization)
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug -j
ctest --test-dir build-debug --output-on-failure
```

#### CMake presets

With CMake ≥ 3.21, [CMakePresets.json](CMakePresets.json) provides one-word aliases for the four build types (`release` uses `./build`, the others create `build-debug/`, `build-relwithdebinfo/`, `build-minsizerel/`):

```bash
cmake --list-presets            # show configure/build/test presets
cmake --preset release          # configure (same as cmake -S . -B build -DCMAKE_BUILD_TYPE=Release)
cmake --build --preset release  # build
ctest --preset release          # test (outputOnFailure on)

cmake --preset debug            # configure into ./build-debug
cmake --build --preset debug
ctest --preset debug
```

A local, uncommitted `CMakeUserPresets.json` (gitignored) can add personal presets that inherit from these.

Notes:

- The build type is cached: re-running `cmake -S . -B build` later without `-DCMAKE_BUILD_TYPE` keeps the previously chosen value, so switching requires passing it again (or editing `build/CMakeCache.txt`).
- Changing the build type in an existing build directory makes CMake recompile everything with the new flags.
- Use a separate build directory per configuration (as above with `build-debug`) to avoid full rebuilds when switching back and forth.
- `ctest --test-dir <dir>` and `cmake --install <dir>` target the directory you pass, so `cmake --build build-debug` pairs with `ctest --test-dir build-debug`.
- Sanitizer builds are not preconfigured; add the flags yourself, e.g. `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"`.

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

## Installation (Linux)

The project uses CMake `GNUInstallDirs` to install into standard Linux directories under `/usr/local` by default (`CMAKE_INSTALL_PREFIX=/usr/local`):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build
```

*(Internal static libraries, test executables, and fetched dependencies such as GoogleTest are not installed.)*

### Installed Directory Layout

| Path | Contents |
| --- | --- |
| `/usr/local/bin/` | All CLI tools: `filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`, `json_to_db`, `db_to_json`, `benchmark_catalog`, `display_metadata.py`, `list_duplicates.py`, `progress_server.py`, and `jsonlogfmt` |
| `/usr/local/etc/filededup/` | Default configuration files: `settings.json`, `scoring_rules.json`, `file_types.json` |
| `/usr/local/share/filededup/schemas/` | JSON Schema definitions: `inventory.schema.json`, `duplicates.schema.json`, `catalog.schema.json` |
| `/usr/local/share/man/man{1,5,7}/` | Manual pages for every tool (`man <tool>`), config formats (`filededup-settings(5)`, `filededup-scoring-rules(5)`), and the toolkit overview (`filededup(7)`) |

### Verify Installation

After installing, run the tools directly by name from any directory without `./build/`:

```bash
which filededup
filededup --help
display_metadata.py --help
man filededup
man duplicate_evaluator
man 5 filededup-settings
man 7 filededup
```

`cmake --install build` (or `make -C build install`) also installs the manual pages to `${CMAKE_INSTALL_MANDIR}` (default `/usr/local/share/man`), so `man <tool>` works immediately after installing; run `sudo mandb -q` once if you want `man -k filededup` (`apropos`) to list them too. Preview a page straight from the source tree with `man -l man/man1/<tool>.1`.

When run outside the repository without `--config`, `duplicate_evaluator` automatically falls back to `<installation root>/etc/filededup/scoring_rules.json` (default `/usr/local/etc/filededup/scoring_rules.json`) if `./config/scoring_rules.json` does not exist (and then to built-in defaults if neither is present). Like the scanner, the installed candidate is resolved relative to the executable location, so `cmake --install --prefix` overrides are honored.

With no `--config`, `filededup` (the scanner) loads `${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`), and finally built-in defaults if neither file exists. The installed candidate is resolved relative to the executable location, so installs relocated with `cmake --install <dir> --prefix <prefix>` are honored. A candidate file that exists but is malformed or contains invalid patterns is an error (exit `2`); the scanner does not skip it in favor of the next candidate. Include/exclude rules, including `@eaDir`, are edited in that `settings.json` file; pattern and `@eaDir` rules are not CLI flags. The default settings enable SHA-256 hashing (`"compute_hash": true`, skip with `--no-hash`) and auto worker threads (`"threads": 0`, resolved to `max(1, CPU threads - 1)`; `--threads <N>` requires `N >= 1`).

### Docker on Synology DS923+

Docker/Container Manager deployment files are isolated in [`deployment/`](deployment/). The package includes an AMD64 multi-stage image, read-only and mutation-gated Compose services, LMDB backup tooling, and an automated container smoke test.

See the [Synology DS923+ Docker guide](deployment/Synology_DS923Plus_Docker.md) for installation, configuration, scheduling, backup, and safe organizer/renamer operation.

```bash
docker build --platform linux/amd64 --build-arg BUILD_JOBS=2 \
  -f deployment/Dockerfile -t filededup:local-test .
deployment/container_smoke.sh filededup:local-test
```

### Custom Prefix & Staged Install

To install into a user-local directory without `sudo` (ensure `$HOME/.local/bin` is on your `PATH`):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build -j
cmake --install build
```

To stage files into a packaging root without modifying `/usr/local`:

```bash
DESTDIR=/path/to/stage cmake --install build
```

### Uninstall

CMake writes the list of installed files to `build/install_manifest.txt`:

```bash
sudo xargs rm -f < build/install_manifest.txt
sudo rmdir /usr/local/etc/filededup /usr/local/share/filededup/schemas /usr/local/share/filededup 2>/dev/null || true
```

## Step-by-Step for Beginners

New to this project? This is the short version: follow the steps in order, and you will go from an empty folder to a cleaned-up photo/file collection. Each step links to the detailed section for its options and edge cases.

Conventions used below:

- Commands run **from the project root** (the folder containing `CMakeLists.txt`) and use `./build/<tool>`. If you [installed the tools](#installation-linux) instead, drop the `./build/` prefix and run `<tool>` directly.
- `--db filededup.lmdb` is the default catalog path every tool shares, so you can omit it — the steps show it explicitly so it is clear which catalog you are using.
- Keep the catalog (`filededup.lmdb`) on a **local disk**, never on the network share you are scanning.

### Step 1: Install and build (one time)

Install the prerequisites, then build the tools:

```bash
sudo apt install -y build-essential cmake pkg-config liblmdb-dev lmdb-utils \
  python3-lmdb nlohmann-json3-dev libssl-dev libimage-exiftool-perl ffmpeg \
  python3-pil python3-tabulate
cmake -S . -B build
cmake --build build -j
```

This builds an optimized **Release** binary by default (`-O3`); see [Build types (Release, Debug, …)](#build-types-release-debug-) to build Debug or another configuration instead.

Details: [Prerequisites & Setup](#prerequisites--setup) · [Build & Test](#build--test)

### Step 2: Create the catalog (one time)

The catalog is the database all tools share. Create it once; re-running this later is safe and will not erase anything:

```bash
./build/filededup catalog init --db filededup.lmdb
```

Details: [LMDB Catalog Notes](#lmdb-catalog-notes)

### Step 3: Scan your folders

Point the scanner at the folder(s) you want to check. It only records files — it never changes them — and re-running it later picks up only what changed:

```bash
./build/filededup /path/to/your/photos --db filededup.lmdb
```

Details: [1. File Scanner](#1-file-scanner-buildfilededup)

> **Tip — watch long scans live:** start `python3 tools/progress_server.py --progress-file /tmp/scan-progress.json` in one terminal, add the *same* `--progress-file /tmp/scan-progress.json` to the scanner command, and open <http://127.0.0.1:8080/>. See [Live Progress Monitor](#live-progress-monitor).

### Step 4: (Recommended) Extract metadata

For photos and videos, extract EXIF/video details (dates, dimensions, camera). This improves keep/remove decisions later and enables rename-by-date. Builds full SHA-256 hashes too, so duplicate detection afterwards is faster:

```bash
./build/metadata_extractor --db filededup.lmdb
```

Details: [2. Metadata Extractor](#2-metadata-extractor-buildmetadata_extractor)

### Step 5: Find duplicates

First pass — exact copies only (identical bytes), which is the safe place to start:

```bash
./build/duplicate_detector --db filededup.lmdb --exact-only
```

Omit `--exact-only` to also look for *similar* images/videos/audio. Like the scanner, this changes nothing on disk. Modern runs can take a few minutes on large collections; the [progress dashboard tip](#step-3-scan-your-folders) above works here too (use its own `--progress-file` and port).

Details: [3. Duplicate Detector](#3-duplicate-detector-buildduplicate_detector)

### Step 6: Look at what was found

Two views: a summary count, then the actual groups with every copy listed:

```bash
./build/reporter --db filededup.lmdb
python3 tools/list_duplicates.py --db filededup.lmdb
```

`reporter` only prints totals (e.g. “Exact duplicate groups: 2255”); `list_duplicates.py` writes `duplicates.txt` with one header per group and every member path under it — this is what you review before touching anything.

Details: [7. Reporter](#7-reporter-buildreporter) · [Listing duplicate groups](#listing-duplicate-groups-toolslist_duplicatespy)

### Step 7: Decide which copy to keep

The evaluator scores each copy (age, resolution, path, …) and recommends one to keep per group. It still changes nothing:

```bash
./build/duplicate_evaluator --db filededup.lmdb --config config/scoring_rules.json
```

Details: [4. Duplicate Evaluator](#4-duplicate-evaluator-buildduplicate_evaluator)

### Step 8: Move the extra copies to a review folder ⚠️

This is the first step that **moves your files** — but to a `File_Review` folder, never a deletion. Always preview with `--dry-run` first and check the output:

```bash
# Preview only: shows what would move, moves nothing
./build/file_organizer --db filededup.lmdb --dry-run

# Happy with the preview? Run it for real
./build/file_organizer --db filededup.lmdb --review-root File_Review
```

Inspect `File_Review` yourself before deleting anything in it. If you see surprises (for example many copies under a Synology `#recycle` folder), stop and reconsider the scan roots or excludes in [Step 3](#step-3-scan-your-folders).

Details: [5. File Organizer](#5-file-organizer-buildfile_organizer)

### Step 9: (Optional) Rename files by date ⚠️

Rename the kept files to a sortable `YYYY-MM-DD_HH-MM-SS_<original name>` scheme based on their embedded date. Same rule as Step 8: preview first:

```bash
./build/file_renamer --db filededup.lmdb --dry-run
./build/file_renamer --db filededup.lmdb
```

Photos/videos missing an embedded capture date can get one backfilled from their filename with `--fill-date-from-filename` (e.g. `IMG_20261227_203801000.jpg` → `2026-12-27 20:38:01`); add `--no-rename` to only backfill dates without renaming. This writes into the files' embedded metadata, so run it after deduplication (Step 7–8) or re-run detection afterwards.

Details: [6. File Renamer](#6-file-renamer-buildfile_renamer)

### Safety checklist

- **Steps 1–7 are safe:** they only read files and write to the catalog/reports. Steps 8–9 are the only ones that move/rename files — always `--dry-run` first, and always review `duplicates.txt` before them.
- Nothing is ever deleted for you: the organizer only *moves* copies to `File_Review`.
- Re-running the scan, detector, reporter, or evaluator is harmless; results are refreshed, not duplicated.
- `catalog check` verifies catalog integrity at any time: `./build/filededup catalog check --db filededup.lmdb`
- Unsure about a move/rename? Stop, and re-check `duplicates.txt` plus the [File Organizer](#5-file-organizer-buildfile_organizer) / [File Renamer](#6-file-renamer-buildfile_renamer) sections before re-running anything.

That is the whole workflow. For every flag and edge case, follow the section links above — especially the [File Scanner](#1-file-scanner-buildfilededup) network-filesystem notes if your photos live on a NAS.

## Tools and Parameters

Commands below use `./build/<tool>` for running directly from the build tree. After installing to `/usr/local/bin`, invoke `<tool>` directly (and run `display_metadata.py` directly instead of `python3 tools/display_metadata.py`).

### Which tool does what

`filededup` is the name of the whole project, not only the scanner. The scanner is the first step, and the other tools run after it. Follow the steps in order:

| Step | Tool | What it does | Changes files? |
| --- | --- | --- | --- |
| 1 | `filededup catalog init` | Creates the empty catalog database (one time) | No |
| 2 | `filededup` (the scanner) | Walks your folders and records every file | No |
| 3 | `duplicate_detector` | Finds files with identical or very similar content | No |
| 4 | `reporter` | Prints a summary of what was found | No |
| 5 | `duplicate_evaluator` | Decides which copy of each duplicate to keep | No |
| 6 | `file_organizer` | Moves duplicates to a review folder | **Yes** (use `--dry-run` first) |
| 7 | `file_renamer` | Renames files by date | **Yes** (use `--dry-run` first) |

Steps 1–4 are safe to run at any time. Steps 6 and 7 are the only tools that change files, so run them only after reviewing the reports.

### Optional: live progress monitoring

The scanner and `duplicate_detector` can show live progress in a web dashboard while they run. The dashboard is a separate program that you start yourself, and a tool only writes progress if you pass `--progress-file` when you launch it — the flag cannot be added to a run that has already started.

```bash
# Terminal 1: start the dashboard first (http://127.0.0.1:8080/)
python3 tools/progress_server.py \
  --progress-file /tmp/filededup-progress.json

# Terminal 2: run the tool with the SAME progress-file path
./build/filededup /path/to/scan --db filededup.lmdb \
  --progress-file /tmp/filededup-progress.json
```

Use the same path in both commands: the server only watches that file. Until the tool creates it, the dashboard shows an `idle` status. To monitor `duplicate_detector`, give it its own progress file and port with a second server — see [Monitor duplicate detection](#monitor-duplicate-detection).

### Optional short name: `filescanner`

The scanner's real name is `filededup`, but you can also use the shorter name `filescanner` for it. This is an alias: both names run the same program. Create it once after building or installing:

```bash
# From the build tree
ln -s filededup build/filescanner

# After installing to /usr/local/bin
sudo ln -s /usr/local/bin/filededup /usr/local/bin/filescanner
```

Then `./build/filescanner /mnt/synonas/photo --db filededup.lmdb` works the same as `./build/filededup ...`. The documentation uses `filededup` throughout, because the catalog commands (`filededup catalog init` and `filededup catalog check`) are also part of this program.

### 1. File Scanner (`build/filededup`)

```bash
./build/filededup catalog init [--db filededup.lmdb]
./build/filededup catalog check [--db filededup.lmdb] [--json]
./build/filededup [roots...] [options]
```

- `roots...` — directories to scan (default: current directory, or `roots` from `--config`)
- `--storage <lmdb|json>` — storage backend (default: `lmdb`; opens existing catalog only)
- `--db <path>` — existing LMDB catalog path (default: `filededup.lmdb`)
- `--batch-size <N>` — LMDB write batch size (default: `1000`)
- `--config <path>` — optional scanner settings JSON. With no `--config`, lookup order is `${HOME}/.config/filededup/settings.json`, then `/usr/local/etc/filededup/settings.json` (`<installation root>/etc/filededup/settings.json`), then built-in defaults if neither file exists (built-in default `exclude_patterns`: `.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`)
- `--output <path>` — output inventory path for `--storage json` (default: `file_inventory.json`)
- `--progress-file <path>` — atomically write live scan progress JSON for monitoring (also configurable as `"progress_file"` in `--config`)
- `--follow-symlinks` — follow symbolic links (default: skip)
- `--network-fs <auto|on|off>` — network filesystem handling mode (default: `auto`; detects CIFS/SMB/NFS via `statfs(2)`)
- `--stat-sync <default|dont-sync|force-sync>` — `statx(2)` attribute-cache synchronization mode (default: `default`)
- `--io-retries <N>` — bounded retries for transient `ESTALE`/network errors (default: `3`)
- `--io-retry-delay-ms <N>` — initial backoff delay between retries (default: `100`)
- `--no-hash` — skip SHA-256 content hashing during scan (hashing is on by default; set `"compute_hash": false` in `settings.json` to disable it persistently)
- `--track-missing` — opt-in deletion tracking (LMDB only, default off; also `"track_missing": true` in `settings.json`): after a fully completed scan, cataloged files under the scanned roots that were not seen (unchanged/updated/moved) are marked `missing`, and the summary reports `missing=N`
- `--threads <N>` — local-file hashing workers (`N >= 1`; default: auto = `max(1, CPU threads - 1)`, configured with `"threads": 0` in `settings.json`); network files always use one worker
- `--workflow-id <id>` — override generated workflow identifier
- `--log-level <debug|info|warn|error>` — log verbosity (default: `info`; `debug` additionally logs every directory entered and file scanned/hashed, and info level logs a progress line every 10,000 files)
- Logs are written to stderr as one JSON object per line by default; capture them with shell redirection or `tee` to save/share (there is no `--log-file` option)

In LMDB mode, scans perform incremental `(device_id, inode, size_bytes, mtime_ns)` diffing to skip unchanged files, reset modified files to `pending`, and update moved/renamed paths while preserving `file_id`.

With `--track-missing` (LMDB only, off by default), a completed scan additionally marks cataloged files that were absent from the scanned roots as `missing` — list them with `reporter --list-files --missing`. The pass is skipped entirely when any scan root fails to open or aborts on mount/network errors (an unreachable NAS share is never mistaken for mass deletion), and only paths under the roots actually scanned are eligible. Moves/renames are detected separately and never counted as missing; a missing file that reappears is marked `active` again automatically.

SHA-256 hashing is enabled by default (`"compute_hash": true` in `settings.json`); use `--no-hash` for a metadata-only run. Local hashing workers default to auto (one CPU thread left for the OS): `"threads": 0` resolves to `max(1, CPU threads - 1)`, and `--threads <N>` requires `N >= 1`.

On CIFS/SMB or NFS mounts, `device_id`/inode values are remount-volatile and CIFS mounts without `serverino` synthesize ephemeral inodes. In network filesystem mode the scanner matches unchanged files by `(path, size_bytes, mtime_ns)`, disables cross-remount `(device_id, inode)` rename heuristics, retries transient `ESTALE`/network errors with bounded backoff, and aborts a root cleanly on repeated mount-outage errors instead of hanging or falsely treating files as deleted. Network files use 4 MiB hash read buffers and one hashing worker. In mixed local/network scans, local files retain the resolved local worker count and the local/network groups run separately. Keep the LMDB catalog on local storage (never on the network share).

#### Include and exclude patterns

Include/exclude rules live in `settings.json`. A minimal copy-paste fragment:

```json
{
  "roots": ["."],
  "exclude_patterns": [".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"],
  "include_patterns": []
}
```

- Patterns are JSON strings. Globs are the default (`*` matches zero or more characters, `?` matches one character), case-sensitive, and must match the whole filename or the whole `/`-separated relative path.
- `@eaDir` in `exclude_patterns` is what skips Synology metadata directories. Removing it from the array scans them. `"ignore_eadir"` is no longer read; `@eaDir` is excluded only when it appears in `exclude_patterns` (and a warning is logged if the obsolete key is present).
- `"cache"` prunes a directory named `cache`. `"cache/*"` does not prune that directory; it only matches entries below it.
- Prefixes are case-sensitive and recognized only at the start of a pattern:
  - `glob:` — explicit glob, e.g. `"glob:re:notes*.txt"` (needed when a literal glob starts with a prefix)
  - `re:` or `regex:` — case-sensitive ECMAScript regex search (`std::regex_search`), e.g. `"re:^IMG_\\d{4}\\.JPG$"` or `"regex:(^|/)#recycle(/|$)"`
  - `ire:` or `iregex:` — case-insensitive regex search, e.g. `"ire:\\.(jpe?g|heic|raw)$"` or `"iregex:^thumbs\\.db$"`
- JSON escaping: a regex backslash is `\\` in the file, for example `"ire:\\.(jpe?g|heic)$"`.
- An exclude match on a directory prunes that subtree. Include patterns apply only to files; an empty `include_patterns` array means all non-excluded files.
- For a one-off rule set, copy `settings.json`, edit it, and pass `--config /path/to/copy.json`; flags cannot add a pattern for a single run.
- `sudo cmake --install` overwrites `/usr/local/etc/filededup/settings.json`; merge system-wide edits back after installing. Per-user overrides belong in `${HOME}/.config/filededup/settings.json` (loaded first and unaffected by install) or in a separate file passed with `--config`.

### 2. Metadata Extractor (`build/metadata_extractor`)

```bash
./build/metadata_extractor [options]
```

- `--storage <lmdb|json>` — storage backend (default: `lmdb`; opens existing catalog only)
- `--db <path>` — existing LMDB catalog path (default: `filededup.lmdb`)
- `--input <path>` — input inventory for `--storage json` (default: `file_inventory.json`)
- `--output, --out <path>` — output metadata path for `--storage json` (default: `file_metadata.json`)
- `--batch-size <N>` — files per chunked ExifTool/extraction batch (default: `500`)
- `--threads <N>` — worker threads for hashing and `ffprobe` (default: `1`)
- `--max-batches <N>` — stop after N batches for resumable runs (`0` = unlimited)
- `--store-raw-metadata` — store raw ExifTool/`ffprobe` JSON in LMDB `metadata_raw` (off by default)
- `--no-geo-timezone` — do not resolve timezones from GPS/geolocation metadata (coordinates are still recorded)
- `--log-level <debug|info|warn|error>`

Full SHA-256 hashing is mandatory for every completed metadata record (there is no `--no-hash` flag); hash failures are recorded explicitly as errors and never marked `done`.

### JSON-to-LMDB Import Utility (`build/json_to_db`)

```bash
./build/json_to_db --db filededup.lmdb [--inventory file_inventory.json] [--metadata file_metadata.json] [--create] [--store-raw-metadata] [--batch-size N]
./build/json_to_db --catalog file_catalog.json --db restored.lmdb --create
```

### Catalog Interchange (`build/db_to_json`, `build/json_to_db --catalog`)

```bash
./build/db_to_json --db filededup.lmdb --output file_catalog.json
./build/json_to_db --catalog file_catalog.json --db restored.lmdb --create
./build/filededup catalog check --db restored.lmdb
```

- `db_to_json` exports an existing catalog (`--db`, default `filededup.lmdb`) from one consistent read snapshot. It never creates or modifies the source. Output goes to a temporary file that is renamed to `--output` (default `file_catalog.json`) only after the export succeeds. Record counts by type are printed.
- `json_to_db --catalog` is the lossless import. It requires `--create` and a destination that does not already exist, and it cannot be combined with `--inventory`, `--metadata`, or `--store-raw-metadata`. The catalog is built in a temporary directory through `CatalogStore`, which maintains the secondary indexes. The import then runs the same integrity check as `filededup catalog check` and publishes the destination only on success. A failed import leaves neither the destination nor the temporary directory.
- Legacy `json_to_db --inventory/--metadata` imports are unchanged and are not lossless round trips.
- The format is specified in [schemas/catalog.schema.json](schemas/catalog.schema.json). The document records `schema_version` (currently `1.0`), the source `catalog_schema_version`, `exported_at`, the tool version, ID counters, catalog metadata, and per-type record counts. It contains primary records only; secondary indexes are rebuilt on import. Records are written in primary-key order, so exporting an unchanged catalog twice differs only in `exported_at`. 64-bit IDs and nanosecond timestamps are decimal strings, SHA-256 values are lowercase hex, and binary payloads are Base64 with explicit codec and compression fields.
- Import rejects unsupported schema or catalog versions, malformed or truncated JSON, duplicate primary IDs, references to missing files, invalid field values, out-of-order sections, count mismatches, and counters that do not exceed the largest ID in their table. Export never writes such a counter: when a stored counter is behind (catalogs written before explicit IDs advanced the allocators, such as those from older `duplicate_detector` runs), it is exported as one past the largest ID and `db_to_json` prints a note. Text must be valid UTF-8; export fails on anything else rather than writing lossy output.

### Benchmark Harness (`build/benchmark_catalog`)

```bash
./build/benchmark_catalog \
  --sizes 10000,100000,1000000 \
  --lookups 10000 \
  --json-max-rows 100000 \
  --detector-max-rows 100000 \
  --heap-iterations 3 \
  --markdown reports/m4_benchmark_report.md
```

The harness records CPU, memory, kernel, compiler/build type, LMDB version, block-device model/class, filesystem, and mount options in the report. It verifies catalog integrity and LMDB/JSON lookup parity on the same deterministic records, measures cold/warm wall time plus disk and isolated peak RSS, and runs cached image-detector scaling checks through 100k rows. Repeated warm workloads check `VmData` and glibc allocated-heap growth; parity, detector integrity/repeatability, or heap-budget failures make the command exit nonzero. `--detector-max-rows 0` disables the detector phase, while `--json-max-rows` caps the intentionally DOM-based JSON baseline.

See [reports/m4_benchmark_report.md](reports/m4_benchmark_report.md) for measured Release-build results on documented ext4 SSD storage. Cold measurements use `posix_fadvise(POSIX_FADV_DONTNEED)` and are best-effort rather than rebooted-system cache measurements. CI configuration lives in [.github/workflows/ci.yml](.github/workflows/ci.yml).

### 3. Duplicate Detector (`build/duplicate_detector`)

```bash
./build/duplicate_detector [options]
```

- `--storage <lmdb|json>` — storage backend (default: `lmdb`; opens existing catalog only)
- `--db <path>` — existing LMDB catalog path (default: `filededup.lmdb`)
- `--inventory, --input` — input inventory for `--storage json` (default: `file_inventory.json`)
- `--metadata` — metadata manifest for `--storage json` (default: `file_metadata.json`)
- `--output` — output groups path for `--storage json` (default: `duplicate_groups.json`)
- `--progress-file <path>` — atomically write live detection status and final results JSON for monitoring; pass this flag at launch and start the dashboard yourself (see [Live Progress Monitor](#live-progress-monitor))
- `--threads N`, `--exact-only`, `--no-exact`, `--no-images`, `--no-videos`, `--no-audio`
- Run `./build/duplicate_detector --help` for perceptual/audio threshold flags.

In LMDB mode, duplicate detection uses `by_size` buckets, cached partial/full SHA-256 digests, 4×16-bit Multi-Index Hashing for images, `by_duration` range-window matching for video/audio, and persisted `fingerprints`, replacing `dup_groups` atomically on each run.

### 4. Duplicate Evaluator (`build/duplicate_evaluator`)

```bash
./build/duplicate_evaluator [--storage lmdb|json] [--db filededup.lmdb] [--config config/scoring_rules.json] [--groups duplicate_groups.json] [--inventory file_inventory.json] [--metadata file_metadata.json] [--output duplicate_recommendations.json]
```

### 5. File Organizer (`build/file_organizer`)

```bash
./build/file_organizer [--storage lmdb|json] [--db filededup.lmdb] [--review-root File_Review] [--dry-run] [--inventory file_inventory.json] [--recommendations duplicate_recommendations.json] [--output file_operations.json] [--log-level debug|info|warn|error]
```

In LMDB mode, `file_organizer` reconciles pending durable `intent` operations on startup, verifies source/destination identity, refuses occupied conflicting destinations, and atomically updates catalog paths and operation status. Like the other tools, it accepts `--log-level` (default `info`) and logs JSON lines to stderr (component `organizer`); failed moves are logged as errors and per-file planned/moved operations at `debug` level.

### 6. File Renamer (`build/file_renamer`)

```bash
./build/file_renamer [--storage lmdb|json] [--db filededup.lmdb] [--date-source embedded|filesystem-created|filesystem-modified] [--lowercase] [--dry-run] [--suggestions rename_suggestions.json] [--input file_inventory.json] [--metadata file_metadata.json] [--output rename_operations.json] [--fill-date-from-filename] [--no-rename] [--progress-file <path>] [--log-level debug|info|warn|error]
```

Renamed filenames always place the formatted timestamp first (`YYYY-MM-DD_HH-MM-SS`, plus `-FF` 2-digit subseconds when present in a matching filename timestamp), followed by any non-date tokens in their original order. Timestamps always use a 24-hour clock with zero-padded components, and are validated as real calendar dates/times (month lengths and leap years included; hour 0–23, minute/second 0–59) plus any detected timezone offset (−12:00…+14:00) — invalid values are treated as "no usable date" (suggestion entry) instead of being written into a filename. When the metadata carries a detected UTC offset — an explicit embedded offset, or one derived offline from GPS/geolocation metadata via IANA `tzdata` (see `filededup` development plan §3.2) — a suffix is appended after the seconds: `_P7` for `+07:00`, `_N5-30` for `-05:30`, `_P0` for `Z`/`+00:00` (e.g. `2026-12-13 23:25:59 +7` → `2026-12-13_23-25-59_P7_...`); no suffix is added when no offset was detected; pass `--no-geo-timezone` to disable geolocation-derived suffixes. Only **full** timestamps (year, month, day, hour, minute, second — e.g. `YYYYMMDD_HHMMSS`, `YYYY-MM-DD_HH-MM-SS`, `YYYYMMDDHHMMSS`) are recognized as filename timestamps; partial numbers such as 4-digit tokens (`IMG_2024_ISO.JPG`, where `2024` may be a camera sequence number) or date-only tokens never count as timestamps:

- **Filename contains a full timestamp token:** the timestamp moves to the front in `YYYY-MM-DD_HH-MM-SS[-FF]` form and remaining prefix/suffix parts follow in order — e.g. `ABC_20261227_203801000_iOS.jpg` → `2026-12-27_20-38-01-00_ABC_iOS.jpg` (or `2026-12-27_20-38-01-00_abc_ios.jpg` with `--lowercase`). If embedded capture metadata exists, its date wins and replaces the filename timestamp while preserving the non-date tokens (`ABC_iOS`). When `--date-source embedded` is active and embedded capture metadata is missing, a full filename timestamp is used automatically for renaming (without modifying file metadata unless `--fill-date-from-filename` is passed).
- **No full timestamp in filename (including partial numbers like `IMG_2024_ISO.JPG`):** if embedded/selected date metadata exists, `<date>_<original-name>` is produced (e.g. `IMG_2024_ISO.JPG` with capture date `2025-11-30 12:30:00` → `2025-11-30_12-30-00_IMG_2024_ISO.JPG`, or `..._img_2024_iso.jpg` with `--lowercase`). If no date metadata exists either, the file is **not** renamed and is recorded in `rename_suggestions.json`.
- **Idempotency:** files already in the target format are skipped on re-runs (re-running with `--lowercase` converts case in place without double-prefixing).

`--fill-date-from-filename` (off by default) additionally backfills missing capture dates into **image and video** files whose filename embeds a timestamp. For each such file with an empty `date_time_original`, it writes the inferred date into the file's embedded metadata via `exiftool` (sibling temp copy + verification + atomic replace; RAW and read-only containers are skipped) and updates the catalog metadata plus size/SHA-256 atomically, then renames as above. Existing dates — in the catalog or on disk — are never overwritten. `--no-rename` restricts a run to the backfill (no file renames); it requires `--fill-date-from-filename`. `--dry-run` previews both without touching files or running `exiftool`. Because the backfill changes file bytes and SHA-256, run `duplicate_detector`/`file_organizer` before `--fill-date-from-filename` (or re-run detection afterwards).

### 7. Reporter (`build/reporter`)

```bash
./build/reporter [--storage lmdb|json] [--db filededup.lmdb] [--inventory ...] [--metadata ...] [--groups ...] [--recommendations ...] [--operations ...] [--renames ...]
./build/reporter --list-files [--db filededup.lmdb] [--format table|csv] [--missing]
```

`--list-files` replaces the summary with one row per catalog file, in `file_id` order: `file_id`, the full path, `created`, and the first 12 hex characters of the SHA-256 (blank when the file has no full hash). The default is an aligned table; `--format csv` writes CSV with a header row. It requires LMDB storage (the default). `created` is the file's birth time when the filesystem records it (`has_birth_time`); otherwise it is the inode change time. Add `--missing` to list only files marked `missing` by `filededup --track-missing`.

### Listing duplicate groups (`tools/list_duplicates.py`)

`reporter` prints only counts, so use `list_duplicates.py` to see the actual duplicate groups. It exports the catalog with `db_to_json` and joins each group's member IDs to file paths. With no arguments it uses the defaults (`--db filededup.lmdb`, `--catalog file_catalog.json`, `--output duplicates.txt`):

```bash
# From the directory containing filededup.lmdb
python3 tools/list_duplicates.py
```

Override any path as needed; `--type` (repeatable) filters by detection type and `--limit N` stops after N groups. `db_to_json` is found on `PATH` when installed, otherwise in `build/db_to_json`; pass `--db-to-json <path>` to override. The catalog is opened read-only and is never modified.

#### Listing zero-size files (for deletion with `rm`)

With `--zero-size`, the script instead writes `zero_size.txt` (or the `--output` path): every catalogued file whose size is zero, **one absolute path per line** with no headers or indentation — a format shaped to be fed directly to `rm`:

```bash
# From the directory containing filededup.lmdb
python3 tools/list_duplicates.py --zero-size
wc -l zero_size.txt && head zero_size.txt   # always preview the list first
```

Then delete them interactively, one confirmation per file:

```bash
xargs -d '\n' -r -a zero_size.txt rm -i --
```

`-d '\n'` keeps paths containing spaces intact, `-r` skips running `rm` entirely when the list is empty, `-i` prompts before every deletion, and `--` stops option parsing. Notes:

- The list reflects the catalog at export time. If files were created, filled, moved, or deleted since the last scan, re-scan first (`./build/filededup …`) so the list is current; `rm` reports already-missing paths harmlessly.
- Paths containing a newline or carriage return cannot be represented in this one-per-line format and are omitted (the script warns with a count on stderr).
- Never feed `duplicates.txt` to `rm` — its group headers and indentation are for reading, not deletion. The script itself never deletes anything.

## Log formatting (`tools/jsonlogfmt`)

Every tool writes its logs to stderr as one compact JSON object per line (JSON Lines). To view those logs as readable, bracketed plain text, pipe them through `jsonlogfmt`:

```bash
./build/filededup /path/to/photos --db filededup.lmdb 2>&1 | tee /tmp/dedup_folder.log | jsonlogfmt
```

or format a saved log file:

```bash
jsonlogfmt /tmp/dedup_folder.log
```

Each log record is converted to `[<ts>] [<level>] [<logger>] <msg>`. For example:

```text
{"ts":"2026-12-31T08:02:47Z","level":"INFO","logger":"filededup.scanner","msg":"Starting scan","roots":2,"threads":"auto"}
```
becomes
```text
[2026-12-31T08:02:47Z] [INFO] [filededup.scanner] Starting scan
```

Non-log lines (blank lines, report tables, or other output mixed into a log) pass through unchanged so nothing is lost. Useful options: `--level <debug|info|warn|error>` to filter by severity, `--logger <substr>` / `--msg <substr>` to filter events, `--fields` to append extra fields as `key=value`, `--drop-other` to discard non-log lines, and `--color`/`--no-color` to control level coloring (default: color only when writing to a terminal). Run `jsonlogfmt --help` for the full list. `jsonlogfmt` is standard-library-only Python 3.

## Metadata Display

```bash
python3 tools/display_metadata.py [--storage lmdb|json] [--db filededup.lmdb] [--input file_metadata.json] [--offset N] [--limit N] [--path PATH] [--sha256 HEX]
```

## Live Progress Monitor
`tools/progress_server.py` provides an auto-refreshing web dashboard for people and a JSON API for other services. It reads progress files written by `filededup --progress-file` or `duplicate_detector --progress-file`. Each tool and server can run as separate processes, and the dashboard remains available after a run finishes. Python 3 is the only requirement—no web framework or additional packages are needed.

Live monitoring requires both of these, in place before the tool run starts:

1. **Start the dashboard yourself.** `tools/progress_server.py` is a separate program; the tools never start it for you.
2. **Launch the tool with `--progress-file`.** A run started without this flag writes no progress file, so there is nothing to monitor, and the flag cannot be added once a run has started.

Until the tool creates the progress file, the dashboard reports an `idle` status.

### Start the server and scanner

Use the same progress-file path for both commands. Keeping the file on local storage avoids adding network-filesystem operations to the scan.

```bash
# Terminal 1: start the monitor (default: http://127.0.0.1:8080/)
python3 tools/progress_server.py \
  --progress-file /tmp/filededup-progress.json

# Terminal 2: enable progress reporting on the scan
./build/filededup /path/to/scan \
  --storage json \
  --output file_inventory.json \
  --progress-file /tmp/filededup-progress.json
```

For the default LMDB storage mode, omit `--storage json --output file_inventory.json` and use an existing initialized catalog as described above. After installation, the server can also be started directly as `progress_server.py`.

### Monitor duplicate detection

Use a separate progress file and server port to monitor `duplicate_detector` alongside the scanner:

```bash
# Terminal 1: scanner monitor at http://127.0.0.1:8080/
python3 tools/progress_server.py \
  --progress-file /tmp/filededup-progress.json --port 8080

# Terminal 2: detector monitor at http://127.0.0.1:8081/
python3 tools/progress_server.py \
  --progress-file /tmp/detector-progress.json --port 8081

# Terminal 3: run duplicate detection with progress reporting
./build/duplicate_detector \
  --db filededup.lmdb \
  --progress-file /tmp/detector-progress.json
```

Each server watches one progress file. The detector dashboard shows `loading`, `detecting`, and the final result, including duplicate groups and errors. The error count increases during detection as the engine records errors, and is preserved through the final update. JSON storage mode also reports `saving` while writing `duplicate_groups.json`; in LMDB mode the engine saves results internally before the final update. The implementation does not instrument individual detector stages, so it does not show per-file or per-stage completion counts.

### Access the monitor

On the machine running the server:

- Open **http://127.0.0.1:8080/** in a browser for the dashboard. It refreshes every second and can be paused/resumed with the button at the bottom.
- Request **http://127.0.0.1:8080/api/status** for the JSON status, for example:

  ```bash
  curl -s http://127.0.0.1:8080/api/status
  ```

- Check **http://127.0.0.1:8080/healthz** to verify that the web server is running:

  ```bash
  curl -s http://127.0.0.1:8080/healthz
  # {"ok": true}
  ```

Press `Ctrl-C` in the server terminal to stop the monitor; this does not stop the scanner or detector.

### API response

`/api/status` returns fields including:

```json
{
  "schema_version": "1.0",
  "tool": "file_scanner",
  "workflow_id": "20261227T022829Z-1234abcd",
  "status": "scanning",
  "files_scanned": 1234,
  "current_directory": "/path/to/scan/photos/2026",
  "current_root": "/path/to/scan",
  "counter_label": "Files Scanned",
  "items_done": 1234,
  "items_total": null,
  "current_label": "Current Subdirectory",
  "current_item": "/path/to/scan/photos/2026",
  "errors": 0,
  "started_at": "2026-12-27T02:28:29Z",
  "updated_at": "2026-12-27T02:30:15Z",
  "elapsed_seconds": 106.2
}
```

`tool` is `file_scanner` or `duplicate_detector`. The generic fields `counter_label`, `items_done`, `items_total`, `current_label`, and `current_item` describe the dashboard counter and current activity. `items_total` is `null` when the total is unknown. Detector progress includes a live `errors` count as errors are recorded and adds `groups_found` at completion. The scanner retains `files_scanned`, `current_directory`, and `current_root` for compatibility.

Scanner `status` can be `idle`, `scanning`, `hashing`, `writing`, `completed`, `completed_with_errors`, or `failed`. Detector status can be `loading`, `detecting`, `saving`, `completed`, `completed_with_errors`, or `failed`. Before the first progress file is created, the endpoint returns HTTP `200` with `status: "idle"`. An unreadable or invalid progress file returns HTTP `503`. Progress writes are throttled, so clients should poll rather than expect one update per processed file. Responses include `Cache-Control: no-store`.

### Server options and remote access

```text
--progress-file PATH  Progress JSON to read (default: scan_progress.json)
--host ADDRESS       Bind address (default: 127.0.0.1)
--port PORT          TCP port (default: 8080)
--poll-ms N          Browser refresh interval, minimum 200 (default: 1000)
--exit-on-complete   Exit automatically once a run started after the server reaches
                     completed, completed_with_errors, or failed (off by default: the
                     dashboard normally stays up so the final result remains visible)
--quiet              Suppress per-request access logs
```

For example, to use another port and refresh every two seconds:

```bash
python3 tools/progress_server.py \
  --progress-file /tmp/filededup-progress.json \
  --port 9090 --poll-ms 2000
```

By default the server keeps running after a tool finishes, so the final result stays visible on the dashboard and `/api/status`. Pass `--exit-on-complete` instead to have the server shut itself down once the watched run reaches a terminal status (`completed`, `completed_with_errors`, or `failed`). A stale terminal status left in the progress file by an earlier run does not by itself trigger an exit — the server waits for a run that starts (or changes) after it was launched.

The default `127.0.0.1` binding is accessible only from the local machine. To allow other machines on a trusted network to connect, explicitly bind to all interfaces and use the server's LAN address:

```bash
python3 tools/progress_server.py \
  --progress-file /tmp/filededup-progress.json \
  --host 0.0.0.0 --port 8080

# Then open: http://SERVER-LAN-IP:8080/
```

The built-in server has **no authentication or TLS**, and the dashboard/API expose scanned directory paths. Use a firewall and only expose it on a trusted network, or place it behind an authenticating HTTPS reverse proxy; do not expose it directly to the internet.

### Known limitations

- The progress file shows the error count as recorded so far; hash failures are added after the hashing phase, so the `errors` value during `writing` can briefly lag the final count. The final progress file is always accurate.
- When scanning the current working directory, `current_directory` may display `.` for root-level files.
- If a tool process is killed between writing the temporary file and renaming it into place, a single `.tmp.<pid>` file can be left next to the progress file. It is harmless, has a deterministic name, and is overwritten on the next update.
- `elapsed_seconds` is measured from tool startup, so it includes input/catalog loading time before active processing starts.
- Progress writes are throttled to roughly four per second during traversal; very fast runs may finish before an intermediate state is visible, and clients should poll rather than expect one update per file.
- The detector reports lifecycle status, live `errors`, and final `groups_found`, but not live per-stage counters. Per-stage engine instrumentation is intentionally deferred as the higher-risk Phase 4 described in `plan/duplicate_detector_progress_plan.md`.
- Live detector error reporting adds bookkeeping in error-heavy runs even though file writes are throttled; successful files do not invoke the error callback, and no callback is installed without `--progress-file`.
- Storing the progress file on a CIFS/NFS share adds per-update network round trips; keep it on local storage whenever possible.
