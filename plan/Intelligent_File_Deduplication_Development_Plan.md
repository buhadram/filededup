# Intelligent File Deduplication & Metadata-Based File Management

Software Development Plan | Modular tools with JSON interfaces

## 1. Project Overview

Develop a modular set of file-management tools designed to scan, analyze, identify, classify, and manage duplicate files across one or more directories. The system should go beyond simple duplicate detection by recommending which file to retain based on file characteristics, metadata completeness, media quality, file size, timestamps, and configurable rules.

- Identify exact duplicate files.
- Identify potential duplicate media files, including files with different names or encodings.
- Recommend the best file to retain using configurable scoring criteria.
- Move duplicate candidates to a designated review directory instead of deleting them.
- Use any optimized and efficient disk I/O
- Use multithreading if possible
- Identify zero-byte files and move them to a separate directory.
- Rename files using dates extracted from embedded metadata.
- Optionally convert renamed filenames to lowercase, controlled by a command-line argument (default: preserve original case).
- Files without usable embedded dates are never renamed, regardless of the lowercase option.
- Leave files without usable embedded dates unchanged.
- Maintain a complete audit trail and support rollback where practical.
## 2. Proposed Architecture

The system consists of independent tools connected through standardized JSON intermediate files. Each tool can be developed, tested, and executed independently while maintaining a consistent workflow.

| Tool | Responsibility |
| --- | --- |
| Tool 1 — File Scanner | Scan directories and collect file information. |
| Tool 2 — Metadata Extractor | Extract metadata from images, videos, audio, and documents. |
| Tool 3 — Duplicate Detector | Find exact and potential duplicates. |
| Tool 4 — Duplicate Evaluator | Score duplicate candidates and recommend files to keep. |
| Tool 5 — File Organizer | Move duplicate candidates and zero-byte files to review folders. |
| Tool 6 — File Renamer | Rename files using embedded creation dates; optionally lowercase names via an argument. |
| Tool 7 — Audit / Reporter | Generate reports and operation history. |

JSON is the current v1.0 contract between tools. Each tool reads an input manifest and writes an output manifest; modules should not depend on one another's internal C++ classes. **Note:** For large archives (tens of thousands to millions of files), see **Section 13 — High-Scale Storage Migration Plan** for the planned migration to a shared **LMDB** memory-mapped catalog (`filededup.lmdb/`) while keeping JSON/NDJSON for config, exports, and audit reports.

Creation date: for media files, first try to extract dates from embedded metadata (for example EXIF, XMP, and MP4/MKV container atoms). Filesystem timestamps may be recorded separately for reporting or scoring, but must not be treated as embedded dates or used by the renamer. Use suitable libraries where practical; otherwise invoke tools such as ExifTool or FFprobe as subprocesses (popen). Do not require compiling or linking these standalone tools into the application.

## 3. Tool Specifications

### 3.1 Tool 1 — File Scanner

Purpose: recursively scan configured directories and create a file inventory.

- Scan one or multiple roots recursively.
- Collect file properties and file-system timestamps.
- Support configurable exclusions and include patterns.
- Avoid following symbolic links by default.
- Allow incremental scanning in a future version.
| Property | Description |
| --- | --- |
| file_id | Stable identifier within the workflow. |
| path | Absolute file path. |
| filename | Original filename. |
| extension | File extension. |
| size_bytes | File size. |
| created_time | Filesystem birth/creation time, if available. |
| modified_time | Last modification time. |
| permissions | File permissions. |
| inode / device_id | Filesystem identity fields when available. |
| sha256 | Lowercase hex SHA-256 content hash (64 chars), computed during scan when requested (e.g. `--hash`) or left `null` for deferred computation by downstream tools. |

Important: filesystem creation time and media capture/creation date are different concepts; store them separately.

Output: file_inventory.json

### 3.2 Tool 2 — Metadata Extractor

Purpose: extract embedded metadata to characterize files and help prioritize keep recommendations. Extraction should be read-only.

Every metadata record must include both `path` and the file's content hash (`sha256`, lowercase 64-char hex in JSON or 32-byte raw `BLOB` in the catalog DB) so callers can look up metadata by either **path** or **file hash**. Reuse `sha256` from the upstream inventory/DB when already present and valid; otherwise compute it (using buffered reads via `core/hashing`) when `--hash` / `--compute-hash` is enabled (or leave `null` only when hashing is explicitly skipped, e.g. `--no-hash` or read error). For duplicate files sharing identical content, a hash lookup returns all matching `file_id` / `path` records.

| Category | Metadata examples |
| --- | --- |
| Images | EXIF DateTimeOriginal, DateTimeDigitized, GPS, camera make/model, dimensions, orientation, color profile, editing software |
| Videos | Creation time, duration, resolution, frame rate, codecs, audio streams, camera/device info |
| Audio | ID3 tags, artist, album, track, title, recording date, artwork, codec, bitrate, sample rate |
| Documents | Author, creation/modification date, title, application, page count when applicable |

Suggested libraries: ExifTool, FFprobe, Mutagen, Pillow, and pypdf.

Output: file_metadata.json

### 3.3 Tool 3 — Duplicate Detector

Purpose: identify files that are identical or likely represent the same content. Keep exact duplicates and similarity matches in separate classifications.

#### A. Exact duplicate detection

