# Intelligent File Deduplication & Metadata-Based File Management

Software Development Plan | LMDB default catalog with selectable JSON interfaces

## 1. Project Overview

Develop a modular set of file-management tools designed to scan, analyze, identify, classify, and manage duplicate files across one or more directories. The system should go beyond simple duplicate detection by recommending which file to retain based on file characteristics, metadata completeness, media quality, file size, timestamps, and configurable rules.

- Identify exact duplicate files.
- Identify potential duplicate media files, including files with different names or encodings.
- Recommend the best file to retain using configurable scoring criteria.
- Move duplicate candidates to a designated review directory instead of deleting them.
- Use any optimized and efficient disk I/O
- Use multithreading if possible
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
| Tool 7 — Audit / Reporter | Generate reports, operation history, and per-file listings. |
| Tool 8 — Catalog Interchange | Export LMDB catalogs to versioned JSON and import interchange JSON back into LMDB without losing scanner or metadata records. |
| Supporting Python tools | `display_metadata.py` (browse catalog metadata), `list_duplicates.py` (print duplicate-group members), `progress_server.py` (web dashboard/JSON API for `--progress-file` progress, with opt-in `--exit-on-complete`), `jsonlogfmt` (render the JSON-Lines log stream as bracketed plain text), and repo-only helper `compute_phash.py` (not installed). |
| Deployment | Docker/Synology DS923+ packaging under `deployment/` (see `deployment/Synology_DS923Plus_Docker.md`). |

LMDB is the default inter-tool contract, accessed through the shared catalog API. Select `--storage json` to use the retained JSON manifest workflow. Modules should not depend on one another's internal C++ classes. JSON/NDJSON remain available for configuration, imports, exports, reports, and standalone interchange.

All scanner, metadata, duplicate, evaluator, organizer, renamer, reporter, and metadata-display tools default to `--storage lmdb` and `--db filededup.lmdb`. In LMDB mode, tools check that the catalog directory and required LMDB files exist and can be opened; they must not silently create an empty catalog. A missing catalog produces a clear error naming its path, explaining that explicit initialization is required, and exits nonzero. Catalog creation is reserved for the explicit `filededup catalog init --db <path>` command and import/migration commands whose purpose is to create a catalog. `--storage json` invokes the retained JSON implementation and its existing manifest arguments.

Creation date: for media files, first try to extract dates from embedded metadata (for example EXIF, XMP, and MP4/MKV container atoms). Filesystem timestamps may be recorded separately for reporting or scoring, but must not be treated as embedded capture dates. They are used by the renamer only when the user explicitly selects a filesystem date source (`--date-source filesystem-created` or `filesystem-modified`); they are never substituted for embedded dates automatically. Use suitable libraries where practical; otherwise invoke tools such as ExifTool or FFprobe as subprocesses (popen). Do not require compiling or linking these standalone tools into the application.

## 3. Tool Specifications

### 3.1 Tool 1 — File Scanner

Purpose: recursively scan configured directories and create a file inventory.

- Scan one or multiple roots recursively.
- Collect file properties and file-system timestamps.
- Support configurable exclusions and include patterns (globs plus `re:`/`regex:`/`ire:`/`iregex:` regular expressions) in `settings.json`.
- Avoid following symbolic links by default.
- Ignore Synology NAS DSM `@eaDir` metadata directories by default via `"@eaDir"` in `exclude_patterns`; remove it from the configured list to scan them.
- Optimize traversal and recover cleanly from stale file handles or stalled mounts when scanning network-mounted filesystems (CIFS/SMB, NFS).
- Incremental scanning is implemented in LMDB mode: unchanged files are skipped via `(device_id, inode, size_bytes, mtime_ns)` diffing (path/size/mtime matching in network-filesystem mode), modified files reset to `pending`, and moved/renamed paths are detected while preserving `file_id`.
- Opt-in missing-file tracking (`--track-missing`, default off; `"track_missing"` in `settings.json`): after a fully completed scan, cataloged Active files under the scanned roots that were not seen (unchanged/updated/moved) are marked `ScanStatus::Missing`, and the summary reports `missing=N`. The pass is skipped entirely when any scan root fails to open or aborts on mount/network errors, and only paths under the roots actually scanned are eligible (subset scans never mark other roots). A missing file that reappears is marked Active again. LMDB only; combining with `--storage json` is a usage error. See `plan/scanner_missing_file_tracking_plan.md`.

#### Synology `@eaDir` handling

- **Rationale:** On Synology DSM systems, `@eaDir` subdirectories store generated thumbnails, indexing artifacts, and extended-attribute metadata rather than original user binary data. Skipping them avoids unnecessary NAS disk I/O and prevents derivative thumbnails/metadata files from polluting the catalog, duplicate groups, organizer moves, or renamer operations.
- **Default behavior:** The default `config/settings.json` (installed to `${CMAKE_INSTALL_SYSCONFDIR}/filededup/settings.json`) and built-in `ScannerConfig` fallback exclude `@eaDir` through `exclude_patterns` alongside `.git`, `build`, `node_modules`, `*.tmp`, and `cache`. An exclude match on a directory prunes recursion before entering it; scan roots containing a matching path component are skipped as well. This applies in both `--storage lmdb` and `--storage json` modes.
- **Configuration and opt-in:** Include/exclude rules are centralized in `settings.json` (`exclude_patterns` and `include_patterns`); there are no `--exclude`, `--include`, `--include-eadir`, or `--ignore-eadir` CLI flags. Remove `"@eaDir"` from `exclude_patterns` to scan those directories. Pattern strings support case-sensitive globs by default plus explicit `glob:`, `re:`/`regex:` (case-sensitive ECMAScript search), and `ire:`/`iregex:` (case-insensitive) prefixes; patterns are validated and compiled once at startup, and invalid/empty patterns exit `2`.
- **Pattern semantics:** Exclude patterns match filenames and `/`-separated relative paths and prune matching directory subtrees. Include patterns apply only to files and never prune directories; an empty `include_patterns` array includes every non-excluded file. `cache` prunes a directory named `cache`, while `cache/*` only matches entries below it.
- **Default lookup and legacy key:** With no `--config`, the scanner loads `${HOME}/.config/filededup/settings.json`, then the installed settings file resolved relative to the executable (`<installation root>/etc/filededup/settings.json`, default `/usr/local/etc/filededup/settings.json`; the configure-time `${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup/settings.json` is a fallback), then built-in defaults if neither file exists; a candidate that exists but is malformed exits `2` without falling through. If `HOME` is unset or empty, the user candidate is skipped. The obsolete `"ignore_eadir"` key is no longer read; if present, the scanner logs a warning and `@eaDir` is excluded only when it appears in `exclude_patterns`.
- **Shared traversal policy:** Use the compiled `PatternMatcher` from `core/config` rather than hardcoding separate `@eaDir` or pattern-matching logic in new directory walkers.
- **Logging:** Record the loaded config source and effective `exclude_patterns`/`include_patterns` counts in the scanner startup log, and log pruned/excluded paths at `debug` level, using the shared one-line terminal JSON-lines format (§6.1).

#### Network-mounted filesystem optimization & stale-handle handling (CIFS/SMB, NFS)

Scanning network shares over CIFS/SMB or NFS introduces high per-RPC latency, kernel attribute caching, remount-volatile device/inode IDs, and stale file handles (`ESTALE`) or dropped connections. The scanner should mitigate these issues as follows:

- **Automatic detection & override:** Detect network filesystems per scan root on Linux via `statfs(2)` (`CIFS_SUPER_MAGIC`, `SMB2_SUPER_MAGIC`, `SMB_SUPER_MAGIC`, `NFS_SUPER_MAGIC`, etc.) and support an explicit override (`--network-fs auto|on|off` CLI flag and `"network_fs_mode": "auto"` in `config/settings.json`).
- **Stale file-handle (`ESTALE`) & transient error recovery:**
  - **Deferred — explicit directory-stack walker:** Prefer an explicit directory-stack walker (`openat`/`fdopendir`/`readdir` + `fstatat`/`statx`) over long-lived opaque `recursive_directory_iterator` handles so the scanner does not keep stale directory descriptors open across deep network trees. *(Not implemented; see the deferred-work list below — the scanner still uses `recursive_directory_iterator`.)*
  - When `readdir`, `statx`, or `open` returns `ESTALE` or a transient network error (`EAGAIN`, `EINTR`, `ETIMEDOUT`, `ECONNRESET`), close the stale descriptor and retry from the resolved path with bounded retries and short exponential backoff (configurable via `--io-retries` and `--io-retry-delay-ms`).
  - If a single entry remains stale or disappeared concurrently (`ESTALE` / `ENOENT`), record a structured error in `errors` (`stage: "scan"`) and continue scanning remaining entries rather than aborting the entire run.
- **Mount-drop circuit breaker & protection against false deletions:**
  - Distinguish isolated entry errors from mount-wide outages (`ENOTCONN`, `EHOSTDOWN`, `EHOSTUNREACH`, repeated consecutive `EIO`/`ETIMEDOUT`/`ESTALE` failures). After a configurable consecutive-error threshold, re-check root mount availability (`statfs`/root `stat`), abort the affected root cleanly with a clear error, and avoid hanging indefinitely.
  - Never mark previously cataloged files as deleted/missing when a scan root is unreachable or aborted due to network/mount errors.
