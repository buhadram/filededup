# High-Level Design — Intelligent File Deduplication & Metadata-Based File Management

**Status:** Draft, grounded in the current repository (Phases M0–M5 complete)
**Companion document:** [`Intelligent_File_Deduplication_Development_Plan.md`](Intelligent_File_Deduplication_Development_Plan.md)
**Scope of this document:** the architecture as implemented — C++20 CLI tool suite, LMDB catalog default with selectable JSON storage, durable journaled file operations, and bidirectional catalog interchange.

---

## 1. Purpose & Scope

This High-Level Design (HLD) describes *how* the system is put together: its components, the data they share, the flows that connect them, and the invariants that keep it safe. It is a map, not a specification — the development plan (§3 tool specs, §9 design considerations, §13 migration plan) remains the authority for requirements and rationale.

**In scope**

- Component decomposition and the boundaries between libraries and executables.
- The shared LMDB catalog contract and its indexing strategy.
- The end-to-end processing pipeline and the inter-tool sequence.
- Durability, recovery, and the operation-journal state machine.
- Concurrency model and scale characteristics.
- Catalog interchange (LMDB ↔ JSON), installation layout, and test strategy.

**Out of scope**

- Per-field schema detail (see `schemas/*.schema.json` and plan §13.4).
- Scoring weights and per-media heuristics (see plan §3.4 and `config/scoring_rules.json`).
- The future Qt6 GUI (a planned phase, deliberately unrepresented below).

**Audience:** maintainers and reviewers of the C++ implementation.

---

## 2. Goals & Constraints

### 2.1 Design goals

1. **Modularity.** Each tool is an independently executable binary that reads and writes the shared catalog; tools never link against each other's internals.
2. **Safety first.** Nothing is ever deleted. Potentially unwanted files move to `File_Review/`, destinations are never overwritten, and every mutation is journaled before it happens.
3. **Scale to millions of files.** Point lookups must be O(1) and memory bounded regardless of catalog size — no full-manifest DOM loads.
4. **Resumability.** Interrupted workflows resume from where they stopped, skipping unchanged files.
5. **Explainability.** Every keep/move decision carries a score, a confidence, and human-readable reasons.
6. **Reversibility.** Anything the tools do can be traced and, where practical, undone from the journal.

### 2.2 Hard constraints

| Constraint | Consequence for the design |
|---|---|
| LMDB `MDB_MAXKEYSIZE` = 511 bytes | Paths (`PATH_MAX` = 4096) and media tags cannot be keys — primary keys are `uint64_t file_id`; `path` is indexed by `SHA-256(path)` with exact-path verification |
| LMDB serializes writers | Write transactions are short and bounded; work is batched (~1k–5k records) |
| `MDB_MAP_FULL` on a full map | `with_write_txn` aborts, grows the map (2×), and retries the batch |
| Filesystem + database cannot commit atomically | A durable `intent` record is written before any FS mutation; startup reconciliation resolves the gap |
| Linux-first, no bundled media parsers | ExifTool / FFprobe are invoked as subprocesses; `third_party/cpp_exiftool` is vendored but **not built or linked** (no CMake target references it); no linking of third-party media libraries |
| C++20 + CMake ≥ 3.16 | Single build; GoogleTest via installed package or FetchContent |

---

## 3. System Context

Who and what the system touches. The operator drives CLI tools against a filesystem tree, accumulating state in one LMDB catalog; media parsing is delegated to external processes.

