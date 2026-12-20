# Intelligent File Deduplication & Metadata-Based File Management

Software Development Plan | LMDB default catalog with selectable JSON interfaces

## 1. Project Overview

Develop a modular set of file-management tools designed to scan, analyze, identify, classify, and manage duplicate files across one or more directories. The system should go beyond simple duplicate detection by recommending which file to retain based on file characteristics, metadata completeness, media quality, file size, timestamps, and configurable rules.

- Identify exact duplicate files.
- Identify potential duplicate media files, including files with different names or encodings.
- Recommend the best file to retain using configurable scoring criteria.
- Move duplicate candidates to a designated review directory instead of deleting them.
- Use any optimized and efficient disk I/O
- Use bounded parallel tasks or worker threads for scanning, hashing, and similarity comparisons, with the worker count defaulting to the number of detected CPU cores.
- Identify zero-byte files and move them to a separate directory.
- Rename files using embedded capture/creation dates by default; allow an explicit alternate date source.
- Optionally convert renamed filenames to lowercase, controlled by a command-line argument (default: preserve original case).
- Files without a usable date from the selected source are not renamed automatically; write a rename suggestion for review.
- Maintain a complete audit trail and support rollback where practical.
## 2. Proposed Architecture

The system consists of independent tools connected through a shared LMDB catalog by default. Each tool can be developed, tested, and executed independently while maintaining a consistent workflow. Every tool defaults to LMDB and must open the existing catalog without creating it. If the catalog is missing or invalid, the tool exits with a clear error; users initialize it explicitly before running tools. JSON remains a supported alternative selected with `--storage json`; existing JSON implementations remain available and maintained, but are not invoked by default.

| Tool | Responsibility |
| --- | --- |
| Tool 1 — File Scanner | Scan directories and collect file information. |
| Tool 2 — Metadata Extractor | Extract metadata from images, videos, audio, and documents. |
| Tool 3 — Duplicate Detector | Find exact and potential duplicates. |
| Tool 4 — Duplicate Evaluator | Score duplicate candidates and recommend files to keep. |
| Tool 5 — File Organizer | Move duplicate candidates and zero-byte files to review folders. |
| Tool 6 — File Renamer | Rename files using embedded creation dates; optionally lowercase names via an argument. |
| Tool 7 — Audit / Reporter | Generate reports and operation history. |

LMDB is the default inter-tool contract, accessed through the shared catalog API. Select `--storage json` to use the retained JSON manifest workflow. Modules should not depend on one another's internal C++ classes. JSON/NDJSON remain available for configuration, imports, exports, reports, and standalone interchange.

All scanner, metadata, duplicate, evaluator, organizer, renamer, reporter, and metadata-display tools default to `--storage lmdb` and `--db filededup.lmdb`. In LMDB mode, tools check that the catalog directory and required LMDB files exist and can be opened; they must not silently create an empty catalog. A missing catalog produces a clear error naming its path, explaining that explicit initialization is required, and exits nonzero. Catalog creation is reserved for the explicit `filededup catalog init --db <path>` command and import/migration commands whose purpose is to create a catalog. `--storage json` invokes the retained JSON implementation and its existing manifest arguments.

Creation date: for media files, first try to extract dates from embedded metadata (for example EXIF, XMP, and MP4/MKV container atoms). Filesystem timestamps may be recorded separately for reporting or scoring, but must not be treated as embedded dates or used by the renamer. Use suitable libraries where practical; otherwise invoke tools such as ExifTool or FFprobe as subprocesses (popen). Do not require compiling or linking these standalone tools into the application.

### Parallel execution and thread-safety policy

Scanning, content hashing, and image/video/audio similarity comparisons must use bounded parallel tasks or a shared worker-thread pool whenever independent work is available. Directory traversal and per-file filesystem metadata collection may be divided into scan tasks; independent files may be hashed concurrently; and similarity work may be partitioned by candidate bucket or unique candidate pair. Each pair must be evaluated only once, and results must be merged deterministically so output does not depend on thread scheduling.