- **Minimizing network RPCs and avoiding stale attribute caches:**
  - **Deferred — `d_type` pre-filtering:** Inspect `d_type` from `readdir` to skip excluded directories (such as `@eaDir`) and non-regular entries before issuing any `stat` call; fall back to `fstatat`/`statx` only when `d_type == DT_UNKNOWN` or for candidate files. *(Not implemented; depends on the deferred explicit walker.)*
  - Perform a single `statx(2)` call per candidate file instead of chaining `is_symlink`, `is_directory`, `is_regular_file`, and `stat`.
  - Support configurable `statx` cache-sync modes on Linux (`AT_STATX_SYNC_AS_STAT` default, `AT_STATX_DONT_SYNC` for fast cached reads, or `AT_STATX_FORCE_SYNC` when strict freshness against server-side edits is needed) via `--stat-sync default|dont-sync|force-sync` (and `"stat_sync"` in config).
- **Streaming batched commits for resumability (deferred):**
  - Commit discovered and unchanged/updated records to LMDB in bounded batches (`--batch-size`) during traversal rather than buffering the entire directory tree in memory until the walk finishes, so a mid-scan network drop preserves completed progress. *(Not implemented — the current design commits in bounded batches after the walk/diff phases; see the deferred-work list below.)*
- **Remount-safe incremental diffing (avoiding stale `device_id` / synthetic `inode` invalidation):**
  - On Linux, `st_dev` for CIFS and NFS mounts changes across remounts/reboots, and CIFS mounts without `serverino` synthesize ephemeral inodes. In network-FS mode, match unchanged files using `(path, size_bytes, mtime_ns)` (with optional configurable timestamp granularity tolerance for SMB/CIFS) instead of requiring `device_id` equality, and disable cross-remount `by_dev_inode` rename heuristics unless stable server inodes are explicitly confirmed. This avoids invalidating cached SHA-256 hashes and extracted metadata after every remount.
- **I/O concurrency & buffer sizing (part 7, split into phases):**
  - [x] **Phase 7A — Network hash read buffers:** use large sequential reads during scanner hashing to amortize network round-trips. *(Implemented: `sha256_file_full` accepts a buffer size; the scanner uses `kNetworkHashBufferBytes` (4 MiB) for files on detected network mounts and the default 256 KiB buffer otherwise. Tests verify that custom buffer sizes produce identical hashes.)*
  - [x] **Phase 7B — Auto worker threads:** supersedes the former conservative baseline concurrency default of one hashing thread. *(Implemented via `plan/scanner_config_exclusions_plan.md` §5 "Hash On By Default & Auto Worker Threads": `ScannerConfig::threads` and `config/settings.json` default to `0` = auto, resolved once by `resolve_worker_threads()` to `max(1, CPU threads - 1)`; `--threads <N>` requires `N >= 1` and sets the local worker limit explicitly. Phase 7C retains the network-aware limit of one worker.)*
  - [x] **Phase 7C — Automatic network-aware concurrency limiting:** when network files are detected, automatically keep hashing at one thread to avoid NAS disk thrashing and SMB/NFS connection timeouts, while preserving higher configured concurrency for local files in mixed-root scans. *(Implemented: both LMDB and JSON hashing partition work with `partition_hash_work` and execute it through `parallel_for_hash_work`. Local files retain the `--threads` limit, network files use `kNetworkHashThreads == 1`, and the two groups run sequentially rather than overlapping. Explicit `--threads` therefore remains the local worker limit and does not override the network safety limit.)*
- **Catalog placement & recommended mount options:**
  - [x] Always keep the LMDB catalog (`filededup.lmdb`) on a **local** filesystem—never on CIFS or NFS—because LMDB requires local mmap coherence and POSIX lock semantics. *(Implemented: `CatalogStore::open()` warns when the catalog path resolves to a network filesystem.)*
  - Operational mount guidance: prefer SMB 3.0+ (`vers=3.0` or higher, `serverino` when supported, bounded `actimeo`) or NFSv4 (`noatime`, tuned `actimeo`, explicit timeout/retry settings) to reduce stale directory/attribute caches and prevent uninterruptible hangs on dead mounts.

**Deferred network-filesystem work (not implemented yet — deferred due to risk):** the following items alter core scanner invariants rather than bolting onto the existing traversal/diff pipeline, so they are intentionally left for a later, isolated, opt-in change instead of being bundled now:

1. **Explicit directory-stack walker** (`openat`/`fdopendir`/`readdir` + `fstatat`/`statx`) — replaces `std::filesystem::recursive_directory_iterator`, which currently owns symlink-skip, permission-denied, recursion-control, and entry-type semantics. A hand-rolled walker must reproduce all of that exactly for *every* scan (local included) and must manage directory-FD lifetimes against deep-tree descriptor exhaustion; `d_type` is `DT_UNKNOWN` on some network/FUSE mounts, so a misclassification silently changes what gets inventoried.
2. **`d_type` pre-filtering and a single `stat` per candidate** — both depend on the raw `readdir` loop from item 1: the C++17 iterator exposes neither `d_type` nor a way to collapse the `is_symlink`/`is_directory`/`is_regular_file` calls into one `stat`.
3. **`readdir`/`open` transient-error retry** — the iterator's `increment(error_code)` has already advanced on error, so a clean per-directory reopen-and-retry model also requires item 1's explicit stack walker. *(Retry of `statx`/`stat` and the mount-outage circuit breaker are already implemented.)*
4. **Streaming mid-traversal batched LMDB commits** — the current two-phase (walk → diff → batched commit) design is what keeps the `(device_id, inode)` rename heuristic and `claimed_moved_ids` dedup correct; per-file classification can be order-dependent, and mixing filesystem `fs::exists` checks into the retryable `with_write_txn` callback would violate its idempotency requirement. Streaming also introduces a deletion-detection/reconciliation problem the current additive scan does not have.

These are deferred to avoid regressing the working local-scan path and the incremental-diff guarantees; each should land behind an opt-in flag with cross-checks against the current implementation before any default cutover.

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
| sha256 | Lowercase hex SHA-256 content hash (64 chars), computed during scan by default (`"compute_hash": true`); pass `--no-hash` or set `"compute_hash": false` in `settings.json` to leave it `null` for deferred computation by downstream tools. |

Important: filesystem creation time and media capture/creation date are different concepts; store them separately.

Output: file_inventory.json

### 3.2 Tool 2 — Metadata Extractor

Purpose: extract embedded metadata to characterize files and help prioritize keep recommendations. Extraction should be read-only.

Every metadata record must include both `path` and the file's full content hash (`sha256`, lowercase 64-char hex in JSON or 32-byte raw value in the catalog DB) so callers can look up metadata by either **path** or **file hash**. Reuse a valid upstream hash; otherwise compute SHA-256 during extraction using buffered reads via `core/hashing`. Hashing is mandatory: there is no `--no-hash` mode. If hashing fails, record an explicit error and do not mark the metadata record complete. For duplicate files sharing identical content, a hash lookup returns all matching `file_id` / `path` records.

| Category | Metadata examples |
| --- | --- |
| Images | EXIF DateTimeOriginal, DateTimeDigitized, GPS, camera make/model, dimensions, orientation, color profile, editing software |
| Videos | Creation time, duration, resolution, frame rate, codecs, audio streams, camera/device info |
| Audio | ID3 tags, artist, album, track, title, recording date, artwork, codec, bitrate, sample rate |
| Documents | Author, creation/modification date, title, application, page count when applicable |

Implemented with the system `exiftool` and `ffprobe` subprocesses (batched; no in-process Mutagen/Pillow/pypdf — Pillow is used only by the repo-only `compute_phash.py` helper).

#### Geolocation-based timezone determination (implemented; boundary dataset optional)

When a file has a capture timestamp with **no explicit timezone offset** (such as EXIF `DateTimeOriginal` without `OffsetTimeOriginal`), `metadata_extractor` (and `file_renamer` during on-disk inspection) should determine the capture timezone offline from any geolocation metadata present anywhere in the file, via a shared `core/geo_timezone.*` module.

1. **Precedence gate (never override explicit offsets):**
   - If the capture timestamp already carries an explicit timezone (`OffsetTimeOriginal`, an ISO 8601 `±HH:MM` offset, or `Z`), keep it as-is (`date_timezone_status = "offset"` or `"utc"`). Geolocation lookup runs **only** when the capture timestamp has no explicit timezone and a valid capture date/time is available (needed to evaluate historical DST rules).
   - Geolocation coordinates may still be recorded on the metadata record even when an explicit offset is already present.