```mermaid
flowchart LR
    operator["Operator / cron / scripts"]
    tools["filededup tool suite<br/>(10 C++ executables + Python helpers)"]
    catalog[("filededup.lmdb/<br/>LMDB catalog")]
    tree[("Scanned file tree")]
    review[("File_Review/<br/>duplicates/&lt;category&gt;, zero_size")]
    exiftool["ExifTool<br/>(subprocess)"]
    ffmpeg["FFmpeg / FFprobe<br/>(subprocess)"]
    json[("JSON manifests<br/>(--storage json,<br/>interchange files)")]
    schemas["schemas/*.schema.json<br/>config/*.json"]

    operator -->|"runs"| tools
    tools <-->|"read/write catalog"| catalog
    tools -->|"stat, hash, read"| tree
    tools -->|"move (journaled)"| review
    tools -->|"extract metadata"| exiftool
    tools -->|"probe / fingerprints"| ffmpeg
    tools <-->|"import / export"| json
    tools -->|"validate, defaults"| schemas
    schemas -->|"consume"| tools
```

**External dependencies**

- **LMDB** (`liblmdb-dev`, any version detected by CMake/pkg-config) — mandatory for catalog features; `catalog_store`, `catalog init`, and all LMDB-mode tools.
- **nlohmann/json** (`nlohmann-json3-dev`, external) — required for all JSON parsing/serialization; configured via `find_package(nlohmann_json)`.
- **OpenSSL** (optional) — hardware SHA-256; falls back to a built-in FIPS 180-4 implementation.
- **ExifTool / FFprobe / FFmpeg** (optional) — metadata extraction, media probing, fingerprints.
- **Python helpers** (installed): `display_metadata.py`, `list_duplicates.py`, `progress_server.py` (standard library only). Optional Python packages: Pillow / tabulate / python3-lmdb; repo-only helper `compute_phash.py` (not installed) uses Pillow.

---

## 4. Component Architecture

The codebase separates **static libraries** (`core/`) from **executables** (`tools/`). Most tools are thin CLI shells that parse options, open a catalog, and delegate to the libraries; the notable exceptions are `scanner.cpp` and `metadata_extractor.cpp`, which own substantial traversal/extraction logic in the tool translation units themselves.

```mermaid
flowchart TB
    subgraph exec["Executables (tools/)"]
        filededup["filededup<br/>scanner + catalog init/check"]
        metadata_extractor
        duplicate_detector
        duplicate_evaluator
        file_organizer
        file_renamer
        reporter
        json_to_db
        db_to_json
        benchmark_catalog
        display_metadata_py["display_metadata.py (Python)"]
        list_duplicates_py["list_duplicates.py (Python)"]
        progress_server_py["progress_server.py (Python)"]
    end

    subgraph libs["Static libraries (core/)"]
        hashing["filededup_hashing<br/>hashing.cpp"]
        foundation["filededup_foundation<br/>logger.cpp, config.cpp,<br/>json_interface.cpp, progress_writer.cpp"]
        catalog_store["catalog_store<br/>catalog_store.cpp"]
        operation_journal["operation_journal<br/>operation_journal.cpp"]
        catalog_interchange["catalog_interchange<br/>catalog_interchange.cpp"]
        detector_core["duplicate_detector_core<br/>media_similarity.cpp,<br/>duplicate_detector_engine.cpp"]
    end

    lmdb[["LMDB (liblmdb)"]]
    foundation_json["nlohmann::json<br/>(external, installed)"]

    filededup --> catalog_store
    metadata_extractor --> catalog_store
    metadata_extractor --> hashing
    metadata_extractor --> foundation
    duplicate_detector --> detector_core
    duplicate_detector --> catalog_store
    duplicate_evaluator --> catalog_store
    duplicate_evaluator --> foundation
    duplicate_evaluator --> foundation_json
    file_organizer --> catalog_store
    file_organizer --> operation_journal
    file_renamer --> catalog_store
    file_renamer --> operation_journal
    reporter --> catalog_store
    db_to_json --> catalog_interchange
    json_to_db --> catalog_interchange
    json_to_db --> catalog_store
    benchmark_catalog --> catalog_store

    catalog_store --> lmdb
    catalog_interchange --> catalog_store
    operation_journal --> catalog_store
    detector_core --> hashing
    detector_core --> catalog_store
    foundation --> foundation_json
    hashing --> foundation_json
```

### 4.1 Library responsibilities

