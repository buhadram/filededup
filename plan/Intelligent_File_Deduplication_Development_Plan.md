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

JSON is the current v1.0 contract between tools. Each tool reads an input manifest and writes an output manifest; modules should not depend on one another's internal C++ classes. **Note:** For large archives (tens of thousands to millions of files), see **Section 13 — High-Scale Storage Migration Plan** for the planned migration to a shared **SQLite (WAL mode)** catalog (`filededup.db`) while keeping JSON/NDJSON for config, exports, and audit reports.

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

Important: filesystem creation time and media capture/creation date are different concepts; store them separately.

Output: file_inventory.json

### 3.2 Tool 2 — Metadata Extractor

Purpose: extract embedded metadata to characterize files and help prioritize keep recommendations. Extraction should be read-only.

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
    "sha256": null,
    "metadata_status": "pending"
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

### 13. High-Scale Storage Migration Plan (JSON Manifests → SQLite Catalog)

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
| **SQLite (WAL mode)** | O(log N) via B-tree indexes | ACID transactions, partial updates, crash-safe | Bounded (page cache, streaming row iteration) | Single C library (`libsqlite3` / amalgamation), stdlib `sqlite3` in Python, native Qt6 SQL | **Selected primary catalog (`catalog.db`)** |
| NDJSON (JSON Lines) | None (full scan) | Append-only | Low (streaming) | Trivial everywhere | Use only for streaming interchange / exports |
| Parquet / DuckDB | Good analytical scans | Weak OLTP point updates (rename/move/status) | Low | Heavier dependency | Optional future export format |
| LMDB / RocksDB | O(log N) KV only | Good | Very low | Manual secondary indexes, no ad-hoc SQL, extra Python deps | Rejected for maintainability |
| FlatBuffers / Cap'n Proto | Needs external index | Rewrite-heavy | Very low | Codegen overhead; still needs a DB layer | Rejected as standalone store |

**Decision:** Adopt a single-file **SQLite database in WAL mode** (default: `filededup.db`) as the shared inter-tool storage contract, keeping JSON for:
- Configuration (`config/scoring_rules.json`)
- Human-readable summaries, schemas, and `--export-json` / `--export-jsonl` output
- Backward-compatible `--import-json` during the transition period

#### 13.3 Target Architecture & Data Flow

```
scanner ──────────┐
metadata_extractor┼──►  filededup.db (SQLite, WAL mode)  ◄──►  catalog_store (core C++ wrapper)
duplicate_detector┤       │  ├── files (indexed hot cols)
duplicate_evaluator       │  ├── hashes & fingerprints
file_organizer ───┤       │  ├── metadata_norm (typed hot cols)
file_renamer ─────┤       │  ├── metadata_raw (optional, compressed BLOB)
reporter ─────────┘       │  ├── duplicate_groups & members
                          │  ├── recommendations & scores
                          │  └── operations (audit + rollback)
                          └──► optional --export-json / --export-jsonl
```

Key design rules:
- **Hot/cold separation:** Typed, frequently queried columns (`width`, `height`, `duration_seconds`, `date_time_original`, codecs, bitrate, sample rate, title/artist/album, category, size, hash) live in indexed relational tables. Raw `exiftool`/`ffprobe` payloads go into an optional `metadata_raw` table (disabled by default or compressed, e.g. zstd/zlib) so downstream tools never touch raw blobs.
- **Stable file identity:** `file_id INTEGER PRIMARY KEY` with unique `path` and `(device_id, inode)` index. Incremental scans skip hashing/metadata extraction when `size_bytes` and `mtime_ns` are unchanged.
- **Chunked transactions:** Batch inserts/updates in transactions of ~1,000–5,000 rows (`BEGIN`/`COMMIT`) instead of single-file commits or giant monolithic writes.
- **Schema versioning:** `schema_meta(key TEXT PRIMARY KEY, value TEXT)` stores `schema_version`, workflow metadata, and migration history.
- **Conscious concurrency:** SQLite uses `PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA busy_timeout=30000;`. Worker threads do I/O, hashing, and decoding in parallel, then push results through a single writer queue/transaction batcher to avoid write-lock contention.

#### 13.4 Proposed SQLite Schema (v2.0)

