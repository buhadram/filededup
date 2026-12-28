# Plan: Extend `file_renamer` to Backfill Missing Capture Date (`date_time_original`) from Filename Timestamps

**Status:** Implemented on branch `feature/feature_renamer_ext` (see commit history): `core/filename_date.*` (full-timestamp parser + token span/fraction; partial timestamps such as year-only/4-digit sequence numbers and date-only tokens are rejected), `file_renamer --fill-date-from-filename`/`--no-rename` + timestamp-first stem construction + full-timestamp filename-date rename fallback, `metadata_extractor` capture-tag fallback & ExifTool batch map-insertion fix, `tests/test_filename_date.cpp` (29 tests; ExifTool-gated integration tests skip when `exiftool` is unavailable), README and development-plan §3.6/§9.C updates.
**Target branch:** `feature/feature_renamer_ext`
**Date:** 2026-12-27

---

## 1. Goal

Add an **opt-in** capability (disabled by default) to `file_renamer` (`tools/file_renamer.cpp`) that detects timestamp patterns inside **image and video** filenames (ignoring arbitrary prefixes and suffixes, e.g. `.*20261227_203801000.*.jpg` → `2026-12-27 20:38:01`) and, when the file's capture date (`date_time_original` / embedded EXIF or container capture tag) is empty:

1. Writes the inferred capture date into the media file's embedded metadata on disk via `exiftool` (safely via sibling temp file + verification + atomic replace).
2. Updates the catalog (`CatalogMediaMetadata::date_time_original` and refreshed file identity: `size_bytes`, `mtime_ns`, `inode`, `full_sha256`, `partial_sha256`) atomically in LMDB (or updates metadata in `--storage json` mode).
3. Proceeds with normal renaming using the newly populated date — or skips renaming when an accompanying `--no-rename` flag is passed for a backfill-only pass.

---

## 2. Settled Design Decisions

| Topic | Decision |
| --- | --- |
| Target tool | `file_renamer` (`tools/file_renamer.cpp`) |
| Default state | **Disabled by default** — existing `file_renamer` behavior is completely unchanged unless explicitly opted in |
| Where date is written | **Both** embedded file metadata on disk (via `exiftool`) **and** the catalog/JSON metadata record |
| Field mapping | Maps to existing `date_time_original` (`CatalogMediaMetadata::date_time_original`, canonical format `YYYY:MM:DD HH:MM:SS`) — no LMDB or catalog interchange schema version bump required |
| Multimedia scope | **Images and videos only** (`FileCategory::Image`, `FileCategory::Video` in LMDB; `category` in `{"image", "video"}` or extension match in JSON mode). Audio, documents, and other files are never modified |
| Overwrite policy | **Only when empty** — never overwrite an existing non-empty `date_time_original` (both catalog and on-disk embedded tag must be checked before writing) |
| Interaction with renaming | Backfill missing date and proceed with normal rename; add `--no-rename` to run backfill without renaming |

---

## 3. CLI Options

Add two flags to `tools/file_renamer.cpp`:

| Flag | Default | Meaning |
| --- | --- | --- |
| `--fill-date-from-filename` | off | Opt-in: for image/video files missing `date_time_original`, parse a timestamp from the filename, write it to the file's embedded metadata via `exiftool`, and update catalog metadata + hashes |
| `--no-rename` | off | Perform metadata backfill (and/or suggestions) without renaming files on disk |

Validation rules (exit code `2` on invalid usage):
- Passing `--no-rename` without `--fill-date-from-filename` is rejected as a usage error (it would be a confusing no-op).
- Combining `--fill-date-from-filename` with `--date-source filesystem-created` or `filesystem-modified`: allowed (backfill still checks/fills empty `date_time_original` independently, or restrict to `--date-source embedded` — recommended: allow it and log clearly, or only trigger backfill when `date_time_original` is empty regardless of rename date source).
- `--dry-run` works with `--fill-date-from-filename`: parses filenames, checks emptiness, reports how many files *would* be backfilled (and records `Planned` operations), and **never** runs `exiftool` or modifies files or catalog metadata.

---

## 4. Filename Timestamp Parser (`core/filename_date.{hpp,cpp}`)

Place the parser in a small, reusable, unit-testable module in `filededup_foundation` (no external dependencies, pure C++20 `<regex>` + calendar validation).