2. **Geolocation discovery anywhere in the file:**
   Search all metadata returned by the existing `exiftool -j -n` and `ffprobe` passes (adding zero extra subprocesses) in priority order, stopping at the first valid coordinate pair:
   - **EXIF GPS IFD** (JPEG, TIFF, HEIC/HEIF, PNG, RAW/DNG): `GPSLatitude` + `GPSLongitude` (numeric signed degrees from `exiftool -n`, or DMS strings combined with `GPSLatitudeRef` `N`/`S` and `GPSLongitudeRef` `E`/`W`), and `Composite:GPSPosition`.
   - **XMP / IPTC packets** (images, PDF, MP4/MOV): `XMP:GPSLatitude`, `XMP:GPSLongitude`, `XMP:GPSPosition`.
   - **Video / audio container atoms** (QuickTime, MP4, MOV, 3GP, MKV): `Keys:GPSCoordinates`, `UserData:GPSCoordinates`, `QuickTime:GPSCoordinates`, `com.apple.quicktime.location.ISO6709`, and `Location` / `location` / `location-eng` (FFprobe `format.tags` / stream tags), parsing ISO 6709 strings such as `+37.7749-122.4194+015.0/` or `+37.7749-122.4194/`.
   - **Generic fallback scan across all remaining extracted tags:** Inspect any remaining string or numeric metadata fields (vendor MakerNotes, ID3/Vorbis/RIFF tags, PDF/document custom properties) whose keys or values match coordinate pairs (labeled lat/lon keys or ISO 6709 coordinate syntax).
   - **Validation & sentinel rejection:** Coordinates must be finite with `latitude ∈ [-90.0, 90.0]` and `longitude ∈ [-180.0, 180.0]` (and DMS minutes/seconds in `[0, 60)` when parsing DMS). Reject Null Island `(0.0, 0.0)` and all-zero sentinels written by cameras/encoders without a GPS fix.