```sql
CREATE TABLE schema_meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

CREATE TABLE files (
    file_id        INTEGER PRIMARY KEY,
    path           TEXT NOT NULL UNIQUE,
    filename       TEXT NOT NULL,
    extension      TEXT NOT NULL,          -- lowercase
    category       TEXT NOT NULL,          -- image|video|audio|document|other
    size_bytes     INTEGER NOT NULL,
    device_id      INTEGER,
    inode          INTEGER,
    mtime_ns       INTEGER,
    ctime_ns       INTEGER,
    permissions    INTEGER,
    scan_run_id    INTEGER,
    scan_status    TEXT NOT NULL DEFAULT 'active',  -- active|missing|moved
    metadata_state TEXT NOT NULL DEFAULT 'pending', -- pending|done|error|skipped
    hash_state     TEXT NOT NULL DEFAULT 'pending'  -- pending|partial|full|error
);
CREATE INDEX idx_files_size       ON files(size_bytes) WHERE scan_status = 'active';
CREATE INDEX idx_files_category   ON files(category)   WHERE scan_status = 'active';
CREATE INDEX idx_files_dev_inode  ON files(device_id, inode);
CREATE INDEX idx_files_meta_state ON files(metadata_state);

CREATE TABLE file_hashes (
    file_id        INTEGER PRIMARY KEY REFERENCES files(file_id) ON DELETE CASCADE,
    partial_sha256 BLOB,                   -- 32 bytes raw digest (not 64-byte hex)
    full_sha256    BLOB,                   -- 32 bytes raw digest
    phash          INTEGER,                -- 64-bit perceptual hash
    dhash          INTEGER,                -- 64-bit gradient hash
    hashed_at_ns   INTEGER
);
CREATE INDEX idx_hashes_partial ON file_hashes(partial_sha256) WHERE partial_sha256 IS NOT NULL;
CREATE INDEX idx_hashes_full    ON file_hashes(full_sha256)    WHERE full_sha256 IS NOT NULL;

CREATE TABLE media_metadata (
    file_id              INTEGER PRIMARY KEY REFERENCES files(file_id) ON DELETE CASCADE,
    width                INTEGER,
    height               INTEGER,
    duration_seconds     REAL,
    frame_rate           REAL,
    video_codec          TEXT,
    audio_codec          TEXT,
    audio_bitrate        INTEGER,
    sample_rate          INTEGER,
    date_time_original   TEXT,
    date_timezone_status TEXT,
    camera_make          TEXT,
    camera_model         TEXT,
    title                TEXT,
    artist               TEXT,
    album                TEXT,
    author               TEXT,
    non_null_field_count INTEGER NOT NULL DEFAULT 0,
    total_field_count    INTEGER NOT NULL DEFAULT 0,
    raw_source           TEXT              -- exiftool|ffprobe|both|none
);
CREATE INDEX idx_meta_date     ON media_metadata(date_time_original);
CREATE INDEX idx_meta_duration ON media_metadata(duration_seconds) WHERE duration_seconds IS NOT NULL;
CREATE INDEX idx_meta_title    ON media_metadata(title)            WHERE title IS NOT NULL;

-- Optional cold store (only populated with --store-raw-metadata)
CREATE TABLE metadata_raw (
    file_id       INTEGER PRIMARY KEY REFERENCES files(file_id) ON DELETE CASCADE,
    exif_blob     BLOB,                    -- optional compressed JSON
    ffprobe_blob  BLOB                     -- optional compressed JSON
);

-- Precomputed similarity features for incremental video/audio matching
CREATE TABLE media_fingerprints (
    file_id        INTEGER PRIMARY KEY REFERENCES files(file_id) ON DELETE CASCADE,
    frame_phashes  BLOB,                   -- packed N × uint64_t
    audio_fp       BLOB,                   -- packed fingerprint vector
    extracted_at   INTEGER
);

CREATE TABLE duplicate_groups (
    group_id           INTEGER PRIMARY KEY,
    detection_type     TEXT NOT NULL,      -- exact|similar_image|similar_video|similar_audio
    matching_algorithm TEXT NOT NULL,
    confidence         TEXT NOT NULL,      -- exact|similar
    auto_move_eligible INTEGER NOT NULL,   -- 0|1
    similarity_score   REAL,
    details_json       TEXT                -- small summary JSON per group only
);

CREATE TABLE duplicate_group_members (
    group_id INTEGER NOT NULL REFERENCES duplicate_groups(group_id) ON DELETE CASCADE,
    file_id  INTEGER NOT NULL REFERENCES files(file_id) ON DELETE CASCADE,
    PRIMARY KEY (group_id, file_id)
);
CREATE INDEX idx_dgm_file ON duplicate_group_members(file_id);

CREATE TABLE recommendations (
    group_id      INTEGER PRIMARY KEY REFERENCES duplicate_groups(group_id) ON DELETE CASCADE,
    keep_file_id  INTEGER NOT NULL REFERENCES files(file_id),
    decision      TEXT NOT NULL,           -- DUPLICATE|POSSIBLE_DUPLICATE|REVIEW
    reasons_json  TEXT NOT NULL            -- small array of strings
);

CREATE TABLE recommendation_scores (
    group_id INTEGER NOT NULL REFERENCES recommendations(group_id) ON DELETE CASCADE,
    file_id  INTEGER NOT NULL REFERENCES files(file_id),
    action   TEXT NOT NULL,                -- keep|move|review
    score    INTEGER NOT NULL,
    PRIMARY KEY (group_id, file_id)
);

CREATE TABLE operations (
    op_id      INTEGER PRIMARY KEY,
    workflow   TEXT NOT NULL,              -- organize|rename|rollback
    file_id    INTEGER REFERENCES files(file_id),
    status     TEXT NOT NULL,              -- planned|moved|renamed|skipped|failed
    old_path   TEXT,
    new_path   TEXT,
    reason     TEXT,
    created_at TEXT NOT NULL
);
CREATE INDEX idx_ops_status   ON operations(workflow, status);
CREATE INDEX idx_ops_file_id  ON operations(file_id);

CREATE TABLE errors (
    error_id   INTEGER PRIMARY KEY,
    tool       TEXT NOT NULL,
    file_id    INTEGER,
    path       TEXT,
    stage      TEXT NOT NULL,
    message    TEXT NOT NULL,
    created_at TEXT NOT NULL
);
```