All tools using parallel work must detect the number of available logical CPU cores at runtime in code. On Linux, use `std::thread::hardware_concurrency()` together with the process CPU affinity (for example `sched_getaffinity()`) so container and `taskset` restrictions are respected; use the platform equivalent on other supported systems. The default worker-thread count is the detected available core count. If detection fails or returns zero, fall back to one worker and emit a diagnostic. Provide a common `--threads <N>` override for positive integer values; `--threads 1` must provide a deterministic sequential execution path. Avoid nested thread pools and account for worker subprocesses such as ExifTool, FFprobe, and FFmpeg to prevent oversubscription.

Worker threads must use bounded queues for backpressure. Shared state must be immutable after publication or protected by appropriate synchronization; per-file and per-comparison failures must be captured without leaving partially updated shared state. Workers must not perform concurrent LMDB write transactions: send completed results to a single writer thread that applies bounded batch transactions. Cancellation, exceptions, and subprocess failures must stop or drain workers cleanly and propagate a nonzero tool exit status when work cannot be completed safely.

Unit tests must explicitly cover thread safety and parallel behavior. Googletest cases must compare single-threaded and multithreaded outputs for scanning, hashing, and similarity comparisons; verify CPU-count detection, affinity-aware selection, override validation, and the fallback path; and stress concurrent result collection, error handling, and catalog/index updates over repeated runs. Run these tests with multiple worker counts and deterministic output assertions. Add a ThreadSanitizer-enabled test configuration to CI and treat reported data races as failures.

## 3. Tool Specifications

### 3.1 Tool 1 — File Scanner

Purpose: recursively scan configured directories and create a file inventory.

- Scan one or multiple roots recursively.
- Collect file properties and file-system timestamps.
- Support configurable exclusions and include patterns.
- Avoid following symbolic links by default.
- Allow incremental scanning in a future version.
- Parallelize directory traversal and independent per-file metadata collection with bounded tasks according to the shared parallel execution and thread-safety policy.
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

Every metadata record must include both `path` and the file's full content hash (`sha256`, lowercase 64-char hex in JSON or 32-byte raw value in the catalog DB) so callers can look up metadata by either **path** or **file hash**. Reuse a valid upstream hash; otherwise compute SHA-256 during extraction using buffered reads via `core/hashing`. Hashing is mandatory: there is no `--no-hash` mode. If hashing fails, record an explicit error and do not mark the metadata record complete. For duplicate files sharing identical content, a hash lookup returns all matching `file_id` / `path` records. Independent SHA-256 computations must run as bounded parallel hashing tasks under the shared thread-count and thread-safety policy.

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
SHA-256 equality with equal file sizes qualifies as an exact duplicate and yields a 100% duplicate score. As a collision sanity check, compare the first 1024 bytes; if they differ, report a hash-collision/error condition and do not classify the files as exact duplicates. When the first 1024 bytes match, compare remaining bytes before any destructive-eligible classification so the exact-duplicate claim is byte-verified.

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

Parallelize independent SHA-256 hashing and image, video, and audio similarity comparisons using bounded tasks. Partition similarity candidates by bucket or unique pair, collect results through synchronized or thread-local result queues, and sort/merge them deterministically before catalog writes. Worker count, affinity-aware CPU detection, `--threads` override, sequential fallback, and thread-safety tests follow the shared parallel execution and thread-safety policy.

Output: duplicate_groups.json

### 3.4 Tool 4 — Duplicate Evaluator / Keep Recommendation Engine

Purpose: evaluate multimedia similarity groups and recommend which file to retain based on metadata and media quality. Files with equal size and SHA-256 receive a 100% duplicate score. Among byte-identical files, prefer the file with the older filesystem creation/birth time as the likely original; this is filesystem time, not the photo/audio/video capture or recording date. If filesystem creation time is unavailable or tied, use the existing review policy. If the SHA-256 and sizes match, compare the first 1024 bytes as a collision sanity check; if those differ, flag a hash-collision/error and do not move either file. If they match, verify the remaining bytes before confirming exact identity.