| Library | Key files | Responsibility |
|---|---|---|
| `filededup_hashing` | `core/hashing.{hpp,cpp}` | SHA-256, partial (head/tail) hashing, hex/digest encoding |
| `filededup_foundation` | `core/logger.*`, `core/config.*`, `core/json_interface.*`, `core/progress_writer.*` | Logging, config loading with defaults, JSON manifest schema helpers, shared live-progress JSON writer (throttled, atomic) |
| `catalog_store` | `core/catalog_store.{hpp,cpp}` | The LMDB catalog: env lifecycle, 16 sub-DBIs, typed records, transactions, map growth, integrity check, `copy_to` |
| `operation_journal` | `core/operation_journal.{hpp,cpp}` | Durable intent record, journaled move/rename, startup reconciliation, identity verification |
| `catalog_interchange` | `core/catalog_interchange.{hpp,cpp}` | Streaming LMDB → JSON export and validated JSON → LMDB import; shared codecs for both directions |
| `duplicate_detector_core` | `core/media_similarity.*`, `core/duplicate_detector_engine.*` | Exact/similar grouping, pHash/dHash, audio fingerprints, video frame hashing, `DetectorConfig` |

### 4.2 Dependency rules

1. **`catalog_store` is the contract.** Every persistent-state tool depends on it; it depends on LMDB plus `filededup_hashing` (public) and `filededup_foundation` (private).
2. **No tool links another tool.** Cross-tool coupling happens only through the catalog or an interchange document.
3. **`operation_journal` sits above `catalog_store`.** It needs catalog reads/writes to persist intents, but `catalog_store` knows nothing about journals.
4. **`duplicate_detector_core` depends only on hashing + an optional catalog store.** `DuplicateDetectorEngine::run` has a JSON overload and an LMDB overload; the JSON path lets tests and legacy workflows run without a catalog.
5. **Compile-time feature flag.** `FILEDEDUP_HAVE_CATALOG_STORE` gates LMDB code so the suite still builds (minus catalog features) without LMDB present.

---

### 4.3 Progress monitoring

Long-running tools (`filededup` scanner, `duplicate_detector`) optionally write live progress JSON through the shared `core/progress_writer` in `filededup_foundation` when launched with `--progress-file`. `tools/progress_server.py` is an independent process that serves a dashboard and `/api/status` JSON API from that file; the tool and server never link or control each other. The server normally stays up after a run finishes so final results remain visible; its opt-in `--exit-on-complete` flag makes it exit once a post-startup run reaches a terminal status.

## 5. Data Model & Storage Contract

### 5.1 Storage backends

The catalog is the default contract; JSON remains a selectable alternative, and interchange is a separate concern for backup/migration.

```mermaid
flowchart TB
    start["Tool invocation"] --> mode{"--storage ?"}
    mode -->|"lmdb (default)"| open{"open existing<br/>catalog"}
    open -->|"missing or invalid"| fail["error naming the path;<br/>exit nonzero;<br/>no catalog created"]
    open -->|"valid"| lmdb_ops["indexed CRUD via<br/>CatalogStore"]
    mode -->|"json"| json_ops["legacy manifest<br/>load / save"]
    lmdb_ops --> create{"catalog creation<br/>requested?"}
    create -->|"catalog init / import"| build["create new catalog<br/>(explicit intent only)"]
    create -->|"no"| done["work completes"]
    build --> done
    json_ops --> done
    lmdb_ops -->|"backup / migration"| interchange["db_to_json → JSON<br/>→ json_to_db --catalog"]
```

Rules visible in the diagram:

- **Open-existing is the default.** `CatalogStore` defaults to `CatalogOpenMode::OpenExisting`; a missing catalog is an error, never a silent empty database.
- **Creation is explicit.** Only `filededup catalog init --db <path>` and import/migration commands create catalogs.
- **Interchange is not a third mode.** It is a pair of tools that produce and consume a versioned JSON document; it never mutates a source catalog.

### 5.2 Entity relationships