### 4.1 Input scope
- Match **only against the filename stem** (`fs::path(path).stem().string()`), never parent directory names (so `/photos/2021/01/IMG_1234.jpg` cannot falsely parse directory components).
- Arbitrary prefix and suffix characters are ignored via non-digit boundary anchors (`(?:^|[^0-9])` and `(?:[^0-9]|$)`), preventing false matches inside long numeric IDs or hashes (e.g., 16+ digit social-media IDs).

### 4.2 Ordered pattern tiers

Patterns are tried from most specific to least specific; the first valid calendar match wins:

1. **Compact `YYYYMMDD` + separator + `HHMMSS` (+ optional 1–6 fractional/subsecond digits):**
   - Regex: `(?:^|[^0-9])((?:19|20)\d{2})(0[1-9]|1[0-2])(0[1-9]|[12]\d|3[01])[_T\- ]([01]\d|2[0-3])([0-5]\d)([0-5]\d)(?:\d{1,6})?(?:[^0-9]|$)`
   - Matches:
     - `20261227_203801000.jpg` → `2026:12:27 20:38:01`
     - `IMG_20261227_203801000_HDR.jpg` → `2026:12:27 20:38:01`
     - `PXL_20261227_203801123.MP.jpg` → `2026:12:27 20:38:01`
     - `VID_20261227_203801.mp4` → `2026:12:27 20:38:01`
     - `Screenshot_20261227-203801.png` → `2026:12:27 20:38:01`
     - `20261227T203801Z.jpg` → `2026:12:27 20:38:01`
2. **Delimited `YYYY-MM-DD` + separator + `HH-MM-SS` (separators `-`, `_`, `.`, `:`, space, `T`; optional fractional seconds):**
   - Regex: `(?:^|[^0-9])((?:19|20)\d{2})[-_.]?(0[1-9]|1[0-2])[-_.]?(0[1-9]|[12]\d|3[01])[ _T\-]+([01]\d|2[0-3])[-_.:]([0-5]\d)[-_.:]([0-5]\d)(?:[.,]\d{1,6})?(?:[^0-9]|$)`
   - Matches:
     - `2026-12-27_20-38-01_IMG_1234.JPG` → `2026:12:27 20:38:01`
     - `Photo 2026-12-27 20.38.01.jpg` → `2026:12:27 20:38:01`
     - `signal-2026-12-27-20-38-01-123.jpg` → `2026:12:27 20:38:01`
3. **Unbroken 14-digit `YYYYMMDDHHMMSS` (+ optional 1–3 ms digits):**
   - Regex: `(?:^|[^0-9])((?:19|20)\d{2})(0[1-9]|1[0-2])(0[1-9]|[12]\d|3[01])([01]\d|2[0-3])([0-5]\d)([0-5]\d)(?:\d{1,3})?(?:[^0-9]|$)`
   - Matches: `IMG20261227203801.jpg`, `20261227203801000.jpg`
   - Rejects: 18+ digit unbroken strings (e.g. `123456789012345678.jpg`).

*(Date-only patterns like `IMG-20261227-WA0001.jpg` without a time component have higher ambiguity and would invent `00:00:00`; intentionally excluded from v1 unless explicitly requested later.)*