*Storage efficiency notes:*
- Storing SHA-256 digests as 32-byte `BLOB`s cuts digest size in half vs. hex strings.
- Storing `phash`/`dhash` as 64-bit `INTEGER`s eliminates hex conversion and enables fast bitwise operations.
- Precomputing `non_null_field_count` / `total_field_count` removes the need for `duplicate_evaluator` to parse raw metadata objects.

#### 13.5 Companion Algorithmic & I/O Improvements

Migrating storage alone won't eliminate non-JSON bottlenecks at 1M+ files; pair the DB migration with:
1. **Batched, resumable `metadata_extractor`:**
   - Query `SELECT file_id, path, category FROM files WHERE metadata_state = 'pending' LIMIT ?` in chunks (e.g. 500–2,000 files).
   - Use unique temp argfiles (or `cpp_exiftool` persistent stay-open pipe, which is already in `third_party/cpp_exiftool/`) instead of hardcoded `/tmp/filededup_exif_args.txt` and single `timeout 590 exiftool`.
   - Parallelize `ffprobe` via a bounded thread pool; write results back via a single SQLite writer thread in batched transactions.
   - Make raw EXIF/ffprobe storage opt-in (`--store-raw-metadata`).
2. **Sub-quadratic similarity search in `duplicate_detector`:**
   - Replace O(M²) image comparisons with **multi-index hashing** (split 64-bit pHash into 4 × 16-bit bands to find candidates within Hamming distance threshold) or a BK-tree.
   - Replace O(M²) video/audio candidate scans with `ORDER BY duration_seconds` sliding-window lookup using `idx_meta_duration` (and `idx_meta_title` for audio metadata matches).
   - Cache `partial_sha256`, `full_sha256`, `phash`, `dhash`, and `media_fingerprints` in SQLite so reruns only compute deltas for new/modified files.
   - Eliminate `fs::weakly_canonical` cross-checks once `file_id` comes from the single catalog DB.