```mermaid
erDiagram
    FILE {
        uint64 file_id PK
        string path
        uint64 size_bytes
        uint64 ctime_ns
        uint64 mtime_ns
        uint64 device_id
        uint64 inode
        bytes full_sha256
        bytes partial_sha256
        uint8 category
        uint8 scan_status
        uint8 metadata_state
        uint8 hash_state
    }
    METADATA {
        uint64 file_id FK
        int width
        int height
        double duration_seconds
        double frame_rate
        string date_time_original
        string camera_make
        string camera_model
        string title
        string artist
        string album
        string author
    }
    METADATA_RAW {
        uint64 file_id FK
        blob exif
        blob ffprobe
    }
    FINGERPRINTS {
        uint64 file_id FK
        uint64array phashes
        uint64array dhashes
        blob audio_fingerprint
    }
    DUP_GROUP {
        uint64 group_id PK
        uint8 detection_type
        string matching_algorithm
        double similarity_score
        bool auto_move_eligible
        uint64array member_file_ids
    }
    RECOMMENDATION {
        uint64 group_id FK
        uint64 keep_file_id
        uint8 decision
        json scores
        json reasons
    }
    OPERATION {
        uint64 op_id PK
        uint64 file_id FK
        string workflow
        uint8 status
        uint64 created_at_ns
        string old_path
        string new_path
        uint64 expected_size
        bytes expected_sha256
    }
    ERROR {
        uint64 err_id PK
        uint64 file_id FK
        string tool
        string stage
        uint64 created_at_ns
        string message
    }

    FILE ||--o| METADATA : "has hot metadata"
    FILE ||--o| METADATA_RAW : "has raw provenance"
    FILE ||--o| FINGERPRINTS : "has similarity features"
    DUP_GROUP ||--|{ FILE : "members (file_id[])"
    DUP_GROUP ||--o| RECOMMENDATION : "scored by"
    RECOMMENDATION }o--|| FILE : "keep_file_id"
    FILE ||--o{ OPERATION : "moved/renamed by"
    FILE ||--o{ ERROR : "may log"
```

Cardinality notes:

- `METADATA`, `METADATA_RAW`, and `FINGERPRINTS` are **optional per file** — a file may be scanned but not yet extracted, or probed without fingerprint support.
- `DUP_GROUP` → `RECOMMENDATION` is one-to-one *by `group_id`* (both use `group_id` as key in their respective DBIs).
- `OPERATION` is an append-only audit log, not a derived index; the same file can appear in many operations over time (moves, renames, rollbacks).

### 5.3 Secondary indexes

The primary records live in integer-keyed DBIs. Lookups by natural key go through fixed-size hash indexes that always resolve back to `file_id`:

```mermaid
flowchart LR
    subgraph "Lookup by path"
        p1["SHA-256(path) → 32 B"] --> bp["by_path<br/>DUPSORT + DUPFIXED<br/>+ INTEGERDUP"]
        bp --> fid1["uint64 file_id(s)"]
        fid1 --> f1["files[file_id]"]
        f1 --> verify["verify stored path<br/>== requested path"]
    end
    subgraph "Lookup by content hash"
        p2["decode hex → 32 B"] --> bs["by_sha256<br/>DUPSORT + DUPFIXED<br/>+ INTEGERDUP"]
        bs --> fid2["uint64 file_id(s)"]
        fid2 --> f2["files[file_id] +<br/>metadata[file_id]"]
    end
    subgraph "Bucket scans"
        b1["by_size<br/>size_bytes → file_ids"] --> fid3["uint64 file_id(s)"]
        b2["by_partial<br/>partial digest → file_ids"] --> fid4["uint64 file_id(s)"]
        b3["by_duration<br/>ms → file_ids"] --> fid5["uint64 file_id(s)"]
        b4["by_meta_state<br/>state → file_ids"] --> fid6["uint64 file_id(s)"]
        b5["by_dev_inode<br/>dev+inode → file_ids"] --> fid7["uint64 file_id(s)"]
    end
```