1. Group files by size.
1. Only compare candidates with identical sizes.
1. Calculate SHA-256 hashes.
1. Group files with identical hashes.
SHA-256 equality is strong evidence that files are byte-identical.

#### B. Image similarity

- Perceptual hash (pHash/dHash).
- Compare image dimensions and aspect ratio.
- Detect resized, recompressed, or slightly altered images.
- Optional similarity threshold.
#### C. Video similarity

- Duration, resolution, frame rate, codecs.
- Perceptual hashes from selected frames.
- Optional audio fingerprint comparison.
#### D. Audio similarity

- Audio fingerprints.
- Duration and codec properties.
- Artist/title/album metadata.
Similarity is not proof of identity. Similarity-based matches must not trigger automatic movement without safeguards.

Output: duplicate_groups.json

### 3.4 Tool 4 — Duplicate Evaluator / Keep Recommendation Engine

Purpose: evaluate each duplicate group and recommend which file to retain. The engine should explain its decisions.

| Evaluation factor | Initial weight |
| --- | --- |
| Metadata completeness | 30% |
| Original capture/creation information | 20% |
| Media quality/resolution | 20% |
| File format quality | 10% |
| Information richness / file size considerations | 10% |
| Filesystem timestamp reliability | 5% |
| Filename quality | 5% |
| Total | 100% |

Overall score: S = sum(w_i × s_i), where S is the overall score, w_i is the factor weight, and s_i is the factor score (0–100). Weights and rules should be configurable, and media types may use different scoring profiles.

#### Illustrative duplicate-photo evaluation

| Factor | Weight | File A | File B | File C |
| --- | --- | --- | --- | --- |
| Metadata completeness | 30% | 100 | 10 | 60 |
| Original date | 20% | 100 | 0 | 80 |
| Resolution | 20% | 100 | 70 | 100 |
| Format | 10% | 100 | 80 | 80 |
| Information richness | 10% | 100 | 60 | 90 |
| Filesystem timestamp reliability | 5% | 100 | 50 | 80 |
| Filename quality | 5% | 100 | 50 | 90 |

Using the weighted-sum formula above, the rounded scores are File A 100, File B 36, and File C 80. These scores illustrate calculation only; a separate configurable confidence/score-gap policy determines whether a group is marked REVIEW or eligible for relocation.

#### Evaluator safeguards

- Prefer files with original camera/recording metadata when otherwise comparable.
- Prefer RAW originals over JPEG derivatives when the RAW file is valid and the group represents the same image.
- Prefer higher resolution when the content is otherwise equivalent.
- For audio, consider bitrate and codec, but do not assume larger files are automatically better.
- Prefer originals over transcoded derivatives when provenance is credible.
- Prefer trustworthy embedded dates over filesystem modification dates.
- Missing metadata is a disadvantage, not an automatic disqualification.
- If scores are close, mark the group for manual review.
| Classification | Meaning |
| --- | --- |
| KEEP | File recommended to retain; never moved by the organizer. |
| REVIEW | Ambiguous result; manual decision required and no automatic move. |
| DUPLICATE | Exact-match non-keeper eligible for relocation when dry-run is disabled. |
| POSSIBLE_DUPLICATE | Similar content, not proven identical; report for review and never move automatically. |

Output: duplicate_recommendations.json

### 3.5 Tool 5 — File Organizer

Purpose: execute operations using the evaluator's recommendations. It must not make independent duplicate decisions.

```
File_Review/
├── duplicates/
│   ├── images/
│   ├── videos/
│   ├── audio/
│   └── documents/
├── zero_size/
├── possible_duplicates/
└── reports/
```

#### Duplicate relocation

- Move duplicate candidates to the review destination.
- Preserve original directory structure beneath the review directory.
- Prevent filename collisions.
- Record original and destination paths.
- Verify file integrity after relocation.
#### Zero-byte handling

Files with size_bytes == 0 should be moved into File_Review/zero_size/. Empty directories are not zero-byte files and should be handled separately.

#### Safety features

- Dry-run mode.
- Collision detection.
- File-lock checks where practical.
- Move verification.
- Rollback manifest.
- Cross-filesystem copy–verify–delete behavior.
- Configurable exclusions.
Output: file_operations.json

### 3.6 Tool 6 — Metadata-Based File Renamer


Purpose: Renamer is optional. If is set, rename files using embedded creation/capture dates, if any. Do not rename file based on the filesystem's creation date as it might be bogus/not accurate.
 This tool should run independently from duplicate detection. It's optional depending on the control set by user. The default is not to rename (leave file as is)

Recommended naming format: YYYY-MM-DD_hh-mm-ss_original-name.extension

| Example | Value |
| --- | --- |
| Original filename | IMG_1234.JPG |
| Embedded date | 2024:05:17 14:32:45 |
| New filename (default, preserve case) | 2024-05-17_14-32-45_IMG_1234.JPG |
| New filename (`--lowercase`) | 2024-05-17_14-32-45_img_1234.jpg |

#### Renaming rules

1. Extract the best available embedded creation date.
1. Prefer the original capture/recording date. Do not use digitization dates or filesystem modification/creation dates for renaming.
1. Do not rename files without valid embedded creation-date metadata.
1. Convert the entire filename to lowercase, including extension, if a flag is to do so is set by user.
1. Preserve extension, changing only letter case.
1. Avoid collisions by appending a deterministic suffix.
1. Never overwrite existing files.
1. Preserve embedded metadata.
1. Record every rename.
| File type | Date priority |
| --- | --- |
| Images | EXIF DateTimeOriginal; no fallback to DateTimeDigitized |
| Videos | Embedded capture/recording date; use container creation_time only when it represents the original recording time |
| Audio | Recording date, with configurable policy |
| Documents | Embedded creation date |