| Evaluation factor | Initial weight |
| --- | --- |
| Metadata completeness | 30% |
| Original capture/creation information | 20% |
| Media quality/resolution | 20% |
| File format quality | 10% |
| Information richness / file size considerations | 10% |
| Filesystem creation-time provenance | 5% |
| Filename quality | 5% |
| Total | 100% |

For multimedia similarity groups, overall score: S = sum(w_i × s_i), where S is the overall score, w_i is the factor weight, and s_i is the factor score (0–100). Weights and rules should be configurable, and media types may use different scoring profiles. Filesystem creation/birth time is a provenance signal: when two near-identical files are otherwise equivalent in content, embedded metadata, and quality, prefer the older filesystem creation time. It must not be confused with embedded media capture/recording dates or filesystem modification time. For byte-identical files, the older filesystem creation time is the explicit keep-file tie-breaker, independent of quality scoring. If the required filesystem timestamp is unavailable or cannot be compared reliably, retain the normal score-gap/manual-review behavior.

#### Illustrative duplicate-photo evaluation

| Factor | Weight | File A | File B | File C |
| --- | --- | --- | --- | --- |
| Metadata completeness | 30% | 100 | 10 | 60 |
| Original date | 20% | 100 | 0 | 80 |
| Resolution | 20% | 100 | 70 | 100 |
| Format | 10% | 100 | 80 | 80 |
| Information richness | 10% | 100 | 60 | 90 |
| Filesystem creation-time provenance | 5% | 100 | 50 | 80 |
| Filename quality | 5% | 100 | 50 | 90 |

Using the weighted-sum formula above, the rounded scores are File A 100, File B 36, and File C 80. These scores illustrate calculation only; a separate configurable confidence/score-gap policy determines whether a group is marked REVIEW or eligible for relocation.

#### Evaluator safeguards

- Prefer files with original camera/recording metadata when otherwise comparable.
- Prefer RAW originals over JPEG derivatives when the RAW file is valid and the group represents the same image.
- Prefer higher resolution when the content is otherwise equivalent.
- For audio, consider bitrate and codec, but do not assume larger files are automatically better.
- Prefer originals over transcoded derivatives when provenance is credible.
- For near-identical files with otherwise equivalent metadata and media quality, prefer the older filesystem creation/birth time as the likely original.
- Do not use the embedded capture/recording date or filesystem modification time as a substitute for filesystem creation time in this keep-file tie-breaker.
- If filesystem creation time is missing or ambiguous, do not infer which copy is original; use score-gap/manual review rules.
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

### 3.6 Tool 6 — File Renamer

Purpose: rename files using a selectable naming mode. The default mode uses the best available embedded capture/creation date (for example, EXIF `DateTimeOriginal` for photos). The tool runs independently from duplicate detection. Users explicitly enable it by running the renamer; once run, date-based naming is the default behavior.

Default naming format: `YYYY-MM-DD_hh-mm-ss_original-name.extension`.

**Selectable date source:** `--date-source embedded|filesystem-created|filesystem-modified` defaults to `embedded`. The filesystem timestamp options are explicit alternatives and must be labeled as filesystem-derived in the operation record. `--lowercase` remains an independent option that lowercases the resulting full filename, including extension.

| Example | Value |
| --- | --- |
| Original filename | IMG_1234.JPG |
| Embedded date | 2024:05:17 14:32:45 |
| New filename (default, preserve case) | 2024-05-17_14-32-45_IMG_1234.JPG |
| New filename (`--lowercase`) | 2024-05-17_14-32-45_img_1234.jpg |

#### Renaming rules

1. Use the selected date source; with the default `embedded` source, prefer the original capture/recording date and never substitute digitization dates.
1. If the selected source has no valid date, leave the file unchanged and add a suggestion entry to `rename_suggestions.json` (or the equivalent selected-storage report). Include the original path, reason, proposed name, proposed source, and confidence/status. A filesystem-created date may be offered as a suggestion when available, but must not be applied unless the user selects `--date-source filesystem-created`.
1. Convert the full resulting filename to lowercase only when `--lowercase` is set; preserve extension apart from this case conversion.
1. Avoid collisions with a deterministic suffix and never overwrite existing files.
1. Preserve embedded metadata and record every rename and suggestion.
| File type | Date priority |
| --- | --- |
| Images | EXIF DateTimeOriginal; no fallback to DateTimeDigitized |
| Videos | Embedded capture/recording date; use container creation_time only when it represents the original recording time |
| Audio | Recording date, with configurable policy |
| Documents | Embedded creation date |