The invariant that keeps these honest: **every mutation goes through a `CatalogStore` helper method inside one write transaction**, so the primary record and each of its index entries are updated together. There is no code path that writes a primary record without also maintaining its indexes.

### 5.4 Key-space summary

| DBI | Key | Value | Notes |
|---|---|---|---|
| `meta` | ASCII string | scalar / string | `schema_version`, `next_file_id`, `next_group_id`, `next_op_id`, `next_err_id` |
| `files` | `uint64 file_id` | packed `CatalogFileRecord` + path | path up to ~4 GiB in the value |
| `metadata` | `uint64 file_id` | packed `CatalogMediaMetadata` | hot fields only |
| `metadata_raw` | `uint64 file_id` | optional compressed blobs | opt-in via `--store-raw-metadata` |
| `fingerprints` | `uint64 file_id` | frame pHashes + audio fingerprint | cache for rerun deltas |
| `by_path` | 32 B `SHA-256(path)` | 8 B `file_id` | exact-path verified on read |
| `by_sha256` | 32 B digest | 8 B `file_id` | non-unique by design |
| `by_partial` | 32 B digest | 8 B `file_id` | prefilter for large same-size files |
| `by_size` | `uint64 size_bytes` | 8 B `file_id` | zero-byte lookup via `size == 0` |
| `by_dev_inode` | 16 B `(dev, inode)` | 8 B `file_id` | incremental move/rename detection |
| `by_meta_state` | 1 B enum | 8 B `file_id` | resumable extraction chunks |
| `by_duration` | `uint64` duration-ms (`MDB_INTEGERKEY` + dup flags) | 8 B `file_id` | range-window similarity scan (`duration_to_ms`) |
| `dup_groups` | `uint64 group_id` | packed group | replaced on each detector run |
| `recs` | `uint64 group_id` | packed recommendation | evaluator output |
| `operations` | `uint64 op_id` | packed journal entry | append-only audit |
| `errors` | `uint64 err_id` | packed error | structured error log |

## 6. Concurrency & Scale Characteristics

- **LMDB concurrency:** one writer transaction at a time (serialized by LMDB), concurrent readers under MVCC. Tools batch writes (scanner `--batch-size` default 1000; metadata extraction `--batch-size` default 500) and grow the map on `MDB_MAP_FULL` with retry.
- **Worker threads:** hashing/probing/detection parallelism is bounded by per-tool `--threads` (scanner defaults to 1; network-filesystem hashing is forced to 1 worker with large buffers). The detector uses internal `parallel_for` pools over catalog buckets rather than pairwise full scans (multi-index hashing for images, `by_duration` range windows for video/audio).
- **Scale evidence:** point lookups are index-backed O(1) regardless of catalog size; measured 10k/100k/1M-row results are in `reports/m4_benchmark_report.md`. The retained `--storage json` mode remains DOM-based and is intended for small/legacy workflows.

## 7. Installation, Testing & Deployment

- **Installation:** CMake `GNUInstallDirs` installs the C++ executables and the Python helpers (`display_metadata.py`, `list_duplicates.py`, `progress_server.py`) to `bin/`, default configs to `etc/filededup/`, and JSON schemas to `share/filededup/schemas/` (prefix `/usr/local` by default; user-local prefixes supported). See README §Installation and development plan §14.
- **Testing:** GoogleTest suite (102 tests across `tests/filededup_tests.cpp`, `tests/test_duplicates.cpp`, `tests/test_catalog_store.cpp`, `tests/test_catalog_interchange.cpp`, and `tests/test_reporter_listing.cpp`) run via `ctest`; CI in `.github/workflows/ci.yml` also builds the Docker deployment and runs container smoke tests.
- **Deployment:** `deployment/` contains the Synology DS923+ Docker packaging (multi-stage Dockerfile, hardened Compose services, entrypoint lock, backup tooling) and its operating guide; see `deployment/Synology_DS923Plus_Docker.md` and the Docker deployment plan.