Do not substitute filesystem timestamps for missing embedded dates.


**Optional lowercase behavior (command-line argument):**
- Default: preserve the original filename's letter case.
- `--lowercase`: convert the resulting filename, including its extension, to lowercase.
- This option is independent of date-based renaming; files with no valid embedded date remain unchanged, regardless of this option.
- Record whether lowercase conversion was enabled in the operation manifest.


Example usage:
```bash
# Rename using embedded dates, preserving filename case
filededup file_renamer.cpp --input file_inventory.json --metadata file_metadata.json

# Rename using embedded dates and lowercase the full filename
filededup file_renamer.cpp --input file_inventory.json --metadata file_metadata.json --lowercase
```


Output: rename_operations.json

### 3.7 Tool 7 — Audit and Reporting

Generate a summary after each workflow, including:

- Files scanned, exact duplicate groups, similar media groups, duplicate candidates.
- Zero-byte files, renamed files, files without usable date metadata.
- Files moved to review, groups requiring manual review, operation errors.
- Potential space recoverable and actual space reclaimed (only after deletion).
- Detailed group recommendations, metadata quality statistics, failed operations, and rollback information.
```
FILE MANAGEMENT SUMMARY
=======================
Total files scanned:          25,000
Exact duplicate groups:          350
Similar media groups:             82
Duplicate files identified:      720
Zero-byte files:                   45
Files renamed:                  8,200
Files without date metadata:    2,100
Files moved to review:            765
Manual review required:            37
Operation errors:                   0
```

## 4. JSON Intermediate File Architecture

JSON is the system's communication contract. Every tool should use versioned manifests with stable file identifiers, workflow identifiers, timestamps, explicit status and error fields, and references to upstream records. Validate manifests with JSON Schema.

### Example inventory manifest

```
{
  "schema_version": "1.0",
  "workflow_id": "2026-001",
  "tool": "file_scanner",
  "created_at": "2026-11-29T10:00:00Z",
  "files": [{
    "file_id": "file_000001",
    "path": "/photos/IMG_1234.JPG",
    "filename": "IMG_1234.JPG",
    "extension": ".JPG",
    "size_bytes": 4521980,
    "filesystem": {
      "created_time": {"value": "2024-05-17T14:32:45", "timezone_status": "unknown"},
      "modified_time": {"value": "2024-05-17T14:32:45", "timezone_status": "unknown"}
    },
    "sha256": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
    "metadata_status": "pending"
  }]
}
```

### Example metadata manifest

```
{
  "schema_version": "1.0",
  "workflow_id": "2026-001",
  "tool": "metadata_extractor",
  "files": [{
    "file_id": "file_000001",
    "path": "/photos/IMG_1234.JPG",
    "sha256": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
    "partial_sha256": null,
    "category": "image",
    "metadata": {
      "width": 4000,
      "height": 3000,
      "date_time_original": "2024:05:17 14:32:45",
      "make": "Canon",
      "model": "EOS R6 Mark II"
    }
  }]
}
```

### Example duplicate-group manifest

```
{
  "schema_version": "1.0",
  "tool": "duplicate_detector",
  "duplicate_groups": [{
    "group_id": "dup_000001",
    "detection_type": "exact",
    "matching_algorithm": "sha256",
    "files": ["file_000001", "file_000125", "file_000890"]
  }]
}
```

### Example recommendation manifest

```
{
  "schema_version": "1.0",
  "tool": "duplicate_evaluator",
  "recommendations": [{
    "group_id": "dup_000001",
    "keep_file_id": "file_000001",
    "move_file_ids": ["file_000125", "file_000890"],
    "decision": "DUPLICATE",
    "scores": {
      "file_000001": 98,
      "file_000125": 35,
      "file_000890": 81
    },
    "reason": [
      "Original EXIF metadata available",
      "Highest image resolution",
      "Original capture date available"
    ]
  }]
}
```

### Example rename-operation manifest

```
{
  "schema_version": "1.0",
  "tool": "file_renamer",
  "operations": [{
    "file_id": "file_000001",
    "status": "renamed",
    "old_path": "/photos/IMG_1234.JPG",
    "new_path": "/photos/2024-05-17_14-32-45_img_1234.jpg",
    "metadata_source": "EXIF.DateTimeOriginal"
  }, {
    "file_id": "file_000002",
    "status": "skipped",
    "reason": "No valid embedded creation date"
  }]
}
```

## 5. Overall Execution Workflow

1. Configuration: roots, exclusions, review destinations, policies.
1. File Scanner → file_inventory.json.
1. Metadata Extractor → file_metadata.json.
1. Duplicate Detector → duplicate_groups.json.
1. Duplicate Evaluator → duplicate_recommendations.json.
1. File Organizer → file_operations.json.
1. File Renamer → rename_operations.json (independent workflow).
1. Audit Reporter → summary and operation history.
The renamer should be independently executable and may reuse scanner and metadata outputs without requiring duplicate detection.

## 6. Recommended Technology Stack

