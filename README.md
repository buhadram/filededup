# Intelligent File Deduplication & Metadata-Based File Management

Modular C++20 CLI tools for scanning, extracting metadata, detecting exact/similar duplicates, scoring, organizing, renaming, and reporting.

> **Storage migration status:** **Phases M0–M4 are complete.** All 7 C++ tools (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`) and `tools/display_metadata.py` now default to `--storage lmdb` (`--db filededup.lmdb`, opening existing catalogs only) with `--storage json` retained for legacy manifests, plus `json_to_db`, `filededup catalog check`, `benchmark_catalog`, CI (`.github/workflows/ci.yml`), and measured 10k/100k/1M benchmarks (`reports/m4_benchmark_report.md`).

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

## Running in Docker (including Synology NAS)

The repository does not currently ship a prebuilt image. The example below builds a local Debian-based image containing all C++ tools, LMDB, ExifTool, FFmpeg/FFprobe, and the Python display/hash dependencies. The tools are one-shot CLIs, so use `docker run --rm` or `docker compose run --rm`; no ports, privileged mode, or host networking are required.

### Create and build the image

Save the following as `Dockerfile` in the repository root:

```dockerfile
FROM debian:bookworm-slim AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake pkg-config liblmdb-dev libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY core ./core
COPY include ./include
COPY tools ./tools
COPY config ./config
RUN cmake -S . -B build -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --parallel 2

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
      liblmdb0 lmdb-utils libssl3 \
      libimage-exiftool-perl ffmpeg \
      python3 python3-lmdb python3-pil python3-tabulate \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/filededup \
                  /src/build/metadata_extractor \
                  /src/build/duplicate_detector \
                  /src/build/duplicate_evaluator \
                  /src/build/file_organizer \
                  /src/build/file_renamer \
                  /src/build/reporter \
                  /src/build/json_to_db \
                  /src/build/benchmark_catalog \
                  /usr/local/bin/
COPY --from=build /src/config /opt/filededup/config
COPY --from=build /src/tools /opt/filededup/tools

WORKDIR /work
CMD ["filededup", "--help"]
```

Build the image on the machine that will run it:

```bash
docker build -t filededup:local .
```

Building locally also selects the correct architecture for an x86-64 or ARM64 NAS. The build uses two parallel compiler jobs to limit memory use; increase `--parallel` only on a machine with sufficient RAM.

### Run the tools with Docker

Use two persistent host directories: one for the LMDB catalog/reports and one for the media library. Both host paths must be absolute. Keep the container paths `/work` and `/media` unchanged between commands because paths stored in the catalog must remain valid for every later tool.

```bash
mkdir -p "$PWD/filededup-data"
MEDIA_DIR=/absolute/path/to/media

# Create the catalog on persistent storage.
docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -w /work \
  filededup:local filededup catalog init --db /work/filededup.lmdb

# Scan read-only media and compute hashes.
docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -v "$MEDIA_DIR:/media:ro" \
  -w /work \
  filededup:local filededup /media --db /work/filededup.lmdb --hash --threads 2

# Extract metadata, detect duplicates, and score recommendations.
docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -v "$MEDIA_DIR:/media:ro" \
  -w /work \
  filededup:local metadata_extractor --db /work/filededup.lmdb --threads 2

docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -v "$MEDIA_DIR:/media:ro" \
  -w /work \
  filededup:local duplicate_detector --db /work/filededup.lmdb --threads 2

docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -w /work \
  filededup:local duplicate_evaluator --db /work/filededup.lmdb \
    --config /opt/filededup/config/scoring_rules.json
```

Run the remaining tools with the same mounts and replace the final command with `file_renamer`, `file_organizer`, or `reporter`. Use `--dry-run` before any organizing operation. To inspect metadata, run:

```bash
docker run --rm \
  --user "$(id -u):$(id -g)" \
  -v "$PWD/filededup-data:/work" \
  -w /work \
  filededup:local python3 /opt/filededup/tools/display_metadata.py \
    --db /work/filededup.lmdb --limit 20
```

**Media mount safety:** use `/media:ro` for scanning, metadata extraction, duplicate detection, and dry runs. An actual (non-dry-run) `file_organizer` or `file_renamer` operation requires `/media:rw` and write permission for the selected UID/GID. Review recommendations and back up important files before enabling write access. Pass an explicit review destination such as `--review-root /work/File_Review` so relocated files remain on persistent storage.

### Run on a Synology NAS with Container Manager

These steps apply to DSM 7 systems with **Container Manager** installed from Package Center. Adjust the volume and shared-folder names for the NAS. A dedicated, non-admin DSM user is recommended.

1. Create these directories using File Station or SSH:

   ```text
   /volume1/docker/filededup/
   ├── src/       # repository source, including the Dockerfile above
   ├── work/      # persistent LMDB catalog, reports, and review output
   └── docker-compose.yml
   ```

   This example assumes media is in `/volume1/Media`; replace it with the actual shared-folder path. Do not place the only copy of a catalog or report inside the container's writable layer.

2. Grant the selected DSM user read/write access to `docker/filededup/work`. Grant read-only access to the media share for analysis; grant write access only when intentionally running the organizer or renamer. Find the numeric IDs over SSH:

   ```bash
   id your_dsm_user
   # Example result: uid=1027(...) gid=100(...)
   ```

   Use those numbers in Compose. Do not use `chmod -R 777` to work around permissions, and do not enable Synology's **high privilege** option.

3. Save this as `/volume1/docker/filededup/docker-compose.yml`, replacing the UID/GID and NAS paths:

   ```yaml
   services:
     cli:
       build:
         context: ./src
       image: filededup:local
       user: "1027:100"
       working_dir: /work
       volumes:
         - /volume1/docker/filededup/work:/work
         - /volume1/Media:/media:ro
       command: ["filededup", "--help"]
   ```

4. In **Container Manager → Project → Create**, name the project `filededup`, select the `docker/filededup` project directory, and use the existing Compose file. Do not enable a Web Station portal. Choose **Action → Build** to build the image without starting a persistent service. Synology documents this Project workflow in its [Container Manager Project guide](https://kb.synology.com/en-us/DSM/help/ContainerManager/docker_project?version=7).

5. Run individual jobs over SSH from the project directory:

   ```bash
   cd /volume1/docker/filededup

   sudo docker compose run --rm cli \
     filededup catalog init --db /work/filededup.lmdb

   sudo docker compose run --rm cli \
     filededup /media --db /work/filededup.lmdb --hash --threads 2

   sudo docker compose run --rm cli \
     metadata_extractor --db /work/filededup.lmdb --threads 2

   sudo docker compose run --rm cli \
     duplicate_detector --db /work/filededup.lmdb --threads 2

   sudo docker compose run --rm cli \
     duplicate_evaluator --db /work/filededup.lmdb \
       --config /opt/filededup/config/scoring_rules.json

   sudo docker compose run --rm cli reporter --db /work/filededup.lmdb
   ```

   If the NAS provides the legacy Compose plugin rather than `docker compose`, use `sudo docker-compose` with the same arguments.

   To run one job entirely from Container Manager instead, replace the Compose `command` with the complete tool invocation, select **Action → Build**, then **Start**, and inspect the container logs. The container should exit when that CLI job finishes; it is not a web service.

6. For an actual organizer or renamer run, first test with `--dry-run`. Then change the media mapping to `/volume1/Media:/media:rw` and run only the intended command. For example:

   ```bash
   sudo docker compose run --rm cli \
     file_organizer --db /work/filededup.lmdb \
       --review-root /work/File_Review --dry-run
   ```

Keep the `/work` bind mount on a local NAS volume and include it in DSM backups/snapshots. Do not store the LMDB catalog on an NFS/SMB network mount. Limit `--threads` and, where needed, apply Container Manager CPU/memory limits so hashing and media decoding do not starve other NAS services.

## Tools and Parameters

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
- `--config <path>` — load scanner settings from JSON (e.g. `config/settings.json`)
- `--output <path>` — output inventory path for `--storage json` (default: `file_inventory.json`)
- `--exclude <pattern>` — exclude files/directories matching glob (repeatable)
- `--include <pattern>` — include only files matching glob (repeatable)
- `--follow-symlinks` — follow symbolic links (default: skip)
- `--hash` — compute SHA-256 content hashes during scan
- `--threads <N>` — worker threads for hashing (default: `1`)
- `--workflow-id <id>` — override generated workflow identifier
- `--log-level <debug|info|warn|error>` — log verbosity (default: `info`)
- `--log-file <path>` — append structured logs to file

In LMDB mode, scans perform incremental `(device_id, inode, size_bytes, mtime_ns)` diffing to skip unchanged files, reset modified files to `pending`, and update moved/renamed paths while preserving `file_id`.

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
- `--log-level <debug|info|warn|error>` / `--log-file <path>`

Full SHA-256 hashing is mandatory for every completed metadata record (there is no `--no-hash` flag); hash failures are recorded explicitly as errors and never marked `done`.

### JSON-to-LMDB Import Utility (`build/json_to_db`)

```bash
./build/json_to_db --db filededup.lmdb [--inventory file_inventory.json] [--metadata file_metadata.json] [--create] [--store-raw-metadata] [--batch-size N]
```

### Benchmark Harness (`build/benchmark_catalog`)

```bash
./build/benchmark_catalog --sizes 10000,100000,1000000 --lookups 10000 --json-max-rows 100000 --markdown reports/m4_benchmark_report.md
```

See [reports/m4_benchmark_report.md](reports/m4_benchmark_report.md) for measured cold/warm latency, disk usage, and isolated RSS results on ext4 storage. CI configuration lives in [.github/workflows/ci.yml](.github/workflows/ci.yml).

### 3. Duplicate Detector (`build/duplicate_detector`)

```bash
./build/duplicate_detector [options]
```

- `--storage <lmdb|json>` — storage backend (default: `lmdb`; opens existing catalog only)
- `--db <path>` — existing LMDB catalog path (default: `filededup.lmdb`)
- `--inventory, --input` — input inventory for `--storage json` (default: `file_inventory.json`)
- `--metadata` — metadata manifest for `--storage json` (default: `file_metadata.json`)
- `--output` — output groups path for `--storage json` (default: `duplicate_groups.json`)
- `--threads N`, `--exact-only`, `--no-exact`, `--no-images`, `--no-videos`, `--no-audio`
- Run `./build/duplicate_detector --help` for perceptual/audio threshold flags.

In LMDB mode, duplicate detection uses `by_size` buckets, cached partial/full SHA-256 digests, 4×16-bit Multi-Index Hashing for images, `by_duration` range-window matching for video/audio, and persisted `fingerprints`, replacing `dup_groups` atomically on each run.

### 4. Duplicate Evaluator (`build/duplicate_evaluator`)

```bash
./build/duplicate_evaluator [--storage lmdb|json] [--db filededup.lmdb] [--config config/scoring_rules.json] [--groups duplicate_groups.json] [--inventory file_inventory.json] [--metadata file_metadata.json] [--output duplicate_recommendations.json]
```

### 5. File Organizer (`build/file_organizer`)

```bash
./build/file_organizer [--storage lmdb|json] [--db filededup.lmdb] [--review-root File_Review] [--dry-run] [--inventory file_inventory.json] [--recommendations duplicate_recommendations.json] [--output file_operations.json]
```

In LMDB mode, `file_organizer` reconciles pending durable `intent` operations on startup, verifies source/destination identity, refuses occupied conflicting destinations, and atomically updates catalog paths and operation status.

### 6. File Renamer (`build/file_renamer`)

```bash
./build/file_renamer [--storage lmdb|json] [--db filededup.lmdb] [--date-source embedded|filesystem-created|filesystem-modified] [--lowercase] [--dry-run] [--suggestions rename_suggestions.json] [--input file_inventory.json] [--metadata file_metadata.json] [--output rename_operations.json]
```

### 7. Reporter (`build/reporter`)

```bash
./build/reporter [--storage lmdb|json] [--db filededup.lmdb] [--inventory ...] [--metadata ...] [--groups ...] [--recommendations ...] [--operations ...] [--renames ...]
```

## Metadata Display

```bash
python3 tools/display_metadata.py [--storage lmdb|json] [--db filededup.lmdb] [--input file_metadata.json] [--offset N] [--limit N] [--path PATH] [--sha256 HEX]
```