3. **Streaming / indexed evaluation & reporting:**
   - `duplicate_evaluator`: join `duplicate_group_members` with `files` and `media_metadata` per group (O(1) PK lookup instead of O(N) scan).
   - `file_organizer` / `file_renamer`: query only actionable rows (`WHERE action = 'move'`, `WHERE size_bytes = 0`, `WHERE date_time_original IS NOT NULL`), update `files.path` and insert into `operations` transactionally so rollback and resume are exact.
   - `reporter`: replace full-file parsing with SQL aggregate queries (`COUNT(*)`, `GROUP BY`, `SUM(size_bytes)` for recoverable space).

#### 13.6 Phased Migration Strategy

Keep existing JSON tests and CLI workflows working throughout migration until cutover is verified.

| Phase | Scope | Key Deliverables | Exit Criteria |
| --- | --- | --- | --- |
| **M0 — Dependency & Core Store** | Add SQLite dependency (`find_package(SQLite3)` with vendored `sqlite3.c` amalgamation fallback in `third_party/sqlite3` since `libsqlite3-dev` may not be installed by default). Create `core/catalog_store.{hpp,cpp}` wrapping schema creation, migrations, prepared statements, WAL pragmas, and batched writers. | `catalog_store` static library + unit tests covering CRUD, WAL concurrency, migrations, and rollback | Compiles cleanly with CMake; unit tests pass |
| **M1 — Scanner & Metadata Extractor** | Add `--db <path>` (or make SQLite default with `--export-json` fallback) to `scanner` and `metadata_extractor`. Implement incremental `(device_id, inode, size_bytes, mtime_ns)` diffing, chunked `exiftool` batches via persistent pipe/chunk files, parallel `ffprobe`, and opt-in `--store-raw-metadata`. Add a `json_to_db` / `--import-json` helper for migrating existing manifests. | Resumable `scanner` & `metadata_extractor` writing to `filededup.db` | Re-running on unchanged tree finishes in near-zero extraction time; killing mid-run resumes from pending rows |
| **M2 — Duplicate Detector** | Add `DuplicateDetectorEngine::run(CatalogStore&, DetectorConfig)` alongside existing JSON overload. Persist/reuse `file_hashes` and `media_fingerprints`. Add multi-index hashing for images and sorted duration-window matching for video/audio. | DB-backed `duplicate_detector` | Matches exact/similar group output of existing `test_duplicates`; measurable speedup & bounded RAM on 10k–100k synthetic dataset |
| **M3 — Evaluator, Organizer, Renamer, Reporter** | Migrate remaining tools to query/update `filededup.db` using indexed joins and transactional `operations` records. Add `tools/display_metadata.py --db filededup.db` (stdlib `sqlite3`, paginated `--limit`/`--offset`). Add `--export-json` / `--export-jsonl` for audit reports. | All 7 C++ tools + Python helper reading/writing `filededup.db` | End-to-end pipeline runs without generating intermediate `file_inventory.json` / `file_metadata.json`; existing rollback & dry-run semantics preserved |
| **M4 — Verification, Benchmarks & Cleanup** | Benchmark synthetic catalogs (10k, 100k, 1M rows) comparing wall time, peak RSS, and disk size (JSON vs. SQLite). Run schema/compatibility checks, then deprecate monolithic JSON as the default runtime format while keeping export/import flags documented in `README.md`. | Benchmark report + updated `README.md` + CI tests | < 2s startup/query time for evaluator & reporter at 1M rows; peak RSS stays bounded regardless of raw EXIF size |

#### 13.7 Compatibility & Rollback Plan

- **Dual-mode transition:** Every migrated tool supports `--db <catalog.db>` during Phases M1–M3 while keeping existing JSON flags working until M4 completes.
- **No silent data loss:** `tools/json_to_db` converts legacy `file_inventory.json` / `file_metadata.json` manifests into `filededup.db`. Conversely, `--export-json` / `--export-jsonl` lets users inspect or archive results with standard JSON tools (`jq`, Python).
- **Safe default:** Raw EXIF/ffprobe blobs are excluded by default to keep `filededup.db` compact (~300–600 bytes/file vs. multi-KB JSON per file — roughly 300–600 MB per 1M files), with `--store-raw-metadata` available when full provenance is needed.