| Component | Technology |
| --- | --- |
| Core implementation | Modern C++  |
| JSON | Standard json library |
| Schema validation | Pydantic / JSON Schema |
| Hashing | hashlib |
| Image perceptual hashing | ImageHash |
| Image processing | Pillow |
| Metadata | ExifTool |
| Video/audio analysis | FFmpeg / FFprobe |
| Audio metadata | Mutagen |
| PDF metadata | pypdf |
| Parallel processing | concurrent.futures |
| Logging | C++ logging |
| Testing | Googletest |
| Optional GUI | Qt6 / PySide6 |
| Configuration | YAML or JSON |

Keep the core engine independent of the GUI so it can support CLI use, scheduled batch jobs, and a future Qt6 interface.

## 7. Proposed Project Directory Structure

```
file_manager/
├── config/
│   ├── settings.json
│   ├── scoring_rules.json
│   └── file_types.json
├── schemas/
│   ├── inventory.schema.json
│   ├── metadata.schema.json
│   ├── duplicates.schema.json
│   ├── recommendations.schema.json
│   └── operations.schema.json
├── tools/
│   ├── scanner.cpp
│   ├── metadata_extractor.cpp
│   ├── duplicate_detector.cpp
│   ├── duplicate_evaluator.cpp
│   ├── file_organizer.cpp
│   ├── file_renamer.cpp
│   └── reporter.cpp
├── core/
│   ├── json_interface.cpp
│   ├── file_identity.cpp
│   ├── hashing.cpp
│   ├── metadata_rules.cpp
│   ├── scoring_engine.cpp
│   ├── transaction_manager.cpp
│   └── logger.cpp
├── workflows/
│   ├── duplicate_workflow.cpp
│   └── rename_workflow.cpp
├── tests/
│   ├── test_scanner.cpp
│   ├── test_metadata.cpp
│   ├── test_duplicates.cpp
│   ├── test_scoring.cpp
│   ├── test_organizer.cpp
│   └── test_renamer.cpp
├── workspace/
│   ├── inventory/
│   ├── metadata/
│   ├── duplicates/
│   ├── recommendations/
│   └── operations/
├── reports/
└── main.cpp
```

## 8. Development Phases

| Phase | Scope | Deliverable |
| --- | --- | --- |
| 1 — Foundation | JSON schemas/interfaces, configuration, scanner, inventory, logging | Reliable file inventory |
| 2 — Metadata | Image EXIF, video, audio, document metadata, normalization | Metadata catalog |
| 3 — Duplicate detection | SHA-256 exact matching; image/video/audio similarity | Duplicate groups |
| 4 — Recommendation engine | Configurable scoring, media-specific rules, confidence and review classification | Explainable keep/move recommendations |
| 5 — File management | Duplicate and zero-byte relocation, collision handling, transactions, rollback | Safe organization |
| 6 — Metadata renamer | Embedded dates, collision handling, audit | Metadata-based renaming |
| 7 — Integration / GUI | End-to-end workflow, reports, optional Qt6 interface and manual review | Production-ready application |

## 9. Important Design Considerations

### A. Never permanently delete files automatically

Potentially unwanted files should be moved to review directories. Permanent deletion should be a separate, explicitly approved operation.

### B. Use transactional file operations

Every move or rename should have a corresponding JSON record. If an operation fails partway through, the system must identify completed and incomplete operations.

### C. Preserve original metadata

Renaming and moving files should not alter embedded metadata.

### D. Support interrupted workflows

Manifests should allow resuming without rescanning or recomputing all results unnecessarily.

### E. Distinguish duplicate confidence

Exact SHA-256 matches are definitive for practical purposes; perceptual matches are evidence of similarity only.

### F. Keep scoring configurable

Weights and media-specific priorities should be editable without changing source code.

### G. Handle time zones correctly

Embedded dates may not contain timezone information. Preserve the original date and timezone status instead of assuming UTC or converting camera-local timestamps.

## 10. Recommended Initial Implementation Scope

### Version 1.0 — Minimum viable product

- Recursive file scanner and inventory JSON.
- SHA-256 duplicate detection.
- EXIF and basic media metadata extraction.
- Metadata-based duplicate scoring.
- Keep/move recommendations.
- Duplicate relocation and zero-byte relocation.
- Dry-run mode, rollback manifest, and JSON reports.

### Version 2.0

- Image perceptual hashing.
- Video frame similarity.
- Audio fingerprinting.
- More advanced scoring.
- Stretch goal: metadata-based date renaming.
- Optional and not essential: `--lowercase` option for the metadata renamer.
- Qt6 review interface.
## 11. Architectural Recommendations

1. JSON is the public interface between tools. Modules should be independently executable and avoid coupling through internal C++ objects.
1. A shared file-identity and transaction system is essential to avoid inconsistent references when files are moved or renamed.
1. The recommendation engine must be explainable: every keep/move decision should include a score, confidence, and human-readable reasons.
This architecture should scale to large archives and remain extensible as new file formats and detection techniques are added.

## 12. Decisions Before Implementation

Settle these choices before implementation, or use the suggested defaults:

| Decision | Recommended default |
| --- | --- |
| Target platform | Linux first (Ubuntu / Linux Mint) |
| User interface | CLI engine first; Qt6 GUI later |
| Media support | Images, videos, audio, documents |
| Duplicate handling | Always move candidates to review; never auto-delete |
| Implementation | C++ plus future Qt6 interface |

### Recommended starting configuration