3. **Stage 1 — Offline spatial lookup (`(latitude, longitude)` → IANA timezone ID):**
   - **Strictly offline & private:** Never call external web APIs; all lookups run locally against a pre-indexed binary boundary dataset derived from `timezone-boundary-builder` (OpenStreetMap + IANA polygons, including ocean zones, installed under `${CMAKE_INSTALL_DATADIR}/filededup/tzdata/` and resolved relative to the executable like config files). Do **not** use naive `round(longitude / 15)` for land coordinates, because political boundaries and fractional-hour zones (e.g., China `UTC+8`, India `UTC+5:30`, Nepal `UTC+5:45`, Kiribati `UTC+14:00`) deviate substantially from 15° meridians.
   - **Spatial index & point-in-polygon:** Map `(lat, lon)` into a coarse spatial grid / R-tree leaf.
     - *Fast path:* If the cell lies wholly inside one timezone polygon, return its IANA ID (e.g., `Asia/Jakarta`, `America/Los_Angeles`) immediately in `O(1)`.
     - *Boundary cell path:* Filter candidate polygons by bounding box and run exact point-in-polygon (ray-casting / winding-number), respecting inner hole rings (e.g., enclaves such as Lesotho or the Navajo/Hopi reservations).
   - **Coastal jitter & open ocean:** If a point lands just outside land polygons due to shoreline GPS jitter, search the nearest land polygon within a small bounded coastal buffer; if truly in international waters, resolve to the enclosing nautical `Etc/GMT±N` ocean polygon (clamped to `−12…+12`, accounting for POSIX's inverted `Etc/GMT` sign convention).
   - **Overlapping border polygons:** If multiple candidate zones match (disputed or border overlap), evaluate Stage 2 for every candidate: if all candidates yield the **same** UTC offset at the capture timestamp, use that offset; otherwise mark the result `geo_ambiguous` and do not guess.
4. **Stage 2 — Historical UTC offset & DST evaluation (`(IANA zone, capture timestamp)` → UTC offset):**
   - Evaluate the resolved IANA zone against the host's IANA `tzdata` database (`/usr/share/zoneinfo`, via C++20 `std::chrono::locate_zone` or a direct TZif v2/v3 parser fallback) at the **file's capture date and time** — never today's offset — so seasonal DST and historical timezone rule changes are accurate.
   - **Unique local time:** Yields an exact `(sign, hours, minutes)` offset.
   - **Fall-back DST overlap (`ambiguous_local_time`, repeated wall-clock hour):** If the file also carries a UTC GPS timestamp (`GPSDateTime`, or `GPSDateStamp` + `GPSTimeStamp`), compare against both candidate UTC instants (within a bounded clock-skew tolerance) to pick the matching offset; otherwise record `date_timezone_status = "geo_ambiguous"` and omit the offset rather than guessing.
   - **Spring-forward DST gap (`nonexistent_local_time`):** Record `date_timezone_status = "geo_ambiguous"` and omit the offset rather than fabricating a nonexistent local time.
   - Validate the resulting offset with the same bounds enforced by `file_renamer` (`−12:00…+14:00`, minutes `0–59`).
5. **Storage, provenance, performance & graceful degradation:**
   - Record provenance in `date_timezone_status`: `"utc"`, `"offset"` (explicit), `"geo"` (derived from geolocation + IANA `tzdata`), `"geo_ambiguous"` (geolocation present, offset could not be uniquely resolved), or `"unknown"`. When resolved (`"geo"`), append the validated offset to the effective capture timestamp (or supply it alongside `gps_latitude`, `gps_longitude`, and `gps_timezone`) so downstream tools such as `file_renamer` emit the `_P<tz>` / `_N<tz>` suffix consistently.
   - Load/mmap the read-only spatial index once per run and share it lock-free across worker threads, with a small quantized-coordinate cache so photo bursts taken in the same location resolve in nanoseconds.
   - If the offline timezone boundary dataset or `tzdata` is not installed, log one warning at startup and fall back cleanly to `date_timezone_status = "unknown"` without failing extraction or inventing the host timezone. Provide an opt-out flag/setting (e.g., `--no-geo-timezone`) for operators who want explicit embedded offsets only.
   - **Verification:** Add unit and integration tests covering explicit-offset precedence over GPS, EXIF/XMP/ISO 6709 video/generic-tag coordinate extraction, `(0, 0)` sentinel rejection, summer vs. winter DST offsets for identical coordinates, fractional-hour zones (`+05:30`, `+05:45`, `+14:00`), DST fall-back disambiguation with and without `GPSDateTime`, coastal/ocean fallback, and graceful degradation when the boundary dataset is missing.

Output: file_metadata.json

### 3.3 Tool 3 — Duplicate Detector

Purpose: identify files that are identical or likely represent the same content. Keep exact duplicates and similarity matches in separate classifications.

#### A. Exact duplicate detection

1. Group files by size.
1. Only compare candidates with identical sizes.
1. Calculate SHA-256 hashes.
1. Group files with identical hashes.
SHA-256 equality with equal file sizes qualifies as an exact duplicate and yields a 100% duplicate score. Exact grouping uses size + full SHA-256 equality only; no additional byte-wise verification (first-1024-bytes or remaining-bytes comparison) is performed. SHA-256 collision risk is treated as negligible, so no separate collision-handling path is specified.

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

Purpose: evaluate multimedia similarity groups and recommend which file to retain based on metadata and media quality. Files with equal size and SHA-256 receive a 100% duplicate score. Among byte-identical files, prefer the file with the older filesystem birth time as the likely original; this is filesystem time, not the photo/audio/video capture or recording date. This tie-break applies only when the catalog records a true birth time (`has_birth_time`); when birth time was unavailable and the catalog stored the inode-change time instead, the tie-break is skipped in favor of the normal score-gap/review policy. If filesystem creation time is unavailable or tied, use the existing review policy. No byte-wise comparison beyond size + full SHA-256 equality is performed; SHA-256 collision risk is treated as negligible.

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

For multimedia similarity groups, overall score: S = sum(w_i × s_i), where S is the overall score, w_i is the factor weight, and s_i is the factor score (0–100). Weights and rules should be configurable, and media types may use different scoring profiles. Filesystem creation/birth time is a provenance signal: when two near-identical files are otherwise equivalent in content, embedded metadata, and quality, prefer the older filesystem creation time. It must not be confused with embedded media capture/recording dates or filesystem modification time. For byte-identical files, the older filesystem birth time is the explicit keep-file tie-breaker, independent of quality scoring — but only when the catalog records a genuine birth time (`has_birth_time`); an inode-change-time fallback is never treated as creation time. If the required filesystem timestamp is unavailable or cannot be compared reliably, retain the normal score-gap/manual-review behavior.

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
- If filesystem creation time is missing, ambiguous, or an inode-change-time fallback (not a true birth time), do not infer which copy is original; use score-gap/manual review rules.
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
│   ├── documents/
│   └── other/
└── zero_size/
```

#### Duplicate relocation

- Move duplicate candidates to the review destination, flattened by category (`duplicates/<category>/<filename>`; the original directory structure is not preserved).
- Prevent filename collisions (deterministic unique destination names).
- Record original and destination paths.
- Verify file integrity after relocation.
#### Zero-byte handling

Files with size_bytes == 0 should be moved into File_Review/zero_size/. Empty directories are not zero-byte files and should be handled separately.

#### Safety features

- Dry-run mode.
- Collision detection.
- Journaled moves verified against the expected size/SHA-256 identity (no file-lock check is performed).
- Move verification.
- Rollback manifest.
- Cross-filesystem copy–verify–delete behavior.
- Configurable exclusions.
Output: file_operations.json

### 3.6 Tool 6 — File Renamer

Purpose: rename files using a selectable naming mode. The default mode uses the best available embedded capture/creation date (for example, EXIF `DateTimeOriginal` for photos). The tool runs independently from duplicate detection. Users explicitly enable it by running the renamer; once run, date-based naming is the default behavior.

Default naming format: `YYYY-MM-DD_HH-MM-SS[_P<tz>|_N<tz>]_original-name.extension`, where the timezone suffix is present only when an offset was detected in the metadata (see **Timestamp format, timezone suffix, and validation** below).

**Selectable date source:** `--date-source embedded|filesystem-created|filesystem-modified` defaults to `embedded`. The filesystem timestamp options are explicit alternatives and must be labeled as filesystem-derived in the operation record. `--lowercase` remains an independent option that lowercases the resulting full filename, including extension.

| Example | Value |
| --- | --- |
| Original filename | IMG_1234.JPG |
| Embedded date | 2024:05:17 14:32:45 |
| New filename (default, preserve case) | 2024-05-17_14-32-45_IMG_1234.JPG |
| New filename (`--lowercase`) | 2024-05-17_14-32-45_img_1234.jpg |
| Embedded date with UTC offset | 2026-12-13 23:25:59 +07:00 |
| New filename (timezone suffix `_P7`) | 2026-12-13_23-25-59_P7_IMG_1234.JPG |

#### Renaming rules

1. Use the selected date source; with the default `embedded` source, prefer the original capture/recording date and never substitute digitization dates.
1. In the default `embedded` mode, when no embedded capture date is available, a valid **full** timestamp token in the filename is used automatically as the rename date (see **Timestamp-first stem construction & filename-date fallback**); this is part of the default mode, not a suggestion.
1. If there is still no usable date — the selected source yields nothing and, in `embedded` mode, no full filename timestamp exists — leave the file unchanged and add a suggestion entry to `rename_suggestions.json` (or the equivalent selected-storage report). Include the original path, reason, proposed name, proposed source, and confidence/status. A filesystem-created date may be offered as a suggestion when available, but must not be applied unless the user selects `--date-source filesystem-created` (or `filesystem-modified`).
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

**Timestamp format, timezone suffix, and validation:**
- The timestamp prefix always uses a 24-hour clock with zero-padded components: four-digit year and two-digit month, day, hour, minute, and second (`YYYY-MM-DD_HH-MM-SS`), regardless of the separators or padding in the source metadata or filename.
- When the selected metadata carries a detected UTC offset — either an explicit embedded offset (for example EXIF `DateTimeOriginal` together with `OffsetTimeOriginal`, captured by `metadata_extractor` into the stored datetime string) or, once implemented, a geolocation-derived offset from the file's GPS/location metadata evaluated against IANA `tzdata` for the capture date (see §3.2 **Geolocation-based timezone determination**; precedence: explicit embedded offset > geolocation-derived offset > none) — the prefix gains a timezone suffix after the seconds: `_P<hours>` for positive offsets and `_N<hours>` for negative offsets, with `-MM` (zero-padded) appended when the offset has non-zero minutes. Examples: `2026-12-13 23:25:59 +7` / `+07:00` → `2026-12-13_23-25-59_P7`; `-05:30` → `_N5-30`; `Z`/`+00:00` → `_P0`. No suffix is added when no offset was detected or when geolocation resolution is ambiguous (`geo_ambiguous` / `unknown`, as well as filesystem-derived dates, which carry no metadata timezone); internal timestamps are never converted between timezones, and the suffix is never invented from the host timezone. `file_renamer`'s on-disk inspection and `--fill-date-from-filename` path should reuse the same shared `core/geo_timezone.*` resolver when geolocation tags are present on disk.
- Before any rename (or backfill) is planned, the full timestamp is validated as a real calendar date and clock time: month 1–12, day within the actual month length including Gregorian leap-year rules (for example `2024-02-29` is valid, `2026-02-29` and `2026-04-31` are not), hour 0–23, minute and second 0–59. A detected timezone offset is likewise validated (minutes 0–59, total offset within −12:00…+14:00). Any invalid date, time, or offset — from metadata, on-disk tags, or a filename timestamp — is treated as "no usable date": the file is not renamed with invented or corrected components and instead receives a missing-date suggestion entry. Filenames produced by this scheme remain fixed points, so re-runs (including applying the timezone suffix) are idempotent.

**Timestamp-first stem construction & filename-date fallback:**
- Only **full** timestamps (year, month, day, hour, minute, second — e.g. `YYYYMMDD_HHMMSS`, `YYYY-MM-DD_HH-MM-SS`, `YYYYMMDDHHMMSS`) are recognized as filename timestamps. Partial numbers (such as 4-digit tokens like `2024` in `IMG_2024_ISO.JPG`, which can be camera sequence numbers, or date-only tokens without time) are never treated as timestamps.
- Renamed filenames always begin with the formatted timestamp (`YYYY-MM-DD_HH-MM-SS`, plus `-FF` 2-digit subseconds when present in a matching filename timestamp), never duplicating an existing full timestamp token:
  - When the original stem contains a full timestamp token (`find_filename_date_token`), the formatted timestamp goes first and any non-timestamp prefix/suffix parts follow in their original order (`ABC_20261227_203801000_iOS.jpg` → `2026-12-27_20-38-01-00_ABC_iOS.jpg`, or `2026-12-27_20-38-01-00_abc_ios.jpg` with `--lowercase`). If embedded capture metadata exists, the metadata date wins and replaces the filename timestamp while keeping the non-timestamp tokens.
  - Otherwise (including stems with 4-digit numbers like `IMG_2024_ISO.JPG` or `IMG_0001.JPG`), the formatted date is prepended to the whole original stem when date metadata exists (`IMG_2024_ISO.JPG` with metadata `2025:11:30 12:30:00` → `2025-11-30_12-30-00_IMG_2024_ISO.JPG`).
  - Every renamed output is a fixed point of stem construction, so re-runs skip already-formatted files idempotently (and re-running with `--lowercase` lowercases in place without double-prefixing).
- When `--date-source embedded` is selected and embedded capture metadata is missing, `file_renamer` falls back to a valid **full** timestamp token in the filename for renaming (without modifying file metadata unless `--fill-date-from-filename` is enabled); files lacking both embedded metadata and a full filename timestamp (such as `IMG_2024_ISO.JPG` without metadata) are not renamed and go to `rename_suggestions.json`.

**Filename-derived capture-date backfill (implemented, opt-in):** `--fill-date-from-filename` (off by default) infers a capture date from a timestamp embedded in the filename of image/video files (e.g. `ABC_20261227_203801000_iOS.jpg` → `2026:12:27 20:38:01`; arbitrary prefix/suffix ignored via digit-boundary regex tiers, strict calendar/leap-year validation, `core/filename_date.*`). When the file's `date_time_original` is empty in both the catalog and the file's embedded metadata, the inferred date is written into the file via `exiftool` (sibling temp copy + read-back verification + atomic replace; proprietary RAW formats and read-only containers are skipped), and the catalog is atomically updated (metadata date, size, mtime/inode, full SHA-256) with a `metadata_backfill` audit operation. Existing dates are never overwritten. `--no-rename` restricts a run to backfill only; `--dry-run` previews without running `exiftool`. Because file bytes and hashes change, run duplicate detection before (or re-run it after) backfilling.

Example usage:
```bash
# Rename using embedded dates, preserving filename case (LMDB catalog default;
# add --storage json --input file_inventory.json --metadata file_metadata.json for JSON mode)
./build/file_renamer --db filededup.lmdb

# Rename using embedded dates and lowercase the full filename
./build/file_renamer --db filededup.lmdb --lowercase

# Explicitly use filesystem creation time instead of embedded capture dates
./build/file_renamer --db filededup.lmdb --date-source filesystem-created

# Backfill missing capture dates from filename timestamps and rename (image/video only)
./build/file_renamer --db filededup.lmdb --fill-date-from-filename

# Backfill missing capture dates without renaming
./build/file_renamer --db filededup.lmdb --fill-date-from-filename --no-rename
```


Output: rename operations and `rename_suggestions.json` (suggestions only for files without a usable date from the selected source).

### 3.7 Tool 7 — Audit and Reporting

Generate a summary after each workflow, including:

- Files scanned, exact duplicate groups, similar media groups, duplicate candidates.
- Zero-byte files, renamed files, files without usable date metadata.
- Files moved to review, groups requiring manual review, operations needing review.
- Operation errors and logged errors.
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
Operations needing review:          0
Operation errors:                   0
Logged errors:                      0
```

#### Per-file listing (`reporter --list-files`)

`reporter --list-files` replaces the summary with one row per catalog file, in ascending `file_id` order. All rows come from one LMDB read snapshot, so the listing stays consistent even if the catalog changes while it runs. LMDB storage only.

- Columns: `file_id`; `path` (full path, never truncated); `created` (UTC ISO 8601 from `ctime_ns`, blank when the catalog holds no timestamp); `sha256` (first 12 hex characters of the full SHA-256, blank when the file has no full hash, so partial hashes never appear in this column).
- `--missing` (with `--list-files` only): list only files marked `scan_status == Missing` by `filededup --track-missing` (see §3.1); a usage error without `--list-files`.
- `--format table` (default): an aligned table with ASCII borders. A first pass over the snapshot measures column widths and a second pass prints, so memory does not grow with the number of files. Widths count UTF-8 code points, not terminal columns. Control characters and malformed bytes print as `?` so each file stays on one line.
- `--format csv`: RFC 4180 CSV with a header row and LF line endings. A field containing a comma, quote, CR, or LF is quoted, with embedded quotes doubled. Paths are written exactly as stored.
- Output goes to stdout in place of the summary. Exit codes: 0 success; 2 usage error (`--format` or `--missing` without `--list-files`, an unknown format, or `--storage json`); 1 the catalog cannot be opened or read. If a read fails partway through CSV output, the output stops and the exit code is 1.
- `created` comes from `ctime_ns`, which the scanner fills with the birth time when the filesystem reports it and otherwise with the inode change time. The `has_birth_time` flag records which one it holds, so on filesystems without birth time `has_birth_time` is false and `created` is a change time.
- JSON storage is not listed. The JSON inventory records only birth time (null when unavailable), so the same file would show a different `created` value than in LMDB output.

### 3.8 Tool 8 — LMDB ↔ JSON Catalog Interchange

Purpose: add a standalone `db_to_json` utility that exports the LMDB catalog populated by the scanner and metadata extractor, and extend the existing `json_to_db` utility so the exported JSON can recreate an equivalent LMDB catalog. The interchange format must support backup, migration, inspection, and lossless LMDB → JSON → LMDB round trips rather than being a display-only report.

```bash
# Export a consistent snapshot of an existing catalog.
./build/db_to_json --db filededup.lmdb --output file_catalog.json

# Recreate a catalog from the interchange document.
./build/json_to_db --db restored.lmdb --catalog file_catalog.json --create

# Existing legacy imports remain supported.
./build/json_to_db --db filededup.lmdb --inventory file_inventory.json --metadata file_metadata.json
```

#### Interchange contract

- Add `schemas/catalog.schema.json` with its own `schema_version`, plus the source LMDB `catalog_schema_version`, export timestamp, tool version, record counts, and primary catalog records. Keep this canonical interchange document distinct from the legacy inventory and metadata manifests.
- Export stable `file_id` values, complete scanner/file records, normalized metadata, raw ExifTool/FFprobe metadata when present, fingerprints, duplicate groups, recommendations, operation/error journals, and ID counters. Do not silently omit a populated record type.
- Export primary records only; do not export derived secondary-index entries (`by_path`, `by_sha256`, `by_size`, and similar DBIs). Rebuild those indexes through `core/catalog_store` during import so the existing index-maintenance invariants remain enforced.
- Preserve values unambiguously: encode 64-bit IDs and nanosecond timestamps as decimal strings, SHA-256 values as lowercase hex, and arbitrary binary/compressed payloads as Base64 with explicit codec/compression fields. Distinguish missing, null, zero, and empty values, and preserve timestamp timezone status and metadata/error states.
- Produce deterministic records ordered by stable numeric IDs so repeated exports of an unchanged catalog are comparable. The export timestamp is informational and excluded from semantic round-trip comparisons.
- Stream records with bounded memory instead of constructing a full JSON DOM for large catalogs. Validate JSON Schema and catalog-version compatibility during import; reject unsupported versions, malformed values, duplicate primary IDs, invalid references, and truncated input with clear nonzero failures.
- Put shared JSON record encoding/decoding in a core interchange module used by both tools, rather than maintaining independent field mappings in the exporter and importer.

#### Safety and consistency

- `db_to_json` opens only an existing valid catalog, reads from one consistent LMDB snapshot, never creates or modifies the source, writes to a temporary output, and atomically publishes the JSON only after a successful export.
- Canonical `--catalog` imports require explicit `--create` and a new destination. Build a temporary catalog, validate all records and references, rebuild indexes, run the equivalent of `filededup catalog check`, and publish the destination only after success. Never overwrite or partially update an existing non-empty catalog; any future merge mode must be a separate explicit operation.
- Preserve the existing `json_to_db --inventory/--metadata` behavior for legacy manifests. The new `--catalog` option is the required path for lossless round trips.
- Report exported/imported counts by record type and the destination path. Failures must not leave a seemingly valid partial JSON file or destination catalog.

#### Verification

Add automated tests for scanner-created inventory plus extracted metadata, empty catalogs, Unicode and paths longer than 511 bytes, missing optional fields, binary/raw metadata, duplicate hashes, journals, and counter preservation. Verify LMDB → JSON → LMDB record equivalence, path/hash lookups, rebuilt-index integrity, and semantic equality after a second export. Also test malformed JSON, unsupported versions, interrupted import/export, existing-destination protection, and bounded-memory operation on a large synthetic catalog.

Output: `file_catalog.json`; import produces a validated LMDB catalog equivalent to the exported source.

## 4. Retained JSON Mode & Intermediate File Architecture

JSON is the retained interchange, export, and reporting format (selected with `--storage json`); LMDB is the default inter-tool contract (see §1). In JSON mode every tool uses versioned manifests with stable file identifiers, workflow identifiers, timestamps, explicit status and error fields, and references to upstream records. Validate manifests with JSON Schema.

> The examples below are simplified illustrations. The normative field-level formats are the versioned schemas in `schemas/` (`inventory.schema.json`, `duplicates.schema.json`, `catalog.schema.json`) and each tool's actual JSON-mode output; where an example and a schema disagree, the schema wins.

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
    "metadata_source": "embedded"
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
1. (Optional) `list_duplicates.py` → `duplicates.txt` group/member listing; `display_metadata.py` → catalog browsing.
1. (Optional, parallel) `progress_server.py` dashboard/API monitoring while the scanner or detector runs with `--progress-file` (add `--exit-on-complete` for the server to stop itself when the run finishes).
The renamer should be independently executable and may reuse scanner and metadata outputs without requiring duplicate detection.

## 6. Recommended Technology Stack

| Component | Technology |
| --- | --- |
| Core implementation | Modern C++20, built with CMake |
| JSON | nlohmann/json (external dependency installed by the user; configured via `find_package(nlohmann_json)`) |
| Schema validation | Versioned JSON Schemas in `schemas/`, plus the catalog interchange validator |
| Hashing | OpenSSL EVP SHA-256 when available, else built-in FIPS 180-4 SHA-256; partial (head/tail) hashing in `core/hashing.*` |
| Image perceptual hashing | Built-in C++ pHash/dHash (`core/media_similarity.*`); Pillow is used only by the repo-only helper `tools/compute_phash.py` |
| Metadata | ExifTool subprocess batches (`third_party/cpp_exiftool` is vendored but not built; extraction shells out to the system `exiftool`) |
| Video/audio analysis | FFmpeg / FFprobe subprocesses for probing, frame extraction, and audio fingerprints |
| Parallel processing | `std::thread` pools (`parallel_for`), bounded by per-tool `--threads` |
| Logging | In-tree logger (`core/logger.*`) writing the shared terminal JSON-lines format (§6.1) |
| Testing | GoogleTest via CTest |
| Optional GUI | Qt6 (future; not implemented) |
| Configuration | JSON (`config/*.json`) |

### 6.1 Shared Logging Format (JSON Lines, one event per line)

Every tool logs human-readable events to the terminal console by default — no flag is required to enable logging. Each log event is exactly one compact JSON object on a single line (JSON Lines / NDJSON).

**Record fields.** Every log record is a JSON object with these mandatory fields, in this order:

1. `ts` — ISO 8601 UTC timestamp string (`YYYY-MM-DDTHH:MM:SSZ`, e.g. `"2026-12-31T08:03:01Z"`), always `Z`, never local wall time or a bare date. No fractional-second part is emitted.
2. `level` — uppercase severity: `"DEBUG"`, `"INFO"`, `"WARN"`, or `"ERROR"`.
3. `logger` — application-name field (`<tool>[.<component>]`) identifying the emitter, e.g. `"filededup.scanner"`, `"duplicate_detector"`, `"file_renamer.renamer"`, `"reporter"`.
4. `msg` — the event text string.

Additional tool-specific fields follow the mandatory four, as JSON values (strings, numbers, booleans, null, objects, or arrays) under lowercase `snake_case` field names (`[a-z][a-z0-9_]*`). JSON encoding handles all escaping (spaces, `=`, quotes, backslashes); no manual logfmt-style quoting is performed. The reserved keys `ts`, `level`, `logger`, and `msg` must not be reused for payload fields.

Example lines:

```text
{"ts":"2026-12-31T08:02:47Z","level":"INFO","logger":"filededup.scanner","msg":"Starting scan","roots":2,"threads":"auto"}
{"ts":"2026-12-31T08:02:47Z","level":"DEBUG","logger":"filededup.scanner","msg":"Scanning file: /mnt/synonas/photos/2019 trip/IMG_1.JPG"}
{"ts":"2026-12-31T08:03:01Z","level":"WARN","logger":"file_renamer.renamer","msg":"Failed writing suggestions file","path":"/tmp/a b.json"}
{"ts":"2026-12-31T08:03:07Z","level":"ERROR","logger":"metadata_extractor","msg":"exiftool failed","file_id":42,"stage":"metadata"}
```

**Complex structures.** Because the log format is JSON, structured data (objects, arrays, or multiple typed sub-values) is logged as additional fields of the same record — no second encoding is needed:

```text
{"ts":"2026-12-31T08:03:07Z","level":"INFO","logger":"reporter","msg":"summary","files_scanned":25000,"exact_groups":350,"zero_files":45}
```

Nested/multi-line decorative output (ASCII box summaries, tables) is reserved for explicit report commands (`reporter`), never emitted through the logger.

**Levels.** Severity order `debug < info < warn < error` with a default terminal threshold of `info` (`debug` lines are hidden unless `--log-level debug` is given). `--log-level <level>` remains available to filter the default console stream but is never required to produce log output. There is no `--log-file` option: the terminal is the only log sink, and users capture or share logs externally with shell redirection or `tee` (e.g. `filededup … 2>&1 | tee scan.log`).

**Determinism.** Timestamps are generated from a UTC wall clock at emission time; ordering of lines from different threads/processes is not guaranteed, so each line remains self-describing (no cross-line context).

Keep the core engine independent of the GUI so it can support CLI use, scheduled batch jobs, and a future Qt6 interface.

## 7. Project Directory Structure (as implemented)

```text
filededup/
├── CMakeLists.txt
├── config/                  # settings.json, scoring_rules.json, file_types.json
├── schemas/                 # inventory.schema.json, duplicates.schema.json, catalog.schema.json
├── core/                    # static libraries
│   ├── logger.*, config.*, json_interface.*, progress_writer.*
│   ├── hashing.*
│   ├── catalog_store.*, catalog_interchange.*
│   ├── operation_journal.*
│   └── media_similarity.*, duplicate_detector_engine.*
├── tools/                   # executables (C++ unless noted)
│   ├── scanner.cpp            # filededup (scanner + catalog init/check)
│   ├── metadata_extractor.cpp
│   ├── duplicate_detector.cpp
│   ├── duplicate_evaluator.cpp
│   ├── file_organizer.cpp
│   ├── file_renamer.cpp
│   ├── reporter.cpp
│   ├── json_to_db.cpp, db_to_json.cpp, benchmark_catalog.cpp
│   ├── display_metadata.py    # installed
│   ├── list_duplicates.py     # installed
│   ├── progress_server.py     # installed
│   └── compute_phash.py       # repo-only helper (not installed)
├── deployment/              # Docker/Synology packaging + guide
├── tests/                   # filededup_tests.cpp, test_duplicates.cpp,
│                            # test_catalog_store.cpp, test_catalog_interchange.cpp,
│                            # test_reporter_listing.cpp
├── third_party/
│   └── cpp_exiftool/          # vendored but not built (see §13.5)
└── reports/                 # benchmark reports (m4_benchmark_report.md)
```

## 8. Development Phases

- [x] **Phase 1 — Foundation**
- [x] **Phase 2 — Metadata**
- [x] **Phase 3 — Duplicate detection**
- [x] **Phase 4 — Recommendation engine**
- [x] **Phase 5 — File management**
- [x] **Phase 6 — Metadata renamer**
- [ ] **Phase 7 — Integration / GUI** (CLI integration and reporting complete; Qt6 GUI not implemented)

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

### B. Use recoverable, journaled file operations

Filesystem moves/renames and catalog writes cannot be committed atomically as one transaction. Record a durable `intent` with operation ID, source, destination, file ID, expected size and SHA-256 before changing the filesystem. Refuse an occupied destination unless it is the same file as the intended source. Perform the move/rename, verify the destination against the expected identity, update catalog path/indexes, and mark the operation `completed`. Failed operations become `failed`; ambiguous recovery cases become `needs_review`. Never overwrite a conflicting destination. Rollback uses the same journal sequence and verifies file identity before acting.

On startup, reconcile every nonterminal operation before retrying work. If the source exists with the expected identity and the destination is absent, retry the operation. If the source is absent and the destination matches the expected identity, update catalog indexes and mark it completed. If both paths exist and both match, treat this as an interrupted cross-filesystem copy: verify the destination, remove the source, then complete the catalog update. If neither path exists, either path has changed, or the destination contains a different file, mark the operation `needs_review` and append a structured error; never guess or overwrite. For dry runs, record a `planned` operation and do not mutate files or catalog paths.

### C. Preserve original metadata

Renaming and moving files should not alter embedded metadata. Explicit opt-in exception: `file_renamer --fill-date-from-filename` writes an inferred capture date into image/video files whose embedded capture date is empty, and refreshes the catalog's size/SHA-256 identity in the same transaction (see §3.6).

### D. Support interrupted workflows

Manifests should allow resuming without rescanning or recomputing all results unnecessarily.

### E. Distinguish duplicate confidence

Exact SHA-256 matches are definitive for practical purposes; perceptual matches are evidence of similarity only.

### F. Keep scoring configurable

Weights and media-specific priorities should be editable without changing source code.

### G. Handle time zones correctly

Embedded dates may not contain timezone information. Preserve the original date and timezone status instead of assuming UTC, converting camera-local timestamps, or inventing the host's local timezone. When an explicit offset is absent but valid geolocation metadata is present anywhere in the file, resolve the IANA timezone offline from the coordinates and evaluate the historical UTC offset (including DST) for the capture date via IANA `tzdata` (see §3.2), recording explicit provenance (`offset`/`utc` vs. `geo`/`geo_ambiguous`/`unknown`). Explicit embedded offsets always take precedence over geolocation-derived offsets.

### H. Ignore NAS system metadata directories by default

On Synology NAS DSM volumes, `@eaDir` subdirectories contain system-managed thumbnails and metadata rather than original user data. The default `config/settings.json` and built-in `ScannerConfig` exclude `@eaDir` through `exclude_patterns` in both scanner storage modes. This supersedes the earlier special-cased `ignore_eadir` protection and CLI flags: include/exclude rules (globs plus `re:`/`regex:`/`ire:`/`iregex:` regexes) are centralized in `settings.json`, and removing `"@eaDir"` from `exclude_patterns` is the explicit opt-in to scan inside `@eaDir`.

### I. Handle network-mounted filesystems (CIFS/NFS) safely and avoid stale state

When scanning CIFS/SMB or NFS mounts, keep the LMDB catalog on local storage, recover from transient `ESTALE` errors with bounded retries (including a mount-outage circuit breaker), use remount-safe `(path, size_bytes, mtime_ns)` incremental diffing when `device_id`/inodes are not stable across remounts, and abort cleanly without falsely marking unreachable files as deleted. Implemented today: `statx` retry, single `statx` per candidate file via the existing traversal, batched commits after traversal/diff, and network-aware hashing limits. Deferred (see §3.1): `d_type` pre-filtering, per-directory reopen-and-retry, and streaming mid-traversal commits.

### J. Log to the terminal by default with one event per line

Logging is on by default and written to the terminal console; no flag enables it. Each event is one self-contained line in the shared format defined in **§6.1 Shared Logging Format**: a single compact JSON object with `ts` (ISO 8601 UTC, no fractional seconds), `level`, `logger`, and `msg` fields, plus optional tool-specific JSON fields (structured records are nested JSON values in the same object). `--log-level` only filters the default console stream and is never required for logging to occur; there is no `--log-file` option — capture or share logs externally with shell redirection or `tee`.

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

Implemented since 1.0:

- Image perceptual hashing (pHash/dHash with multi-index hashing).
- Video frame similarity and audio fingerprinting.
- Metadata-based date renaming by default, with explicit alternate date sources and a missing-date suggestion log.
- Lossless bidirectional LMDB ↔ JSON catalog interchange using `db_to_json` and `json_to_db --catalog`.
- Optional `--lowercase` filename option.
- LMDB default catalog with selectable JSON mode, live progress monitoring (`--progress-file` + `progress_server.py`), and Docker/Synology deployment.

Remaining future work:

- More advanced scoring.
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
| Synology `@eaDir` directories | Excluded by default via `"@eaDir"` in `exclude_patterns` (default `settings.json` and built-in fallback); remove from config to scan them. No dedicated CLI flags or `ignore_eadir` key; patterns support globs and `re:`/`regex:`/`ire:`/`iregex:` regexes in `settings.json` |
| Network-mounted roots (CIFS/NFS) | Auto-detected via `statfs` (overridable via `--network-fs`); retry `ESTALE` (statx/mount-outage circuit breaker), batched commits after traversal/diff (streaming commits deferred), ignore remount-volatile `device_id` in incremental diffing, and keep LMDB catalogs strictly on local storage |

### Recommended starting configuration

Linux, C++ with a future Qt6 interface, LMDB-based module communication by default, selectable JSON mode, mandatory metadata hashing, and conservative file relocation.

### 13. High-Scale Storage Migration Plan (JSON Manifests → LMDB Catalog)

> **Status:** M0–M5 complete. The LMDB storage migration is complete: all 7 C++ tools (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`) and `tools/display_metadata.py` default to `--storage lmdb` (`--db filededup.lmdb`, opening existing catalogs only) with selectable `--storage json` workflows. Integrity checking (`filededup catalog check`), reproducible benchmarking (`benchmark_catalog`), CI (`.github/workflows/ci.yml`), and measured 10k/100k/1M results (`reports/m4_benchmark_report.md`) are in place. Catalog interchange (`db_to_json`, `json_to_db --catalog`, `schemas/catalog.schema.json`) provides LMDB ↔ JSON round trips with validated, atomic imports.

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
| **LMDB (mmap B+tree)** | Fastest (zero-copy mmap; 2.6–3.5× faster than SQLite on 1M path/hash lookups) | ACID single-writer MVCC transactions, crash-safe | OS-managed page cache (no heap DOM) | `liblmdb-dev` and `python3-lmdb` installed; manual secondary DBIs | **Selected primary catalog (`filededup.lmdb/`)** |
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
- Configuration (`config/scoring_rules.json`)
- Human-readable summaries and schemas
- Lossless catalog interchange through `db_to_json` (LMDB → JSON) and `json_to_db --catalog` (JSON → LMDB)
- Backward-compatible legacy inventory/metadata import through `json_to_db`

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
                          │  ├── by_duration   (uint64 duration-ms -> DUPSORT uint64 file_id)
                          │  ├── dup_groups    (uint64 group_id -> group record + members)
                          │  ├── recs          (uint64 group_id -> recommendation + scores)
                          │  ├── operations    (uint64 op_id -> audit / rollback entry)
                          │  └── errors        (uint64 err_id -> structured error record)
                          └──► db_to_json → versioned JSON → json_to_db --catalog → LMDB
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
- **Concurrency & batching:** Multiple tools/processes may write concurrently. LMDB serializes their write transactions; readers can continue concurrently via MVCC. Within a process, worker threads perform filesystem I/O, hashing, and media decoding in parallel, with bounded batches (typically ~1,000–5,000 records) to limit transaction duration and memory. Handle `MDB_MAP_FULL` by aborting, growing the map, and retrying the batch.

#### 13.4 Proposed LMDB Named Sub-Database Schema (v2.0)

`mdb_env_set_maxdbs(env, 32)` (leaves headroom for future indexes).

| Sub-DB (`dbi`) | Flags | Key Format | Value Format | Purpose |
| --- | --- | --- | --- | --- |
| `meta` | default | ASCII string (`"schema_version"`, `"next_file_id"`, `"next_group_id"`, `"next_op_id"`, `"next_err_id"`) | Small scalar / UTF-8 string | Versioning, monotonic ID counters, workflow metadata |
| `files` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Packed `FileRecord` header (`size_bytes`, `device_id`, `inode`, `mtime_ns`, `ctime_ns`, `permissions`, `category`, `scan_status`, `metadata_state`, `hash_state`, `full_sha256[32]`, `partial_sha256[32]`, `phash`, `dhash`, `path_len`) + UTF-8 `path` bytes (supports up to ~4 GiB) | Primary file record, hashes, incremental state |
| `metadata` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Versioned binary `MediaMetadata` (`width`, `height`, `duration_seconds`, `frame_rate`, `audio_bitrate`, `sample_rate`, `non_null_field_count`, `total_field_count`, `raw_source`, `date_timezone_status` [`utc`/`offset`/`geo`/`geo_ambiguous`/`unknown`], plus length-prefixed UTF-8 strings: `date_time_original`, `video_codec`, `audio_codec`, `camera_make`, `camera_model`, `title`, `artist`, `album`, `author`; planned schema extension for §3.2 geolocation: `has_gps`, `gps_latitude`, `gps_longitude`, `gps_timezone`) | Compact hot metadata record |
| `metadata_raw` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Optional compressed `exif` + `ffprobe` payload (only written with `--store-raw-metadata`) | Cold raw provenance |
| `fingerprints` | `MDB_INTEGERKEY` | `uint64_t file_id` (8 B) | Packed frame `uint64_t` pHashes + audio fingerprint vector | Cached video/audio similarity features |
| `by_path` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B `SHA-256(path)` | 8 B `uint64_t file_id` | Exact path lookup (handles `PATH_MAX = 4096` safely) |
| `by_sha256` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B raw `full_sha256` | 8 B `uint64_t file_id` | Exact content-hash lookup & duplicate grouping |
| `by_partial` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 32 B raw `partial_sha256` | 8 B `uint64_t file_id` | Prefilter buckets for large same-size files |
| `by_size` | `MDB_INTEGERKEY \| MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | `uint64_t size_bytes` (8 B) | 8 B `uint64_t file_id` | Fast exact-duplicate size grouping & zero-byte lookup (`size == 0`) |
| `by_dev_inode` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 16 B `(device_id, inode)` | 8 B `uint64_t file_id` | Incremental scan rename/move tracking |
| `by_meta_state` | `MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | 1 B enum (`pending`, `done`, `error`, `skipped`) | 8 B `uint64_t file_id` | Resumable chunked metadata extraction |
| `by_duration` | `MDB_INTEGERKEY \| MDB_DUPSORT \| MDB_DUPFIXED \| MDB_INTEGERDUP` | `uint64_t` duration milliseconds | 8 B `uint64_t file_id` | Sliding-window range scan for video/audio similarity |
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

> **Status:** Implemented (delivered as part of M0–M5).

The storage migration (M0–M5) also included these companion algorithmic and I/O improvements:
1. **Batched, resumable `metadata_extractor`:**
   - Pull pending `file_id`s from `by_meta_state[pending]` in chunks (e.g. 500–2,000 files).
   - Use unique temp argfiles for `exiftool` subprocess batches. (`third_party/cpp_exiftool/` is vendored in the repo but **not built or linked** — no CMake target references it — so do not plan around its persistent pipe.)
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
   - `file_organizer` / `file_renamer`: read zero-byte files from `by_size[0]` and move targets from `recs`. Journal intent before filesystem changes, verify the resulting file, then update `files.path` + `by_path` and mark the operation complete. Reconcile pending journal entries after interruption; report missing or conflicting catalog/filesystem entries for review.
   - `reporter`: stream compact cursors over `files`, `dup_groups`, `recs`, `operations`, and `errors` (or read maintained counters from `meta`).

#### 13.6 Phased Migration Strategy

Keep existing JSON tests and CLI workflows working throughout migration until cutover is verified.

- [x] **M0 — Dependency & Core Store** (completed)
- [x] **M1 — Scanner & Metadata Extractor** (completed)
- [x] **M2 — Duplicate Detector** (completed)
- [x] **M3 — Evaluator, Organizer, Renamer, Reporter** (completed)
- [x] **M4 — Verification & Benchmarks** (completed)
- [x] **M5 — Bidirectional JSON Catalog Interchange** (completed)

| Phase | Scope | Key Deliverables | Exit Criteria |
| --- | --- | --- | --- |
| **M0 — Dependency & Core Store (completed)** | Finish and harden the existing `core/catalog_store.{hpp,cpp}` and tests: map growth, codecs, secondary-index updates, path/hash lookups, concurrent process writers, recovery journal support, and separate create-new versus open-existing behavior. Add explicit `catalog init`; normal tool opens must not create a catalog. | Catalog store library + tests for CRUD, `>511 B` paths, duplicate hashes, map growth, writer contention, recovery, and missing/invalid catalog errors | Builds cleanly; all catalog tests pass; writer contention and recovery behavior verified; the catalog API fails clearly without creating anything when a catalog is missing or invalid. Tool-level checks are verified in M1/M3 |
| **M1 — Scanner & Metadata Extractor (completed)** | Make LMDB the default for both tools and `--storage json` the selectable legacy mode. LMDB mode opens the existing catalog only (default `filededup.lmdb`); a separate explicit init command creates it. Compute/reuse full SHA-256 for every successfully completed metadata record (mandatory, no skip flag); index `by_path` + `by_sha256`. Implement incremental `(device_id, inode, size_bytes, mtime_ns)` diffing, chunked `exiftool` batches, parallel `ffprobe`, and opt-in `--store-raw-metadata`. Add JSON-to-LMDB migration tooling where needed. | Resumable scanner and metadata extractor in both storage modes, with hashes always present for completed metadata records | Unchanged files are skipped efficiently; missing catalogs fail without being created; interrupted extraction resumes; successful metadata records are queryable by path and hash; hash failures are explicit errors |
| **M2 — Duplicate Detector (completed)** | Add `DuplicateDetectorEngine::run(CatalogStore&, DetectorConfig)` alongside existing JSON overload. Reuse/persist `by_size`, `by_partial`, `by_sha256`, `phash`/`dhash`, and `fingerprints`. Add multi-index hashing for images and `by_duration` range-window matching for video/audio. | DB-backed `duplicate_detector` | Matches exact/similar group output of existing `test_duplicates`; measurable speedup & bounded RAM on 10k–100k synthetic dataset |
| **M3 — Evaluator, Organizer, Renamer, Reporter (completed)** | Make LMDB the default for all remaining tools and preserve JSON execution via `--storage json`. Every LMDB tool opens existing catalogs only, using indexed lookups and recoverable operation journaling. Update `tools/display_metadata.py` with the same default, missing-catalog failure behavior, pagination, and JSON compatibility. | All 7 C++ tools + Python helper support both modes | End-to-end default LMDB workflow and selectable JSON workflow; missing catalogs fail clearly without creation; interrupted operations reconcile and missing/conflicting entries are logged |
| **M4 — Verification & Benchmarks (completed)** | Benchmark synthetic catalogs (10k, 100k, 1M rows) on documented hardware/storage, cold and warm cache, comparing wall time, peak RSS, and disk size. Verify index integrity and both storage modes. | Benchmark report (`reports/m4_benchmark_report.md`) + integrity checker (`filededup catalog check`) + `benchmark_catalog` + updated docs and CI workflow (`.github/workflows/ci.yml`) | Correct output parity on shared fixtures; no unbounded application heap growth; measured ext4 performance published in `reports/m4_benchmark_report.md` |
| **M5 — Bidirectional JSON Catalog Interchange (completed)** | Add `tools/db_to_json.cpp`, shared core catalog JSON codecs, `schemas/catalog.schema.json`, and canonical `json_to_db --catalog` import while retaining legacy import flags. Export/import all primary records with deterministic, bounded-memory streaming and rebuild secondary indexes through `CatalogStore`. Update CMake, CLI documentation, and CI. | `db_to_json` + extended `json_to_db` + interchange schema + round-trip tests | Scanner and metadata catalogs survive LMDB → JSON → LMDB → JSON round trips semantically unchanged; all primary records and counters are preserved; indexes pass `catalog check`; malformed/incomplete imports and existing destinations fail safely without partial output |

#### 13.7 Compatibility & Rollback Plan

- **Dual-mode operation:** Every tool defaults to `--storage lmdb` with `--db <catalog.lmdb>` (default `filededup.lmdb`), opens only an existing catalog, and fails clearly if it is missing or invalid. Use the explicit `filededup catalog init --db <path>` command to create one. Every tool supports `--storage json` with the existing JSON flags; JSON code remains supported after LMDB becomes the default.
- **No silent data loss:** `tools/db_to_json` will export a complete, versioned catalog snapshot to `file_catalog.json`, and `tools/json_to_db --catalog` will recreate LMDB from that document with validated records and rebuilt indexes. Existing `tools/json_to_db --inventory/--metadata` imports remain available for legacy manifests, but are not considered lossless catalog round trips. The canonical JSON remains usable with standard tools such as `jq` and Python.
- **Safe default:** Raw EXIF/ffprobe blobs are excluded by default to keep `data.mdb` compact (~200–350 MiB per 1M files with full `path` + `sha256` indexes, vs. multi-GB raw JSON), with `--store-raw-metadata` available when full provenance is needed.
- **Backup/copy caveat:** Copy LMDB catalogs with `mdb_copy` (or while no writer is active) rather than naive live copying during writes, so sparse `data.mdb` stays consistent and compact.

## 14. Linux Local Installation & Directory Layout

Because the tools target Linux, installation follows standard Linux filesystem hierarchy conventions under `/usr/local` via CMake `GNUInstallDirs`.

### 14.1 Standard Installation Commands

Install the build prerequisites before configuring. On Debian/Ubuntu:

```bash
sudo apt install -y build-essential cmake pkg-config \
  liblmdb-dev nlohmann-json3-dev libssl-dev
```

The `nlohmann-json3-dev` package provides **nlohmann/json**, the external library used for all JSON parsing/serialization. Configure fails with a clear `find_package(nlohmann_json)` error if it is not installed (see README §Prerequisites & Setup). Then build and install:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build
```

- **User-local install (no `sudo`):** pass `-DCMAKE_INSTALL_PREFIX="$HOME/.local"` during configure and ensure `$HOME/.local/bin` is in `PATH`.
- **Staged install (packaging):** run `DESTDIR=/path/to/stage cmake --install build`.

### 14.2 Installed Directory Layout (`/usr/local`)

```text
/usr/local/
├── bin/
│   ├── filededup
│   ├── metadata_extractor
│   ├── duplicate_detector
│   ├── duplicate_evaluator
│   ├── file_organizer
│   ├── file_renamer
│   ├── reporter
│   ├── json_to_db
│   ├── db_to_json
│   ├── benchmark_catalog
│   ├── display_metadata.py
│   ├── list_duplicates.py
│   └── progress_server.py
├── etc/
│   └── filededup/
│       ├── settings.json
│       ├── scoring_rules.json
│       └── file_types.json
└── share/
    └── filededup/
        └── schemas/
            ├── inventory.schema.json
            ├── duplicates.schema.json
            └── catalog.schema.json
```

| CMake Variable | Default Path | Contents |
| --- | --- | --- |
| `CMAKE_INSTALL_BINDIR` | `/usr/local/bin` | All compiled CLI executables (`filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`, plus LMDB utilities `json_to_db`, `db_to_json`, `benchmark_catalog`) and executable Python helpers `display_metadata.py`, `list_duplicates.py`, and `progress_server.py` |
| `CMAKE_INSTALL_SYSCONFDIR/filededup` | `/usr/local/etc/filededup` | Default JSON configuration files (`settings.json`, `scoring_rules.json`, `file_types.json`) |
| `CMAKE_INSTALL_DATADIR/filededup/schemas` | `/usr/local/share/filededup/schemas` | JSON Schema definitions (`inventory.schema.json`, `duplicates.schema.json`, `catalog.schema.json`) |
| `CMAKE_INSTALL_DATADIR/filededup/tzdata` | `/usr/local/share/filededup/tzdata` | Offline timezone boundary spatial index for geolocation-based timezone resolution (§3.2), resolved relative to the executable location like installed config files; installed only when a generated dataset is supplied via `-DFILEDUP_TZDATA_FILE=...` (see `misc/generate_tz_boundaries.py`), otherwise resolution degrades gracefully to `unknown` |
| `CMAKE_INSTALL_MANDIR/man{1,5,7}` | `/usr/local/share/man/man{1,5,7}` | Unix reference manuals for every tool (`man1`), config formats (`man5`: `filededup-settings.5`, `filededup-scoring-rules.5`), and the toolkit overview (`man7`: `filededup.7`); installed from the `man/` tree by both `make install` and `cmake --install`, and validated by `tests/test_manpages.py` under `ctest` |

### 14.3 Packaging Hygiene & Runtime Behavior

- Internal static libraries (`libfilededup_*.a`, `libcatalog_store.a`, `libcatalog_interchange.a`, `liboperation_journal.a`, `libduplicate_detector_core.a`), unit/integration test binaries, and fetched dependencies (GoogleTest configured with `INSTALL_GTEST=OFF`) are excluded from installation.
- `duplicate_evaluator` searches `./config/scoring_rules.json` first when `--config` is not explicitly provided, then falls back to the installed rules resolved relative to the executable location (bindir-relative `FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR`, so `cmake --install --prefix` overrides are honored; configure-time `${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup/scoring_rules.json` is a fallback), and finally to built-in default weights.
- `filededup` searches `${HOME}/.config/filededup/settings.json` first when `--config` is not provided, then the installed settings resolved relative to the executable location (bindir-relative `FILEDEDUP_SYSCONFDIR_RELATIVE_TO_BINDIR`, so `cmake --install --prefix` overrides are honored; configure-time `${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup/settings.json` is a fallback), and finally built-in defaults if neither file exists; a candidate that exists but is invalid exits `2` without falling through.
- Installed tools can be invoked by name from any directory without `./build/` prefixes.
- **Documentation formats:** The project documentation is maintained in two README formats that carry the same content: `README.md` (Markdown, the canonical rendered version used by GitHub and other web renderers) and `README.txt` (plain text version for terminals, email, and printing, wrapped at 80 columns with code blocks verbatim). When `README.md` changes, the build regenerates `README.txt` from it automatically on every build (`make` / `cmake --build`, via `pandoc` when it is installed on the host, otherwise via the in-tree `misc/markdown_to_text.py` converter which is retained as the fallback; `README.md` is authoritative, `README.txt` is always its product, never the other way around) so the two versions stay in sync.

### 14.4 Verification & Uninstall

Verify the installation from any working directory:

```bash
which filededup
filededup --help
display_metadata.py --help
man filededup
man duplicate_evaluator
```

Manuals under `${CMAKE_INSTALL_MANDIR}` (default `/usr/local/share/man`) are found by `man <tool>` immediately after installing; run `sudo mandb -q` to refresh `apropos`/`man -k` caches.

To uninstall files installed via CMake, remove entries listed in `build/install_manifest.txt`:

```bash
sudo xargs rm -f < build/install_manifest.txt
sudo rmdir /usr/local/etc/filededup /usr/local/share/filededup/schemas /usr/local/share/filededup 2>/dev/null || true
```