**Optional lowercase behavior (command-line argument):**
- Default: preserve the original filename's letter case.
- `--lowercase`: convert the resulting filename, including its extension, to lowercase.
- This option is independent of date-source selection; files with no usable selected date remain unchanged and receive a suggestion entry, regardless of this option.
- Record whether lowercase conversion was enabled in the operation manifest.

**Missing-date suggestion log:** Generate a machine-readable `rename_suggestions.json` by default (or store suggestions in the selected LMDB catalog). Each entry records `file_id`, current path, reason no selected date was available, candidate name, candidate date source (such as filesystem creation time), and that the candidate is a suggestion only. The reporter summarizes the suggestion count. Suggestions do not mutate files or catalog paths.


Example usage:
```bash
# Rename using embedded dates, preserving filename case
filededup file_renamer.cpp --input file_inventory.json --metadata file_metadata.json

# Rename using embedded dates and lowercase the full filename
filededup file_renamer.cpp --input file_inventory.json --metadata file_metadata.json --lowercase

# Explicitly use filesystem creation time instead of embedded capture dates
filededup file_renamer.cpp --date-source filesystem-created
```


Output: rename operations and `rename_suggestions.json` (suggestions only for files without a usable date from the selected source).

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
    "reason": "No valid embedded creation date",
    "suggestion_file": "rename_suggestions.json"
  }]
}
```

## 5. Overall Execution Workflow

1. Configuration: roots, exclusions, review destinations, policies.
1. File Scanner → shared LMDB catalog (or JSON manifests with `--storage json`).
1. Metadata Extractor → shared catalog with full SHA-256 hashes (or JSON metadata manifest with `--storage json`).
1. Duplicate Detector → duplicate groups in selected storage.
1. Duplicate Evaluator → recommendations in selected storage.
1. File Organizer → journaled operations in selected storage.
1. File Renamer → journaled rename operations plus missing-date suggestions in selected storage (independent workflow).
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
| Parallel processing | C++ bounded worker pool / `std::thread`; Python `concurrent.futures` for Python helpers |
| Logging | C++ logging |
| Testing | Googletest |
| Optional GUI | Qt6 / PySide6 |
| Configuration | YAML or JSON |

Keep the core engine independent of the GUI so it can support CLI use, scheduled batch jobs, and a future Qt6 interface.

### Standard Linux installation

Follow the conventional CMake configure/build/install workflow rather than requiring users to copy executables manually. Use `GNUInstallDirs`; the default installation prefix is `/usr/local`, with executables in `/usr/local/bin` and application configuration in `/usr/local/etc/filededup`.

| Artifact | Default installed location |
| --- | --- |
| User-facing C++ tools (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`) and the `json_to_db` migration utility | `/usr/local/bin/` |
| Settings and rule files | `/usr/local/etc/filededup/settings.json`, `/usr/local/etc/filededup/scoring_rules.json`, and `/usr/local/etc/filededup/file_types.json` |
| Read-only schemas and other shared application data | `/usr/local/share/filededup/` |
| Metadata display helper | `/usr/local/bin/filededup-display-metadata` (installed from `tools/display_metadata.py`, executable with no `.py` suffix) |

Do not install tests or `benchmark_catalog` in the default install; expose benchmarks only through an optional CMake install component if needed. Install LMDB, OpenSSL, ExifTool, FFmpeg/FFprobe, and Python dependencies through the distribution/package dependencies rather than copying third-party executables into `/usr/local/bin`.