Linux, C++ with a future Qt6 interface, JSON-based module communication, and conservative file relocation. This provides a robust foundation while keeping the system extensible.

### 13. High-Scale Storage Migration Plan (JSON Manifests → LMDB Catalog)

> **Status:** Planned migration (supersedes monolithic JSON manifests as the primary runtime store between tools while retaining JSON/NDJSON for config, export, reports, and interoperability).

#### 13.1 Problem Statement & Current Bottlenecks

The current JSON-manifest contract (`nlohmann::json` DOM trees) works for small test runs but breaks down at tens of thousands to millions of files:

| Component | Current Bottleneck | Impact at 100k–1M+ Files |
| --- | --- | --- |
| All C++ tools | Full-file `nlohmann::json` DOM parse/serialize on every invocation | Multi-GB RAM spikes; minutes spent parsing/writing JSON before doing real work |
| `tools/metadata_extractor.cpp` | Embeds full raw `exiftool` and `ffprobe` JSON objects inside every record in `file_metadata.json`; single `timeout 590 exiftool` batch using hardcoded `/tmp/filededup_exif_args.txt`; sequential `ffprobe` calls | 5–20× manifest bloat, timeout failures on large batches, slow single-threaded media probing, no incremental resume |
| `core/duplicate_detector_engine.cpp` | Copies every metadata entry into `unordered_map<string, json>` and again into `FileRecord::meta_record`; calls `fs::exists` + `fs::weakly_canonical` per file to validate ephemeral `file_id`; O(M²) pairwise comparisons for image/video/audio | Double DOM memory usage, heavy syscall overhead, quadratic scaling on large media sets |
| `tools/duplicate_evaluator.cpp` | `getmeta()` linearly scans `mj["files"]` for every member of every group (twice) | O(N × G) runtime even when only duplicate groups need scoring |
| `tools/scanner.cpp`, `file_organizer.cpp`, `file_renamer.cpp`, `reporter.cpp` | Ephemeral sequential `file_id` (`file_000001`), no persistent index, no incremental/resumable state, full manifest reload to act on subsets | Cannot skip unchanged files, resume after interruption, or run fast indexed rollback/summary queries |

#### 13.2 Format Evaluation & Decision

| Option | Random Lookup | Updates / Resume | Memory Footprint | Tooling / Ecosystem | Verdict |
| --- | --- | --- | --- | --- | --- |
| **LMDB (mmap B+tree)** | Fastest (zero-copy mmap; 2.6–3.5× faster than SQLite on 1M path/hash lookups) | ACID single-writer MVCC transactions, crash-safe | OS-managed page cache (no heap DOM) | `liblmdb-dev` (`0.9.31`) and `python3-lmdb` (`1.4.1`) installed; manual secondary DBIs | **Selected primary catalog (`filededup.lmdb/`)** |
| SQLite (WAL mode) | Fast (B-tree indexes, native SQL & prefix `LIKE`) | ACID transactions, partial updates, crash-safe | Bounded (page cache) | Zero-dep Python `sqlite3`, native Qt6 `QSQLITE`; slower point lookups & builds than LMDB | Strong alternative if folder-prefix queries/SQL are prioritized |
| NDJSON (JSON Lines) | None (full scan) | Append-only | Low (streaming) | Trivial everywhere | Use only for streaming interchange / exports |
| Parquet / DuckDB | Good analytical scans | Weak OLTP point updates (rename/move/status) | Low | Heavier dependency | Optional future export format |
| RocksDB | Very fast KV | Good | Low | Heavy C++ build dependency, multi-file compaction | Rejected for complexity |

**Local benchmark summary (1,000,000 rows, `g++ -O2`, `tmpfs`, 10% paths >511 B, 10% duplicate `sha256`):**
- Path lookup (normal): **LMDB `0.0026 ms/op`** vs. SQLite `0.0066 ms/op` (2.6× faster)
- Path lookup (long >511 B): **LMDB `0.0028 ms/op`** vs. SQLite `0.0086 ms/op` (3.1× faster)
- `sha256` lookup: **LMDB `0.0012 ms/op`** vs. SQLite `0.0041 ms/op` (3.5× faster)
- Build time (incl. indexes): **LMDB `3.39 s`** vs. SQLite `3.80 s`; File size: LMDB `336.8 MiB` vs. SQLite `297.1 MiB`
- Open + init: **LMDB `0.04 ms`** vs. SQLite `0.18 ms` (vs. `~1,030 ms` JSON DOM parse at just 100k rows)

**Decision:** Adopt an **LMDB environment directory** (default: `filededup.lmdb/`, containing `data.mdb` and `lock.mdb`) as the shared inter-tool storage contract, keeping JSON for:
- Configuration (`config/scoring_rules.json`)
- Human-readable summaries, schemas, and `--export-json` / `--export-jsonl` output
- Backward-compatible `--import-json` during the transition period

#### 13.3 Target Architecture & Data Flow