### 4.3 Calendar & sanity validation
- Exact days-in-month check including leap years (reject `2026-02-29`, `2026-04-31`, `2026-02-30`; accept `2024-02-29`).
- Year range: `1970 <= year <= 2099` (reject `1900` sentinel timestamps or non-year digit runs like `19999999`).
- Time range: `0 <= hour <= 23`, `0 <= min <= 59`, `0 <= sec <= 59`.
- Output struct `ParsedFilenameDate`: `{ int year, month, day, hour, minute, second; }` with formatters:
  - `to_exif_string()` → `"YYYY:MM:DD HH:MM:SS"` (for ExifTool & `CatalogMediaMetadata::date_time_original`)
  - `to_rename_prefix()` → `"YYYY-MM-DD_HH-MM-SS"` (for `file_renamer`'s `build_new_name`)

---

## 5. Safe Embedded Metadata Writing & Catalog Consistency

Writing into media files alters file bytes, size, mtime, and SHA-256. This is the highest-risk part of the feature and must obey strict safety invariants.

### 5.1 Pre-flight checks
1. **ExifTool availability check:** At startup (only when `--fill-date-from-filename` is enabled and not `--dry-run`), verify `exiftool -ver` runs cleanly; fail early with a clear message (exit code `1`) if missing.
2. **Category gate:** Only process `FileCategory::Image` and `FileCategory::Video`. Skip `Audio`, `Document`, `Other`.
3. **Catalog empty-date check:** Skip backfill if `CatalogMediaMetadata::date_time_original` is already non-empty and valid.
4. **On-disk embedded empty-date check (double-check before writing):** Before mutating any file (even if the catalog had no metadata record yet, e.g., `metadata_extractor` was never run on this file), inspect the file with `exiftool -j -n -DateTimeOriginal -CreateDate -MediaCreateDate <path>`. If any capture tag is already present on disk, do **not** overwrite it (optionally populate the catalog from the real on-disk tag or skip backfill cleanly).
5. **Pre-write file identity check (LMDB mode):** Call `verify_file_identity(rec.path, rec.size_bytes, rec.has_full_sha256, rec.full_sha256)` before mutating. If the file on disk has drifted from the catalog, mark `NeedsReview` / record an error and do not touch it.

### 5.2 Format-specific ExifTool tags
- **Images** (`.jpg`, `.jpeg`, `.tif`, `.tiff`, `.png`, `.webp`, `.heic`, `.heif`):
  - Write `-DateTimeOriginal=<YYYY:MM:DD HH:MM:SS>` (and `-CreateDate=<...>` only if empty, using `-if 'not $DateTimeOriginal'`).
  - **RAW camera formats** (`.raw`, `.cr2`, `.cr3`, `.nef`, `.arw`, `.dng`, `.orf`, `.rw2`) and non-EXIF formats (`.bmp`, `.gif`, `.pgm`, `.ppm`): do **not** rewrite RAW files in-place by default (skip with a clear logged reason `unsupported_or_readonly_format`), because rewriting proprietary RAW containers risks camera-software incompatibility.
- **Videos** (`.mp4`, `.mov`, `.m4v`, `.3gp`):
  - Write `-CreateDate=<YYYY:MM:DD HH:MM:SS>`, `-MediaCreateDate=<YYYY:MM:DD HH:MM:SS>`, `-TrackCreateDate=<YYYY:MM:DD HH:MM:SS>`, `-DateTimeOriginal=<YYYY:MM:DD HH:MM:SS>` (ExifTool maps QuickTime/XMP appropriately).
  - Read-only video containers in ExifTool (`.mkv`, `.avi`, `.wmv`, `.flv`, `.webm`, `.mpg`, `.mpeg`, `.mts`, `.m2ts`): ExifTool cannot write these; detect unsupported extensions up front (or handle ExifTool nonzero exit cleanly) and skip without touching the original file.

### 5.3 Crash-safe write protocol (never corrupt originals)
1. Choose a unique non-existent sibling path in the same directory: `<parent>/.<filename>.filededup_meta.<pid>.<counter><ext>` (preserving extension so ExifTool recognizes the format!).
2. Invoke `exiftool` via `filededup::run_process_binary` (argument list, **no shell**) with `-o <tmp_path>` and the tag arguments — ExifTool writes a fresh copy to `<tmp_path>` while leaving `<src>` untouched.
3. Verify:
   - ExifTool exited with code `0`.
   - `<tmp_path>` exists and is a non-empty regular file.
   - Read back the written tag from `<tmp_path>` via `exiftool` (or confirm expected date is present).
   - Copy original file permissions onto `<tmp_path>`.
4. Atomically replace `<src>` with `fs::rename(<tmp_path>, <src>)`.
   - On any failure in steps 2–4, remove `<tmp_path>` (leaving `<src>` completely untouched), append a `CatalogErrorRecord` (`tool: "file_renamer"`, `stage: "metadata_backfill"`), increment `metadata_failed`, and continue to the next file.

### 5.4 Atomic LMDB catalog update after file mutation
Once `<src>` is replaced on disk:
1. Re-stat `<src>` to obtain updated `size_bytes`, `device_id`, `inode`, `mtime_ns`, `ctime_ns`, `permissions`.
2. Recompute `full_sha256` via `sha256_file_full(<src>)` (and `partial_sha256` via `sha256_file_partial(<src>)` if `rec.has_partial_sha256` was true).
3. Load existing `CatalogMediaMetadata` for `rec.file_id` (or initialize a new one with `file_id = rec.file_id`, `total_field_count = 15`), set:
   - `date_time_original = parsed.to_exif_string()`
   - `date_timezone_status = "unknown"`
   - increment `non_null_field_count` (since `date_time_original` was previously empty)
   - if `raw_source` was empty or `"none"`, set `raw_source = "exiftool"` (since the file now has embedded EXIF/container tags).
4. In **one** `store.with_write_txn(...)`:
   - `batch.upsert_file(updated_rec)` — automatically updates `files`, `by_size`, `by_sha256`, `by_partial`, `by_dev_inode`, `by_meta_state`.
   - `batch.put_metadata(updated_meta)` — updates `metadata` while preserving `by_duration`.
   - `batch.append_operation(backfill_op)` — audit trail entry (`workflow = "metadata_backfill"`, `status = Completed`, `old_path = rec.path`, `new_path = rec.path`, `expected_size_bytes = updated_rec.size_bytes`, `expected_sha256 = updated_rec.full_sha256`, `reason = "date_from_filename:" + date_str`).
5. **Refresh in-memory `rec = updated_rec`** so that if renaming runs immediately afterward, `execute_journaled_move` verifies against the **new** size and SHA-256 instead of the pre-backfill hash!

### 5.5 Companion fix in `tools/metadata_extractor.cpp`
- Line 252 currently checks only `get_field(out.exif, {"DateTimeOriginal"})`.
- Extend it to `get_field(out.exif, {"DateTimeOriginal", "CreateDate", "MediaCreateDate", "CreationDate"})` (matching `tools/file_renamer.cpp:76`) so that re-running `metadata_extractor` on backfilled video files preserves `date_time_original` instead of wiping it back to empty.

### 5.6 Timestamp-first stem construction, idempotency & JSON mode
- **Full-timestamp-only rule:** Only full timestamps (year, month, day, hour, minute, second — `YYYYMMDD_HHMMSS`, `YYYY-MM-DD_HH-MM-SS`, `YYYYMMDDHHMMSS`, etc.) are recognized as filename timestamps. Partial numbers (such as 4-digit tokens like `2024` in `IMG_2024_ISO.JPG`, which can be camera sequence numbers, or date-only tokens without time) are never treated as timestamps.
- **Timestamp-first stem construction (no duplicate timestamps in filenames):**
  - If the stem contains a full timestamp token (`find_filename_date_token`), place the formatted timestamp (`YYYY-MM-DD_HH-MM-SS`, plus `-FF` 2-digit subseconds when present on the matching timestamp) first, followed by any non-timestamp prefix and suffix parts in their original order (`ABC_20261227_203801000_iOS.jpg` → `2026-12-27_20-38-01-00_ABC_iOS.jpg`, or `2026-12-27_20-38-01-00_abc_ios.jpg` with `--lowercase`). If embedded capture metadata already exists, its date wins and replaces the filename timestamp while preserving the non-date tokens.
  - Otherwise (including stems with 4-digit numbers like `IMG_2024_ISO.JPG` or `IMG_0001.JPG`), prepend `<dateprefix>_` to the entire original stem when date metadata exists (`IMG_2024_ISO.JPG` with metadata `2025:11:30 12:30:00` → `2025-11-30_12-30-00_IMG_2024_ISO.JPG`, or `..._img_2024_iso.jpg` with `--lowercase`).
  - When `--date-source embedded` is active and embedded capture metadata is missing, `file_renamer` falls back to a valid **full** timestamp token in the filename for renaming (metadata itself is only modified when `--fill-date-from-filename` is passed). Files without metadata and with only partial numbers (e.g. `IMG_2024_ISO.JPG`) are not renamed and are emitted to `rename_suggestions.json`.
  - Every renamed output is a fixed point of `build_renamed_stem`; files where `newname == origname` (after optional `--lowercase`) are skipped idempotently, and re-running with `--lowercase` converts case in place without double-prefixing.
- **JSON mode (`--storage json`):** Support `--fill-date-from-filename`, `--no-rename`, and timestamp-first renaming symmetrically: write embedded metadata via the same helper (unless `--dry-run`), record the backfill status in `rename_operations.json`, and update the in-memory metadata entry so subsequent rename in the same pass uses the backfilled date.

### 5.7 Interaction with duplicate detection & documentation invariant
- Modifying embedded EXIF changes a file's SHA-256. Document clearly in `--help`, `README.md`, and `plan/Intelligent_File_Deduplication_Development_Plan.md` (§3.6 & §9.C):
  - **Recommended order:** run `duplicate_detector` + `file_organizer` *before* `file_renamer --fill-date-from-filename`, or re-run `duplicate_detector` afterward if dedup results must reflect the updated hashes.
  - Note this flag as an **explicit opt-in exception** to §9.C ("Renaming and moving files should not alter embedded metadata").

---

## 6. Build & Files to Modify

1. **`core/filename_date.hpp` / `core/filename_date.cpp`** *(new)* — filename timestamp parser + calendar validation + formatters.
2. **`CMakeLists.txt`**:
   - Add `core/filename_date.cpp` to `filededup_foundation`.
   - Link `file_renamer` against `filededup_hashing` unconditionally (so `run_process_binary` and `sha256_file_full` are available even without LMDB).
3. **`tools/file_renamer.cpp`**:
   - Add `--fill-date-from-filename` and `--no-rename` flags, validation, and usage text.
   - Implement safe ExifTool read/write + sibling-temp atomic replace + LMDB/JSON metadata+hash update + audit logging + summary counters (`backfilled`, `backfill_planned`, `backfill_skipped`, `backfill_failed`).
4. **`tools/metadata_extractor.cpp`**:
   - Broaden line 252 capture-date fallback list for videos so re-extraction reads back written video capture tags.
5. **`tests/filededup_tests.cpp`** (or a dedicated `tests/test_filename_date.cpp` registered in `CMakeLists.txt`):
   - Unit tests for `parse_filename_date`:
     - User's pattern: `IMG_20261227_203801000.jpg`, `prefix_20261227_203801000_suffix.jpg`, `20261227_203801000.JPG`
     - Pixel/Samsung/WhatsApp/Signal/ISO patterns (`PXL_...`, `VID_...`, `2026-12-27_20-38-01_...`, `Photo 2026-12-27 20.38.01.jpg`, `IMG20261227203801.jpg`)
     - Parent-directory isolation (`/20261227_203801/IMG_1234.jpg` must NOT match)
     - Boundary & calendar rejection (`20260230_120000.jpg`, `20261301_120000.jpg`, `123456789012345678.jpg`, `IMG_1234.jpg`)
   - Integration tests (guarded on `exiftool` availability, matching existing FFmpeg-guarded tests):
     - Default run (no flag) does NOT touch file bytes or metadata.
     - `--fill-date-from-filename --dry-run` does NOT modify file bytes or catalog.
     - `--fill-date-from-filename --no-rename` writes EXIF `DateTimeOriginal` into a test JPEG (and MP4 if `ffmpeg` available), updates LMDB `date_time_original` + `size_bytes` + `full_sha256`, passes `catalog check`, and leaves filename unchanged.
     - `--fill-date-from-filename` (without `--no-rename`) backfills EXIF, updates catalog hash/size, and cleanly renames the file via `execute_journaled_move` with zero identity mismatches.
     - Existing `date_time_original` (in catalog or on disk) is **never** overwritten.
     - Non-multimedia files (`.txt`, `.pdf`, `.mp3`) with timestamp filenames are untouched.
     - Unsupported/read-only format (e.g. fake/corrupt file or `.bmp`) fails gracefully without corrupting the original file or leaving temp files behind.
6. **Docs:** Update `README.md` (`file_renamer` section + Beginner Step 9 note) and `plan/Intelligent_File_Deduplication_Development_Plan.md` (§3.6, §9.C).

---

## 7. Verification Steps (after implementation)

1. `cmake -S . -B build && cmake --build build -j` (zero warnings).
2. `ctest --test-dir build --output-on-failure` (all existing 102 tests + new unit & integration tests pass).
3. Manual smoke check on a copy of a real photo named `prefix_20261227_203801000_suffix.jpg` (stripped of EXIF):
   - Run `file_renamer --db test.lmdb --fill-date-from-filename --dry-run` → verify file bytes & SHA-256 unchanged.
   - Run `file_renamer --db test.lmdb --fill-date-from-filename --no-rename` → verify `exiftool -DateTimeOriginal` returns `2026:12:27 20:38:01`, `filededup catalog check --db test.lmdb` passes, and `display_metadata.py` shows the backfilled date.
   - Run `file_renamer --db test.lmdb --fill-date-from-filename` → verify rename succeeds cleanly and catalog stays consistent.
