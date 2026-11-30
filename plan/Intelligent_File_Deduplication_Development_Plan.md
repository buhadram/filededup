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

JSON is the contract between tools. Each tool reads an input manifest and writes an output manifest; modules should not depend on one another's internal C++ classes.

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

### Future Design Goals