```
scanner ──────────┐
metadata_extractor┼──►  filededup.lmdb/ (LMDB)  ◄──►  catalog_store (core C++ wrapper)
duplicate_detector┤       │  ├── meta          (schema_version, next_file_id, stats)
duplicate_evaluator       │  ├── files         (uint64 file_id -> FileRecord + full path)
file_organizer ───┤       │  ├── metadata      (uint64 file_id -> hot MediaMetadata)
file_renamer ─────┤       │  ├── metadata_raw  (uint64 file_id -> optional compressed blob)
reporter ─────────┘       │  ├── fingerprints  (uint64 file_id -> video frames + audio fp)
                          │  ├── by_path       (32B SHA-256(path) -> DUPSORT uint64 file_id)
                          │  ├── by_sha256     (32B content SHA-256 -> DUPSORT uint64 file_id)
                          │  ├── by_partial    (32B partial SHA-256 -> DUPSORT uint64 file_id)
                          │  ├── by_size       (uint64 size_bytes -> DUPSORT uint64 file_id)
                          │  ├── by_dev_inode  (16B dev+inode -> DUPSORT uint64 file_id)
                          │  ├── by_meta_state (1B state -> DUPSORT uint64 file_id)
                          │  ├── by_duration   (double -> DUPSORT uint64 file_id)
                          │  ├── dup_groups    (uint64 group_id -> group record + members)
                          │  ├── recs          (uint64 group_id -> recommendation + scores)
                          │  ├── operations    (uint64 op_id -> audit / rollback entry)
                          │  └── errors        (uint64 err_id -> structured error record)
                          └──► optional --export-json / --export-jsonl
```

Key design rules:
- **Hot/cold separation:** Typed, frequently read fields (`width`, `height`, `duration_seconds`, `date_time_original`, codecs, bitrate, sample rate, title/artist/album, category, size, hash) live in compact binary structs in `metadata` / `files`. Raw `exiftool`/`ffprobe` payloads go into an optional `metadata_raw` DBI (disabled by default, optionally compressed with zstd/zlib) so downstream tools never touch raw blobs.
- **Working around LMDB's 511-byte key limit (`MDB_MAXKEYSIZE`):**
  - Default `mdb_env_get_maxkeysize()` is **511 bytes** on this build, which applies **only to keys** and to **values inside `MDB_DUPSORT` DBIs** (`MDB_BAD_VALSIZE` if exceeded). Normal (non-`MDB_DUPSORT`) values support up to **`0xffffffff` bytes (~4 GiB)**.
  - Never key directly on variable-length strings such as `path` (Linux `PATH_MAX = 4096`) or media tags (`title`/`artist`/`album`).
  - Use **`uint64_t file_id`** (`MDB_INTEGERKEY`) as the primary key across `files`, `metadata`, `metadata_raw`, and `fingerprints`.
  - Index `path` via **`SHA-256(path)` (32 bytes)** (or a fast non-cryptographic 64/128-bit hash such as xxHash if benchmarked later) in `by_path` (`MDB_DUPSORT | MDB_DUPFIXED | MDB_INTEGERDUP` of 8-byte `file_id`s), and always verify exact `path` equality against `files[file_id]` on lookup.
  - Index `content_sha256` directly by its **32-byte raw digest** in `by_sha256` (`MDB_DUPSORT | MDB_DUPFIXED | MDB_INTEGERDUP` of 8-byte `file_id`s).
  - Restrict every `MDB_DUPSORT` DBI strictly to fixed 8-byte `file_id` values (`MDB_DUPFIXED | MDB_INTEGERDUP`).
- **Dual lookup contract:** Every scanned/extracted file records both its full `path` and its content `sha256` so callers can look up metadata by either **path** (unique, 0 or 1 record after exact-path verification) or **content hash** (non-unique, returns all duplicate `file_id` records).
- **Map-size management:** Open LMDB with a generous sparse virtual address map (e.g. `1 GiB` initial on 64-bit Linux — unused pages do not consume disk/RAM), catch `MDB_MAP_FULL` on write transactions, abort, grow `mdb_env_set_mapsize()` (e.g. `2×`), and retry the batch transaction.
- **Concurrency & batching:** Worker threads perform filesystem I/O, hashing, and media decoding in parallel and push updates to a single writer thread that commits chunks of ~1,000–5,000 records per write transaction. Multiple reader processes/threads can read concurrently lock-free via MVCC.

#### 13.4 Proposed LMDB Named Sub-Database Schema (v2.0)

`mdb_env_set_maxdbs(env, 32)` (leaves headroom for future indexes).