The default build and installation commands are:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build --parallel
sudo cmake --install build
```

Use CMake `install(TARGETS ... RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})` rules for executables and install configuration/data under the corresponding `GNUInstallDirs` locations. Set executable permissions to `0755`, configuration/data files to `0644`, and created directories to `0755`. Support non-root staged/package builds without changing the compiled runtime prefix:

```bash
DESTDIR=/tmp/filededup-stage cmake --install build
# Installs beneath /tmp/filededup-stage/usr/local/{bin,etc,share}/...
```

A different prefix must be selected at configure time with `-DCMAKE_INSTALL_PREFIX=<prefix>` so both installed files and compiled default paths agree. `DESTDIR` is only a staging root and must not appear in runtime paths. Do not require running the build or tools as root except for the final write to a root-owned system prefix.

The source-tree `config/*.json` files are distribution templates, not the installed runtime configuration location. On first install, copy them to `/usr/local/etc/filededup`; also install pristine reference copies with a `.dist` suffix. Upgrades must never overwrite an existing administrator-edited active configuration file. New defaults can be compared with or copied manually from the corresponding `.dist` file. The installer must not modify LMDB catalogs, reports, review directories, or media files.

Installed tools must resolve configuration in this order:

1. An explicit tool-specific path option such as `--config <path>`.
2. The configured installation path, `/usr/local/etc/filededup/<name>.json` by default.
3. Documented built-in safe defaults only for settings explicitly defined as optional.

Do not silently fall back to `./config` in installed binaries; source-tree paths are limited to development/test builds or explicit command-line paths. Missing required configuration must produce a clear error naming the expected installed path. Runtime code must treat `/usr/local/etc/filededup` as read-only and must never write settings there.

Add install tests that use `DESTDIR` to verify every expected executable, configuration template, permission mode, and custom-prefix path. Test that installed tools run from an unrelated working directory without the source tree, that explicit configuration overrides win, and that a simulated upgrade preserves modified active configuration. Keep the default LMDB catalog path independent of installation: it remains a user-selected working-directory path or explicit `--db` path, not a file under `/usr/local/etc`.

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
│   ├── test_thread_safety.cpp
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

- [x] **Phase 1 — Foundation**
- [ ] **Phase 2 — Metadata**
- [ ] **Phase 3 — Duplicate detection**
- [ ] **Phase 4 — Recommendation engine**
- [ ] **Phase 5 — File management**
- [ ] **Phase 6 — Metadata renamer**
- [ ] **Phase 7 — Integration / GUI**
- [ ] **Phase 8 — Parallel execution and thread safety**
- [ ] **Phase 9 — Standard Linux installation**

| Phase | Scope | Deliverable |
| --- | --- | --- |
| 1 — Foundation | JSON schemas/interfaces, configuration, scanner, inventory, logging | Reliable file inventory |
| 2 — Metadata | Image EXIF, video, audio, document metadata, normalization | Metadata catalog |
| 3 — Duplicate detection | SHA-256 exact matching; image/video/audio similarity | Duplicate groups |
| 4 — Recommendation engine | Configurable scoring, media-specific rules, confidence and review classification | Explainable keep/move recommendations |
| 5 — File management | Duplicate and zero-byte relocation, collision handling, transactions, rollback | Safe organization |
| 6 — Metadata renamer | Embedded dates, collision handling, audit | Metadata-based renaming |
| 7 — Integration / GUI | End-to-end workflow, reports, optional Qt6 interface and manual review | Production-ready application |
| 8 — Parallel execution and thread safety | Shared bounded worker pool; affinity-aware CPU-core detection and `--threads` override; parallel scanning, hashing, and similarity comparisons; deterministic result merging; unit tests and ThreadSanitizer CI coverage | Correct, race-free results across worker counts, with verified single-threaded parity and safe catalog updates |
| 9 — Standard Linux installation | Add `GNUInstallDirs`-based install rules, `/usr/local/bin` executables, `/usr/local/etc/filededup` configuration defaults, non-overwriting config upgrades, runtime path resolution, `DESTDIR` support, and staged-install tests | `cmake --install` produces a working source-tree-independent installation; installed tools find their configuration, explicit overrides work, and upgrades preserve local settings |

## 9. Important Design Considerations

### A. Never permanently delete files automatically

Potentially unwanted files should be moved to review directories. Permanent deletion should be a separate, explicitly approved operation.

### B. Use recoverable, journaled file operations

Filesystem moves/renames and catalog writes cannot be committed atomically as one transaction. Record a durable `intent` with operation ID, source, destination, file ID, expected size and SHA-256 before changing the filesystem. Refuse an occupied destination unless it is the same file as the intended source. Perform the move/rename, verify the destination against the expected identity, update catalog path/indexes, and mark the operation `completed`. Failed operations become `failed`; ambiguous recovery cases become `needs_review`. Never overwrite a conflicting destination. Rollback uses the same journal sequence and verifies file identity before acting.

On startup, reconcile every nonterminal operation before retrying work. If the source exists with the expected identity and the destination is absent, retry the operation. If the source is absent and the destination matches the expected identity, update catalog indexes and mark it completed. If both paths exist and both match, treat this as an interrupted cross-filesystem copy: verify the destination, remove the source, then complete the catalog update. If neither path exists, either path has changed, or the destination contains a different file, mark the operation `needs_review` and append a structured error; never guess or overwrite. For dry runs, record a `planned` operation and do not mutate files or catalog paths.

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
- Metadata-based date renaming by default, with explicit alternate date sources and a missing-date suggestion log.
- Optional `--lowercase` filename option.
- Qt6 review interface.
## 11. Architectural Recommendations

1. LMDB is the default public interface between tools; JSON remains a selectable alternative. Modules should be independently executable and avoid coupling through internal C++ objects.
1. A shared file-identity and transaction system is essential to avoid inconsistent references when files are moved or renamed.
1. The recommendation engine must be explainable: every keep/move decision should include a score, confidence, and human-readable reasons.
This architecture should scale to large archives and remain extensible as new file formats and detection techniques are added.

## 12. Decisions Before Implementation

Settled implementation choices:

| Decision | Recommended default |
| --- | --- |
| Target platform | Linux first (Ubuntu / Linux Mint) |
| User interface | CLI engine first; Qt6 GUI later |
| Media support | Images, videos, audio, documents |
| Duplicate handling | Always move candidates to review; never auto-delete |
| Implementation | C++ plus future Qt6 interface |
| Inter-tool storage | LMDB by default; retained JSON workflow selectable with `--storage json` |
| Missing LMDB catalog | Fail with a clear message; explicit initialization is required; normal tools never create it implicitly |
| Metadata hash | Mandatory full SHA-256 for every successfully completed metadata record |
| Concurrent writers | Multiple tools/processes may write the catalog; LMDB serializes write transactions while readers remain concurrent |
| Parallel workers | Parallelize scanning, hashing, and similarity comparisons; default to the affinity-aware detected logical CPU-core count, with `--threads <N>` override and single-worker fallback |
| Installation | Standard CMake install with prefix `/usr/local`; user-facing executables in `/usr/local/bin` and configuration in `/usr/local/etc/filededup` |
| Configuration upgrades | Preserve existing active settings; install pristine `.dist` templates for comparison and never overwrite administrator edits |

### Recommended starting configuration

Linux, C++ with a future Qt6 interface, LMDB-based module communication by default, selectable JSON mode, mandatory metadata hashing, and conservative file relocation.

### 13. High-Scale Storage Migration Plan (JSON Manifests → LMDB Catalog)

> **Status:** M0–M4 complete. The LMDB storage migration is complete: all 7 C++ tools (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`) and `tools/display_metadata.py` default to `--storage lmdb` (`--db filededup.lmdb`, opening existing catalogs only) with selectable `--storage json` workflows. Integrity checking (`filededup catalog check`), reproducible benchmarking (`benchmark_catalog`), CI (`.github/workflows/ci.yml`), and measured 10k/100k/1M results (`reports/m4_benchmark_report.md`) are in place.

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

**Decision:** Adopt an **LMDB environment directory** (default: `filededup.lmdb/`, containing `data.mdb` and `lock.mdb`) as the default shared inter-tool storage contract, keeping JSON as an explicit alternative and for:
- Configuration (source template `config/scoring_rules.json`; installed default `/usr/local/etc/filededup/scoring_rules.json`)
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
- **Open-existing default:** All normal tools open an existing LMDB catalog in non-creating mode. If the catalog path or required environment files are missing, or the environment cannot be opened/validated, fail before processing with a clear diagnostic and nonzero status. Never create a new catalog as a side effect of running a scanner or downstream tool. Provide an explicit `filededup catalog init --db <path>` command for first-time setup; JSON mode bypasses this LMDB check.
- **Map-size management:** Open LMDB with a generous sparse virtual address map (e.g. `1 GiB` initial on 64-bit Linux — unused pages do not consume disk/RAM), catch `MDB_MAP_FULL` on write transactions, abort, grow `mdb_env_set_mapsize()` (e.g. `2×`), and retry the batch transaction.
- **Concurrency & batching:** Multiple tools/processes may write concurrently. LMDB serializes their write transactions; readers can continue concurrently via MVCC. Within a process, bounded worker threads perform scanning, filesystem I/O, hashing, media decoding, and similarity comparisons in parallel under the shared CPU-detection and `--threads` policy, with bounded result batches (typically ~1,000–5,000 records) to limit transaction duration and memory. Send results to a single LMDB writer thread and handle `MDB_MAP_FULL` by aborting, growing the map, and retrying the batch.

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
| `operations` | `MDB_INTEGERKEY` | `uint64_t op_id` (8 B) | Packed journal entry (`workflow`, `file_id`, `status`, `created_at_ns`, `old_path`, `new_path`, expected size/hash, `reason`) | Durable intent/completion/recovery log for organize/rename/rollback; statuses are `planned`, `intent`, `completed`, `failed`, or `needs_review` |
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
   - Run independent full/partial hashing tasks and candidate similarity comparisons in parallel with bounded queues. Partition candidate pairs deterministically, merge duplicate/similarity results without duplicates or schedule-dependent ordering, and use the shared detected-core default and `--threads` override.
   - Exact duplicates read directly from `by_size` buckets (size > 0, count ≥ 2), updating `by_partial` and `by_sha256` incrementally.
   - Replace O(M²) image comparisons with **multi-index hashing** (split 64-bit pHash into 4 × 16-bit bands) or a BK-tree.
   - Replace O(M²) video/audio candidate scans with range cursor scans on `by_duration` (integer milliseconds + `MDB_SET_RANGE`).
   - Cache `partial_sha256`, `full_sha256`, `phash`, `dhash`, and `fingerprints` in LMDB so reruns only compute deltas for new/modified files.
   - Eliminate `fs::weakly_canonical` cross-checks once `file_id` comes from the single LMDB catalog.
3. **Indexed evaluation, actions & reporting:**
   - `duplicate_evaluator`: iterate `dup_groups` and fetch each member's `files[file_id]` + `metadata[file_id]` directly via `MDB_INTEGERKEY` (O(1) per member instead of O(N) scan).
   - `file_organizer` / `file_renamer`: read zero-byte files from `by_size[0]` and move targets from `recs`. Journal intent before filesystem changes, verify the resulting file, then update `files.path` + `by_path` and mark the operation complete. Reconcile pending journal entries after interruption; report missing or conflicting catalog/filesystem entries for review.
   - `reporter`: stream compact cursors over `files`, `dup_groups`, `recs`, `operations`, and `errors` (or read maintained counters from `meta`).

#### 13.6 Phased Migration Strategy

Keep existing JSON tests and CLI workflows working throughout migration until cutover is verified.

- [x] **M0 — Dependency & Core Store** (completed)
- [x] **M1 — Scanner & Metadata Extractor** (completed)
- [x] **M2 — Duplicate Detector** (completed)
- [x] **M3 — Evaluator, Organizer, Renamer, Reporter** (completed)
- [x] **M4 — Verification & Benchmarks** (completed)

| Phase | Scope | Key Deliverables | Exit Criteria |
| --- | --- | --- | --- |
| **M0 — Dependency & Core Store (completed)** | Finish and harden the existing `core/catalog_store.{hpp,cpp}` and tests: map growth, codecs, secondary-index updates, path/hash lookups, concurrent process writers, recovery journal support, and separate create-new versus open-existing behavior. Add explicit `catalog init`; normal tool opens must not create a catalog. | Catalog store library + tests for CRUD, `>511 B` paths, duplicate hashes, map growth, writer contention, recovery, and missing/invalid catalog errors | Builds cleanly; all catalog tests pass; writer contention and recovery behavior verified; the catalog API fails clearly without creating anything when a catalog is missing or invalid. Tool-level checks are verified in M1/M3 |
| **M1 — Scanner & Metadata Extractor (completed)** | Make LMDB the default for both tools and `--storage json` the selectable legacy mode. LMDB mode opens the existing catalog only (default `filededup.lmdb`); a separate explicit init command creates it. Compute/reuse full SHA-256 for every successfully completed metadata record (mandatory, no skip flag); index `by_path` + `by_sha256`. Implement incremental `(device_id, inode, size_bytes, mtime_ns)` diffing, chunked `exiftool` batches, parallel `ffprobe`, and opt-in `--store-raw-metadata`. Add JSON-to-LMDB migration tooling where needed. | Resumable scanner and metadata extractor in both storage modes, with hashes always present for completed metadata records | Unchanged files are skipped efficiently; missing catalogs fail without being created; interrupted extraction resumes; successful metadata records are queryable by path and hash; hash failures are explicit errors |
| **M2 — Duplicate Detector (completed)** | Add `DuplicateDetectorEngine::run(CatalogStore&, DetectorConfig)` alongside existing JSON overload. Reuse/persist `by_size`, `by_partial`, `by_sha256`, `phash`/`dhash`, and `fingerprints`. Add multi-index hashing for images and `by_duration` range-window matching for video/audio. | DB-backed `duplicate_detector` | Matches exact/similar group output of existing `test_duplicates`; measurable speedup & bounded RAM on 10k–100k synthetic dataset |
| **M3 — Evaluator, Organizer, Renamer, Reporter (completed)** | Make LMDB the default for all remaining tools and preserve JSON execution via `--storage json`. Every LMDB tool opens existing catalogs only, using indexed lookups and recoverable operation journaling. Update `tools/display_metadata.py` with the same default, missing-catalog failure behavior, pagination, and JSON compatibility. | All 7 C++ tools + Python helper support both modes | End-to-end default LMDB workflow and selectable JSON workflow; missing catalogs fail clearly without creation; interrupted operations reconcile and missing/conflicting entries are logged |
| **M4 — Verification & Benchmarks (completed)** | Benchmark synthetic catalogs (10k, 100k, 1M rows) on documented hardware/storage, cold and warm cache, comparing wall time, peak RSS, and disk size. Verify index integrity and both storage modes. | Benchmark report (`reports/m4_benchmark_report.md`) + integrity checker (`filededup catalog check`) + `benchmark_catalog` + updated docs and CI workflow (`.github/workflows/ci.yml`) | Correct output parity on shared fixtures; no unbounded application heap growth; measured ext4 performance published in `reports/m4_benchmark_report.md` |

#### 13.7 Compatibility & Rollback Plan

- **Dual-mode operation:** Every tool defaults to `--storage lmdb` with `--db <catalog.lmdb>` (default `filededup.lmdb`), opens only an existing catalog, and fails clearly if it is missing or invalid. Use the explicit `filededup catalog init --db <path>` command to create one. Every tool supports `--storage json` with the existing JSON flags; JSON code remains supported after LMDB becomes the default.
- **No silent data loss:** `tools/json_to_db` converts legacy `file_inventory.json` / `file_metadata.json` manifests into `filededup.lmdb`. Conversely, `--export-json` / `--export-jsonl` lets users inspect or archive results with standard JSON tools (`jq`, Python).
- **Safe default:** Raw EXIF/ffprobe blobs are excluded by default to keep `data.mdb` compact (~200–350 MiB per 1M files with full `path` + `sha256` indexes, vs. multi-GB raw JSON), with `--store-raw-metadata` available when full provenance is needed.
- **Backup/copy caveat:** Copy LMDB catalogs with `mdb_copy` (or while no writer is active) rather than naive live copying during writes, so sparse `data.mdb` stays consistent and compact.