| Sub-DB (`dbi`) | Flags | Key Format | Value Format | Purpose |
| --- | --- | --- | --- | --- |
| `meta` | default | ASCII string (`"schema_version"`, `"next_file_id"`, `"next_group_id"`, `"next_op_id"`, `"next_err_id"`) | Small scalar / UTF-8 string | Versioning, monotonic ID counters, workflow metadata |
| `files` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Packed `FileRecord` header (`size_bytes`, `device_id`, `inode`, `mtime_ns`, `ctime_ns`, `permissions`, `category`, `scan_status`, `metadata_state`, `hash_state`, `full_sha256[32]`, `partial_sha256[32]`, `phash`, `dhash`, `path_len`) + UTF-8 `path` bytes (supports up to ~4 GiB) | Primary file record, hashes, incremental state |
| `metadata` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Versioned binary `MediaMetadata` (`width`, `height`, `duration_seconds`, `frame_rate`, `audio_bitrate`, `sample_rate`, `non_null_field_count`, `total_field_count`, `raw_source`, `date_timezone_status`, plus length-prefixed UTF-8 strings: `date_time_original`, `video_codec`, `audio_codec`, `camera_make`, `camera_model`, `title`, `artist`, `album`, `author`) | Compact hot metadata record |
| `metadata_raw` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Optional compressed `exif` + `ffprobe` payload (only written with `--store-raw-metadata`) | Cold raw provenance |
| `fingerprints` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Packed frame `uint64_t` pHashes + audio fingerprint vector | Cached video/audio similarity features |
| `by_path` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B `SHA-256(path)` | 8 B `uint64_t file_id` | Exact path lookup (handles `PATH_MAX = 4096` safely) |
| `by_sha256` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B raw `full_sha256` | 8 B `uint64_t file_id` | Exact content-hash lookup & duplicate grouping |
| `by_partial` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B raw `partial_sha256` | 8 B `uint64_t file_id` | Prefilter buckets for large same-size files |
| `by_size` | `MDB_INTEGERKEY \| MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | `uint64_t size_bytes` (8 B) | 8 B `uint64_t file_id` | Fast exact-duplicate size grouping & zero-byte lookup (`size == 0`) |
| `by_dev_inode` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 16 B `(device_id, inode)` | 8 B `uint64_t file_id` | Incremental scan rename/move tracking |
| `by_meta_state` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 1 B enum (`pending`, `done`, `error`, `skipped`) | 8 B `uint64_t file_id` | Resumable chunked metadata extraction |
| `by_duration` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 8 B IEEE-754 order-preserving key (or integer milliseconds `uint64_t` with `MDB_INTEGERKEY`) | 8 B `uint64_t file_id` | Sliding-window range scan for video/audio similarity |
| `dup_groups` | `MDB_INTEGERKEY` | `uint64_t group_id` (8 B) | Packed group metadata (`detection_type`, `confidence`, `auto_move_eligible`, `similarity_score`, `matching_algorithm`, member `file_id[]`, optional small `details_json`) | Duplicate detector output |
| `recs` | `MDB_INTEGERKEY` | `uint64_t group_id` (8 B) | Packed recommendation (`keep_file_id`, `decision`, per-member `(file_id, action, score)[]`, `reasons[]`) | Evaluator output |
| `operations` | `MDB_INTEGERKEY` | `uint64_t op_id` (8 B) | Packed audit entry (`workflow`, `file_id`, `status`, `created_at_ns`, `old_path`, `new_path`, `reason`) | Transactional organize/rename/rollback log |
| `errors` | `MDB_INTEGERKEY` | `uint64_t err_id` (8 B) | Packed error entry (`tool`, `file_id`, `stage`, `created_at_ns`, `path`, `message`) | Structured error log |

*Primary metadata lookup flows:*
- **Lookup by `path`:**
  1. Compute `path_hash = SHA-256(path)` (32 bytes).
  2. Cursor `MDB_SET_KEY` on `by_path[path_hash]`; iterate `MDB_NEXT_DUP` if multiple entries exist.
  3. Read `files[file_id]` and confirm `stored_path == path` (handles arbitrary path lengths and prevents hash collisions).
  4. Read `metadata[file_id]` directly via `MDB_INTEGERKEY`.
- **Lookup by `sha256`:**
  1. Decode 64-char hex input (if CLI) to 32-byte raw digest.
  2. Cursor `MDB_SET_KEY` on `by_sha256[digest]`; iterate all `MDB_NEXT_DUP` `file_id`s.
  3. For each matching `file_id`, fetch `files[file_id]` and `metadata[file_id]` directly via `MDB_INTEGERKEY`.

*Secondary-index maintenance invariant:* All mutations (`insert_file`, `update_path`, `set_sha256`, `set_meta_state`, `delete_file`) go through `core/catalog_store` helper methods inside a **single write transaction** so secondary DBIs (`by_path`, `by_sha256`, `by_size`, `by_meta_state`, etc.) never drift out of sync with `files`.

*Note on folder-prefix queries:* Because `by_path` hashes the path, alphabetical folder-prefix lookups (`WHERE path LIKE '/photos/2024/%'`) cannot use `by_path` directly; they either scan `files` (fast in LMDB: ~32 ms for 1M hot records) or can use an optional directory-ID mapping table if needed later.

#### 13.5 Companion Algorithmic & I/O Improvements

Migrating storage alone won't eliminate non-JSON bottlenecks at 1M+ files; pair the DB migration with:
1. **Batched, resumable `metadata_extractor`:**
   - Pull pending `file_id`s from `by_meta_state[pending]` in chunks (e.g. 500–2,000 files).
   - Use unique temp argfiles (or `cpp_exiftool` persistent stay-open pipe, already in `third_party/cpp_exiftool/`) instead of hardcoded `/tmp/filededup_exif_args.txt` and single `timeout 590 exiftool`.
   - Parallelize `ffprobe` via a bounded thread pool; write results back via a single LMDB writer thread in batched transactions (moving each `file_id` from `by_meta_state[pending]` → `by_meta_state[done|error]`).
   - Make raw EXIF/ffprobe storage opt-in (`--store-raw-metadata`).
2. **Sub-quadratic similarity search in `duplicate_detector`:**
   - Exact duplicates read directly from `by_size` buckets (size > 0, count ≥ 2), updating `by_partial` and `by_sha256` incrementally.
   - Replace O(M²) image comparisons with **multi-index hashing** (split 64-bit pHash into 4 × 16-bit bands) or a BK-tree.
   - Replace O(M²) video/audio candidate scans with range cursor scans on `by_duration` (integer milliseconds + `MDB_SET_RANGE`).
   - Cache `partial_sha256`, `full_sha256`, `phash`, `dhash`, and `fingerprints` in LMDB so reruns only compute deltas for new/modified files.
   - Eliminate `fs::weakly_canonical` cross-checks once `file_id` comes from the single LMDB catalog.
3. **Indexed evaluation, actions & reporting:**
   - `duplicate_evaluator`: iterate `dup_groups` and fetch each member's `files[file_id]` + `metadata[file_id]` directly via `MDB_INTEGERKEY` (O(1) per member instead of O(N) scan).
   - `file_organizer` / `file_renamer`: read zero-byte files from `by_size[0]` and move targets from `recs`; update `files.path` + `by_path` and append to `operations` in the same LMDB write transaction so rollback and resume are exact.
   - `reporter`: stream compact cursors over `files`, `dup_groups`, `recs`, `operations`, and `errors` (or read maintained counters from `meta`).

#### 13.6 Phased Migration Strategy

Keep existing JSON tests and CLI workflows working throughout migration until cutover is verified.

| Phase | Scope | Key Deliverables | Exit Criteria |
| --- | --- | --- | --- |
| **M0 — Dependency & Core Store** | Link system LMDB (`find_package(PkgConfig)` / `lmdb.h` + `-llmdb`; already installed at `0.9.31` with `python3-lmdb 1.4.1`). Create `core/catalog_store.{hpp,cpp}` wrapping env setup, map-size growth (`MDB_MAP_FULL` retry), binary record codecs (with version headers), atomic secondary-index updates, and path/hash lookup APIs. | `catalog_store` static library + unit tests covering CRUD, `>511 B` paths, duplicate `sha256` entries, `MDB_MAP_FULL` auto-grow, and crash/rollback semantics | Compiles cleanly with CMake; unit tests pass |
| **M1 — Scanner & Metadata Extractor** | Add `--db <path>` (default `filededup.lmdb`) to `scanner` and `metadata_extractor`, keeping `--export-json` / legacy JSON mode. Populate `full_sha256` content hashes (via `core/hashing`, reused when already cached, optional `--hash` / `--no-hash` toggle) and index `by_path` + `by_sha256`. Implement incremental `(device_id, inode, size_bytes, mtime_ns)` diffing, chunked `exiftool` batches via persistent pipe/chunk files, parallel `ffprobe`, and opt-in `--store-raw-metadata`. Add `tools/json_to_db` for migrating legacy manifests. | Resumable `scanner` & `metadata_extractor` writing to `filededup.lmdb` with `sha256` + `path` | Re-running on unchanged tree finishes in near-zero extraction time; killing mid-run resumes from `by_meta_state[pending]`; metadata is queryable by both `path` (including >511 B) and `sha256` |
| **M2 — Duplicate Detector** | Add `DuplicateDetectorEngine::run(CatalogStore&, DetectorConfig)` alongside existing JSON overload. Reuse/persist `by_size`, `by_partial`, `by_sha256`, `phash`/`dhash`, and `fingerprints`. Add multi-index hashing for images and `by_duration` range-window matching for video/audio. | DB-backed `duplicate_detector` | Matches exact/similar group output of existing `test_duplicates`; measurable speedup & bounded RAM on 10k–100k synthetic dataset |
| **M3 — Evaluator, Organizer, Renamer, Reporter** | Migrate remaining tools to read/write `filededup.lmdb` using `MDB_INTEGERKEY` lookups and transactional `operations` records. Update `tools/display_metadata.py` with `--db filededup.lmdb` (via installed `lmdb 1.4.1`, paginated `--limit`/`--offset`, plus `--path` and `--sha256` lookup flags). Add `--export-json` / `--export-jsonl` for audit reports. | All 7 C++ tools + Python helper reading/writing `filededup.lmdb` | End-to-end pipeline runs without generating intermediate `file_inventory.json` / `file_metadata.json`; existing rollback & dry-run semantics preserved |
| **M4 — Verification, Benchmarks & Cleanup** | Benchmark synthetic catalogs (10k, 100k, 1M rows) on real disk (NVMe/SSD, cold & warm cache) comparing wall time, peak RSS, and disk size (JSON vs. LMDB). Run integrity/consistency checks verifying secondary DBIs match `files`, then make LMDB the default runtime format and update `README.md`. | Benchmark report + integrity checker tool + updated `README.md` + CI tests | < 0.01 ms warm point lookups by `path` and `sha256` at 1M rows; peak RSS stays bounded regardless of raw EXIF size |

#### 13.7 Compatibility & Rollback Plan

- **Dual-mode transition:** Every migrated tool supports `--db <catalog.lmdb>` during Phases M1–M3 while keeping existing JSON flags working until M4 completes.
- **No silent data loss:** `tools/json_to_db` converts legacy `file_inventory.json` / `file_metadata.json` manifests into `filededup.lmdb`. Conversely, `--export-json` / `--export-jsonl` lets users inspect or archive results with standard JSON tools (`jq`, Python).
- **Safe default:** Raw EXIF/ffprobe blobs are excluded by default to keep `data.mdb` compact (~200–350 MiB per 1M files with full `path` + `sha256` indexes, vs. multi-GB raw JSON), with `--store-raw-metadata` available when full provenance is needed.
- **Backup/copy caveat:** Copy LMDB catalogs with `mdb_copy` (or while no writer is active) rather than naive live copying during writes, so sparse `data.mdb` stays consistent and compact.
