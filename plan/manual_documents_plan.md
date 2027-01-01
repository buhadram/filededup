# Plan: Unix/Linux Reference Manual Pages (`man`) for All `filededup` Tools

**Status:** Proposed
**Date:** 2026-12-29
**Branch:** `feature/manual_documents`

## Goal

Provide complete, Unix/Linux reference manuals (`man(1)` / `man-db` compatible) for every installed `filededup` command and its configuration formats, installed automatically alongside the executables when running `make install` or `cmake --install`:

1. Running `man <tool>` (for example, `man duplicate_evaluator`, `man filededup`, `man file_renamer`, `man list_duplicates.py`, or `man list_duplicates`) displays a thorough manual page covering purpose, workflow context, every command-line option with its default/constraints, concrete examples demonstrating every argument, exit codes, files, environment variables, caveats, and cross-references.
2. Provide Section 5 configuration-format manuals (`filededup-settings(5)`, `filededup-scoring-rules(5)`) and a Section 7 suite overview (`filededup(7)`).
3. Author manuals directly in portable `roff` `man(7)` format following the conventions of `man-db` (<https://gitlab.com/man-db/man-db/>) and `man-pages(7)` — requiring **zero new build-time dependencies** (no Pandoc, Sphinx, or Ruby).
4. Integrate installation into `CMakeLists.txt` via `GNUInstallDirs` (`CMAKE_INSTALL_MANDIR`, defaulting to `<prefix>/share/man`), so both `make install` (with the Unix Makefiles generator) and `cmake --install` install all manuals to the active install prefix and record them in `install_manifest.txt`.
5. Add automated validation tests (`groff` warning check, `lexgrog` indexing check, flag-coverage parity against `--help`, and staged-install `man -M` resolution check) so manual pages never drift out of sync with the tools.

---

## Current State (from the code)

- **`CMakeLists.txt`:**
  - Line 7 includes `GNUInstallDirs`, which already defines `CMAKE_INSTALL_MANDIR` (defaulting to `${CMAKE_INSTALL_DATAROOTDIR}/man`, i.e., `share/man` -> `/usr/local/share/man` under the default prefix `/usr/local`, or `<prefix>/share/man` when overridden via `-DCMAKE_INSTALL_PREFIX` or `--prefix`).
  - Lines 262–297 install **13 CLI executables**:
    - Always installed (`RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}`): `filededup`, `metadata_extractor`, `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, `file_renamer`, `reporter`.
    - Conditionally installed when `HAVE_CATALOG_STORE` is true (`LMDB_FOUND`): `json_to_db`, `db_to_json`, `benchmark_catalog`.
    - Python CLI scripts (`install(PROGRAMS ... DESTINATION ${CMAKE_INSTALL_BINDIR})`): `display_metadata.py`, `list_duplicates.py`, `progress_server.py`.
  - Lines 286–297 also install 3 configuration files (`settings.json`, `scoring_rules.json`, `file_types.json` to `${CMAKE_INSTALL_SYSCONFDIR}/filededup`) and 3 JSON schemas (`inventory.schema.json`, `duplicates.schema.json`, `catalog.schema.json` to `${CMAKE_INSTALL_DATADIR}/filededup/schemas`).
  - **No manual pages exist** (`man/` does not exist, and `CMakeLists.txt` has no `CMAKE_INSTALL_MANDIR` install rules).
- **Repo-only script (out of scope for installed manuals):** `tools/compute_phash.py` is not installed by `CMakeLists.txt`; it will not receive an installed man page.
- **Host `man-db` environment verified:**
  - `/etc/manpath.config` includes `MANDATORY_MANPATH /usr/local/share/man` and `MANPATH_MAP /usr/local/bin /usr/local/share/man`, so installing into `${CMAKE_INSTALL_MANDIR}` under `/usr/local` makes `man <tool>` work immediately with no `MANPATH` changes.
  - Per `manpath(5)` in `man-db`, custom prefixes (such as `$HOME/.local`) automatically map `<prefix>/bin` on `$PATH` to `<prefix>/share/man` as well.
  - Verified empirically with `man-db`: a file named `man1/display_metadata.py.1` is found directly by `man display_metadata.py` (because `py` is not a manual section), and a one-line roff `.so` link `man1/display_metadata.1` containing `.so man1/display_metadata.py.1` additionally makes `man display_metadata` (without `.py`) work transparently.

---

## Design

### 1. Reference Format & Authoring Conventions (following `man-db` and `man-pages(7)`)

Author all pages as native `man(7)` roff source files, matching the structure and macro usage of `man-db`'s own manuals (`man/man1/man.man1`, `man/man1/apropos.man1`, `man/man5/manpath.man5` at <https://gitlab.com/man-db/man-db/>):

#### File & Header Conventions
- **Preprocessor line:** Put `'\" t` as line 1 **only** on pages containing `tbl` tables (`.TS` / `.TE`) so `man-db` invokes `tbl(1)` automatically (same pattern as `man.man1`). Omit it on pages without tables.
- **Header comment:** Brief `.\"` comment noting the tool/file documented and project license.
- **Title macro (`.TH`):**
  ```roff
  .TH DUPLICATE_EVALUATOR 1 "2026-12-29" "filededup" "User Commands"
  ```
  - Field 1: uppercase page name.
  - Field 2: section number (`1`, `5`, or `7`).
  - Field 3: ISO 8601 date (`YYYY-MM-DD`).
  - Field 4: source/project name (`filededup`).
  - Field 5: manual title (`User Commands` for section 1, `File Formats Manual` for section 5, `Miscellaneous Information Manual` for section 7).

#### Standard Section Order (per `man(1)` and `man-pages(7)`)
Every Section 1 manual page uses the following canonical sections in order:

1. **`.SH NAME`** — Single-line `name \- concise description` using escaped `\-` so `lexgrog(1)` and `mandb(8)` index the page cleanly for `whatis(1)` and `apropos(1)`.
2. **`.SH SYNOPSIS`** — Formal command-line grammar following `man(1)` typography:
   - `.B` (bold) for literal command and option names (e.g., `.B duplicate_evaluator`, `.B \-\-config`).
   - `.I` (italic/underline) for user-supplied placeholders (e.g., `.I path`, `.I N`).
   - `[ ... ]` for optional elements, `|` for mutually exclusive choices, `...` for repeatable items.
   - Separate mutually exclusive forms with `.br` (e.g., `filededup` scan vs. `filededup catalog init` vs. `filededup catalog check`).
3. **`.SH DESCRIPTION`** — Detailed technical overview: what the tool does, its role in the pipeline, LMDB vs. JSON mode behavior, safety guarantees (read-only vs. mutating, `OpenExisting` catalog policy, crash-recovery journaling, atomic writes, incremental behavior), and algorithms/scoring formulas where applicable.
4. **`.SH OPTIONS`** — Exhaustive reference for **every** option accepted by the tool, using `.TP` tagged paragraphs (grouped into `.SS` subsections for tools with many flags, such as `filededup` and `duplicate_detector`). Each option entry specifies:
   - Full flag spelling(s) and any aliases (e.g., `.BR \-\-output ", " \-\-out " " \fIpath\fR`).
   - Argument type, allowed values/range, and exact default.
   - Behavioral details, interaction with config files or other flags, and constraints (e.g., LMDB-only, mutually exclusive flags).
   - **A focused usage example** showing that specific option in action (inline via `.RS`/`.EX`...`.EE`/`.RE` or directly cross-referenced to a labeled example in `EXAMPLES` so every single argument has a concrete example).
5. **`.SH EXAMPLES`** — Copy-paste-ready shell recipes using `.RS` / `.EX` ... `.EE` / `.RE`, covering:
   - Default/minimal invocation.
   - One or more concrete examples for **every command-line argument** (including combinations and edge cases such as `--dry-run`, `--storage json`, `--no-hash`, `--fill-date-from-filename --no-rename`, `--list-files --format csv`, `--zero-size` piped to `xargs`, etc.).
   - Expected stdout/file outputs where helpful.
6. **`.SH "EXIT STATUS"`** — Exact exit codes matching the C++/Python source (`.TP` list for `0`, `1`, `2`, etc.).
7. **`.SH ENVIRONMENT`** — Environment variables consulted (included when relevant: e.g., `HOME` in `filededup(1)`, `PATH` for `exiftool`/`ffprobe`/`db_to_json`, `MANPATH` in `filededup(7)`).
8. **`.SH FILES`** — Config files, lookup search order (including relocated-prefix behavior), default catalog/manifest paths, and schema paths.
9. **`.SH NOTES`** (or **`.SH CAVEATS`** / **`.SH SECURITY`** when applicable) — Operational caveats (e.g., `filededup` does not remove deleted files from LMDB; `progress_server.py` has no authentication or TLS; `file_organizer` moves rather than deletes; `file_renamer --fill-date-from-filename` rewrites embedded media tags).
10. **`.SH "SEE ALSO"`** — Cross-references using `.BR name (section)` linking related tools, section 5 config pages, and `filededup(7)`.

#### Roff Authoring Hygiene Rules
- Write literal ASCII hyphen-minus in options, code examples, and `NAME` separators as `\-` so UTF-8 terminals do not render copy-paste-breaking Unicode hyphens (`U+2010`).
- Escape literal backslashes as `\e` (critical for regex patterns such as `ire:\e.(jpe?g|heic)$` and `xargs \-d '\en'`).
- Prefix lines starting with `.` or `'` inside `.EX`/`.EE` blocks with `\&` (e.g., `\&./build/filededup` or `\&.git`) so roff never misinterprets them as macro calls.
- Put one sentence per line in prose (matches `man-db` and `man-pages(7)`, keeping diffs readable).
- Use only portable `man(7)` macros; do **not** copy `man-db`-internal `po4a` guards (`.if !'po4a'hide'`) or `%placeholder%` template tokens.
- Wrap descriptive `tbl` table cells in `T{` ... `T}` text blocks with `lx` (matching `man-db`'s `man.man1`) so tables fit cleanly inside 80-column terminals without `table wider than line length` warnings.
- Every page must pass `groff -man -t -Tutf8 -ww -z` (or `groff -man -Tutf8 -ww -z` without tables), `man --warnings=all -l`, and `lexgrog` with zero warnings.

---

### 2. Repository Directory Layout (`man/`)

Mirrors `man-db`'s own layout (`man/man1/`, `man/man5/`, `man/man7/`):

```text
man/
├── man1/
│   ├── filededup.1
│   ├── metadata_extractor.1
│   ├── duplicate_detector.1
│   ├── duplicate_evaluator.1
│   ├── file_organizer.1
│   ├── file_renamer.1
│   ├── reporter.1
│   ├── json_to_db.1
│   ├── db_to_json.1
│   ├── benchmark_catalog.1
│   ├── display_metadata.py.1
│   ├── display_metadata.1        (.so man1/display_metadata.py.1)
│   ├── list_duplicates.py.1
│   ├── list_duplicates.1         (.so man1/list_duplicates.py.1)
│   ├── progress_server.py.1
│   └── progress_server.1         (.so man1/progress_server.py.1)
├── man5/
│   ├── filededup-settings.5
│   └── filededup-scoring-rules.5
└── man7/
    └── filededup.7
```

**Why `.so` aliases for the three Python scripts?**
The scripts are installed as `display_metadata.py`, `list_duplicates.py`, and `progress_server.py`. Installing `<name>.py.1` makes `man display_metadata.py` work directly, and adding the one-line `.so` stub `<name>.1` (`.so man1/<name>.py.1`) means users who omit `.py` (`man display_metadata`, `man list_duplicates`, `man progress_server`) also get the manual cleanly.

**Why prefixed Section 5 names?**
`settings.5` or `scoring_rules.5` would risk colliding with other software installed under `/usr/local/share/man/man5/`. Using `filededup-settings(5)` and `filededup-scoring-rules(5)` keeps the global man namespace clean and matches standard Unix conventions (e.g., `gitattributes(5)`, `systemd.service(5)`).

---

### 3. Per-Manual Content Inventory

Every option listed below is verified directly against the current tool source code and `--help` output.

#### Section 1 — Executable Command Manuals (`man/man1/`)

| Page | Tool Source | Key Topics & Arguments to Document (with per-argument examples) |
| --- | --- | --- |
| **`filededup.1`** | `tools/scanner.cpp` | Three synopsis forms: scan (`[roots...] [options]`), `catalog init [--db]`, `catalog check [--db] [--json]`. All 16 scanner options: `--storage`, `--db`, `--batch-size`, `--config`, `--output`, `--progress-file`, `--follow-symlinks`, `--network-fs`, `--stat-sync`, `--io-retries`, `--io-retry-delay-ms`, `--no-hash`, `--threads`, `--workflow-id`, `--log-level`, `--log-file`, `-h`/`--help`. Explain config auto-lookup (`${HOME}/.config/filededup/settings.json` -> exe-relative `<prefix>/etc/filededup/settings.json` -> configure-time fallback -> built-in defaults), exit `2` on invalid config/pattern without fallback, default-on SHA-256 hashing, auto worker threads (`max(1, CPU - 1)` local, 1 network), incremental LMDB diffing (`added`/`updated`/`moved`/`unchanged`; deleted files are not pruned), CIFS/SMB/NFS remount-safe handling, and optional `filescanner` symlink note. |
| **`metadata_extractor.1`** | `tools/metadata_extractor.cpp` | All 11 options: `--storage`, `--db`, `--input`, `--output`/`--out`, `--batch-size`, `--threads`, `--max-batches`, `--store-raw-metadata`, `--log-level`, `--log-file`, `-h`/`--help`. Detail resumable batch processing (`MetadataState::Pending` -> `Done`/`Error`), mandatory full SHA-256 hashing (reusing scanner digest or computing via `core/hashing`), ExifTool batch extraction & zero-sentinel date skipping (`0000:00:00 00:00:00`), `ffprobe` video/audio extraction, raw metadata DBI storage, and exit codes (`0`, `1`, `2`). |
| **`duplicate_detector.1`** | `tools/duplicate_detector.cpp` | All 23 options (grouped into Storage & I/O, Mode Toggles, Image Similarity, Video Similarity, Audio Similarity): `--storage`, `--db`, `--inventory`/`--input`, `--metadata`, `--output`, `--progress-file`, `--threads` (`0`/auto or `>= 1`), `--exact-only`, `--no-exact`, `--no-images`, `--no-videos`, `--no-audio`, `--image-algorithm` (`both\|phash\|dhash`), `--image-threshold` (`0..64`, default `8`), `--image-dhash-threshold` (`0..64`, default `10`), `--image-aspect-tolerance` (default `0.15`), `--video-duration-tolerance` (default `2.0`), `--video-frames` (default `5`), `--video-frame-threshold` (`0..64`, default `10`), `--no-video-audio-fp`, `--audio-duration-tolerance` (default `2.0`), `--audio-fp-threshold` (`0..1`, default `0.85`), `-h`/`--help`. Explain multi-stage exact hashing (size -> partial -> full SHA-256), perceptual hash MIH, cached LMDB fingerprints, and live `--progress-file` monitoring. |
| **`duplicate_evaluator.1`** | `tools/duplicate_evaluator.cpp` | All 8 options: `--storage`, `--db`, `--groups`, `--inventory`, `--metadata`, `--config`, `--output`, `-h`/`--help`. Detail all 7 weighted scoring dimensions (with table of default weights summing to `1.00`: `metadata_completeness` 0.30, `original_date` 0.20, `resolution` 0.20, `format_quality` 0.10, `information_richness` 0.10, `filesystem_timestamp` 0.05, `filename_quality` 0.05), format-quality tier scores (RAW 100, PNG/TIFF 90, FLAC/WAV 90, MP4/MOV/MKV/PDF 80, JPEG/MP3 70, other 50), filename-quality heuristic, `review_score_gap` (default `10`), decision logic (`DUPLICATE`, `POSSIBLE_DUPLICATE`, `REVIEW`), tie-breaking, config lookup order (`./config/scoring_rules.json` -> exe-relative `<prefix>/etc/filededup/scoring_rules.json` -> baked fallback -> built-in defaults), and examples for every option. |
| **`file_organizer.1`** | `tools/file_organizer.cpp` | All 10 options: `--storage`, `--db`, `--inventory`, `--recommendations`, `--review-root` (default `File_Review`), `--output`, `--dry-run`, `--log-level`, `--log-file`, `-h`/`--help`. Emphasize non-destructive safety model (moves only `Move`-action files, never deletes), category subdirectories (`images`, `videos`, `audio`, `documents`, `other`), collision suffixing (`_1`, `_2`), cross-filesystem copy+verify+remove fallback, absolute path normalization, and LMDB crash-recovery journal reconciliation. |
| **`file_renamer.1`** | `tools/file_renamer.cpp` | All 12 options: `--storage`, `--db`, `--input`, `--metadata`, `--output`, `--suggestions` (default `rename_suggestions.json`), `--date-source` (`embedded\|filesystem-created\|filesystem-modified`, default `embedded`), `--lowercase`, `--dry-run`, `--fill-date-from-filename`, `--no-rename`, `-h`/`--help`. Detail `YYYY-MM-DD_HH-MM-SS_<original>` scheme, filename timestamp token reordering + 2-digit subsecond fraction, idempotency, collision suffixing, `--fill-date-from-filename` supported formats (images: `.jpg/.jpeg/.tif/.tiff/.png/.webp/.heic/.heif`; videos: `.mp4/.mov/.m4v/.3gp`), ExifTool atomic temp+verify+backup safety, `--no-rename` requirement (`--no-rename` without `--fill-date-from-filename` exits `2`), and crash-recovery journal. |
| **`reporter.1`** | `tools/reporter.cpp` | All 11 options: `--storage`, `--db`, `--inventory`, `--metadata`, `--groups`, `--recommendations`, `--operations`, `--renames`, `--list-files`, `--format` (`table\|csv`, default `table`), `-h`/`--help`. Detail summary mode metrics (both LMDB and JSON) vs. `--list-files` mode (LMDB-only, columns `file_id`, `path`, `created`, 12-char `sha256`, constant-memory two-pass aligned table vs. RFC 4180 CSV, usage-error constraints when combining `--format` without `--list-files` or `--list-files` with `--storage json`). |
| **`json_to_db.1`** *(LMDB only)* | `tools/json_to_db.cpp` | All 8 options: `--db`, `--inventory`, `--metadata`, `--catalog`, `--create`, `--store-raw-metadata`, `--batch-size` (default `1000`), `-h`/`--help`. Clearly separate canonical interchange import (`--catalog`, requires `--create` and non-existent `--db`, builds temporary catalog + validates + publishes atomically, mutually exclusive with legacy flags) from legacy `--inventory`/`--metadata` import (`OpenExisting` by default unless `--create`). |
| **`db_to_json.1`** *(LMDB only)* | `tools/db_to_json.cpp` | All 3 options: `--db` (default `filededup.lmdb`), `--output` (default `file_catalog.json`), `-h`/`--help`. Explain read-only snapshot export to canonical versioned interchange JSON (`schemas/catalog.schema.json`), preservation of all sub-DBIs and counters, and round-trip restore via `json_to_db --catalog`. |
| **`benchmark_catalog.1`** *(LMDB only)* | `tools/benchmark_catalog.cpp` | All 10 options: `--sizes` (default `10000,100000,1000000`), `--work-dir` (default `./bench_tmp`), `--lookups` (default `10000`), `--json-max-rows` (default `100000`), `--detector-max-rows` (default `100000`, `0` disables), `--heap-iterations` (default `3`), `--output`, `--markdown`, `--keep`, `-h`/`--help`. Explain synthetic catalog benchmarks, JSON DOM comparison baseline, cached detector cold/warm runs, heap stability checks, and system telemetry capture. |
| **`display_metadata.py.1`** (+ `display_metadata.1`) | `tools/display_metadata.py` | All 8 options: `--storage`, `--db`, `--input` (default `file_metadata.json`), `--offset` (default `0`), `--limit`, `--path`, `--sha256` (64 hex chars), `-h`/`--help`. Detail displayed columns, `by_path`/`by_sha256` indexed LMDB lookups, `python3-lmdb` / `python3-tabulate` dependencies (TSV fallback without `tabulate`), and exit codes (`0`, `1`, `2`). |
| **`list_duplicates.py.1`** (+ `list_duplicates.1`) | `tools/list_duplicates.py` | All 9 options: `--db`, `--catalog` (default `file_catalog.json`), `--output`/`--out` (default `duplicates.txt`, or `zero_size.txt` with `--zero-size`), `--db-to-json`, `--type` (repeatable: `exact`, `similar_image`, `similar_video`, `similar_audio`), `--limit`, `--zero-size`, `--quiet`, `-h`/`--help`. Detail `db_to_json` auto-detection order, duplicate-group text format, `--zero-size` bare one-path-per-line format + safe `xargs -d '\n' -r -a zero_size.txt rm -i --` cleanup recipe, atomic output writes, and flag conflict (`--zero-size` cannot combine with `--type` or `--limit`). |
| **`progress_server.py.1`** (+ `progress_server.1`) | `tools/progress_server.py` | All 7 options: `--progress-file` (default `scan_progress.json`), `--host` (default `127.0.0.1`), `--port` (default `8080`, `1..65535`), `--poll-ms` (default `1000`, `>= 200`), `--exit-on-complete`, `--quiet`, `-h`/`--help`. Document HTTP endpoints (`/`, `/index.html`, `/api/status`, `/healthz`), stale-terminal protection under `--exit-on-complete`, pairing with `filededup --progress-file` and `duplicate_detector --progress-file`, and security notice (no auth/TLS; bind loopback or use a reverse proxy). |

#### Section 5 — Configuration Format Manuals (`man/man5/`)

| Page | Config File | Key Contents |
| --- | --- | --- |
| **`filededup-settings.5`** | `config/settings.json` | Complete key-by-key reference (`roots`, `exclude_patterns`, `include_patterns`, `follow_symlinks`, `network_fs_mode`, `stat_sync`, `io_retries`, `io_retry_delay_ms`, `compute_hash`, `threads`, `output_path`, `progress_file`, `workflow_id`, `log_level`, `log_file`, `review_root`). Lookup order (`${HOME}/.config/filededup/settings.json` -> `<prefix>/etc/filededup/settings.json` -> built-in defaults), fail-fast exit `2` on invalid candidate, glob vs. `glob:` / `re:` / `regex:` / `ire:` / `iregex:` syntax table, JSON backslash escaping, directory pruning (`cache` vs. `cache/*`), `@eaDir` opt-in, and legacy `ignore_eadir` warning. |
| **`filededup-scoring-rules.5`** | `config/scoring_rules.json` | Complete reference for `weights` (all 7 keys + defaults) and `review_score_gap` (default `10`), lookup order (`./config/scoring_rules.json` -> `<prefix>/etc/filededup/scoring_rules.json` -> built-in defaults), silent fallback behavior on missing/malformed files, and example weight profiles (e.g., prioritizing resolution vs. original capture date). |

#### Section 7 — Suite Overview Manual (`man/man7/`)

| Page | Purpose | Key Contents |
| --- | --- | --- |
| **`filededup.7`** | Toolkit overview & workflow guide | High-level architecture of the `filededup` suite, 9-step deduplication workflow from `catalog init` through `file_renamer`, LMDB vs. JSON dual-mode guide, summary table of all 13 commands (which ones are read-only vs. mutating), safety checklist (`--dry-run`, `mdb_copy` backup, non-destructive `File_Review`), Synology/NAS tips, and `SEE ALSO` directory of all Section 1 and Section 5 manuals. |

---

### 4. Reference Example (Target Style for `man/man1/duplicate_evaluator.1`)

Below is an abridged illustration of the exact roff format, macro style, and level of detail planned for each tool (modeled directly on `man-db` manuals):

```roff
'\" t
.\" Man page for duplicate_evaluator
.\" Part of the filededup toolkit.
.TH DUPLICATE_EVALUATOR 1 "2026-12-29" "filededup" "User Commands"
.SH NAME
duplicate_evaluator \- score duplicate groups and recommend files to keep or move
.SH SYNOPSIS
.B duplicate_evaluator
.RB [ \-\-storage
.IR lmdb | json ]
.RB [ \-\-db
.IR path ]
.RB [ \-\-config
.IR path ]
.RB [ \-\-groups
.IR path ]
.RB [ \-\-inventory
.IR path ]
.RB [ \-\-metadata
.IR path ]
.RB [ \-\-output
.IR path ]
.br
.B duplicate_evaluator
.BR \-h " | " \-\-help
.SH DESCRIPTION
.B duplicate_evaluator
reads duplicate file groups produced by
.BR duplicate_detector (1),
computes a weighted quality score for every member file in each group,
and emits a recommendation specifying which copy to keep and which copies
are candidates to move to a review folder with
.BR file_organizer (1).
.B duplicate_evaluator
never moves, renames, or deletes files on disk.
.PP
In the default LMDB storage mode
.RB ( "\-\-storage lmdb" ),
the tool opens an existing catalog, reads the
.IR duplicate_groups ,
.IR files ,
and
.I metadata
tables, and replaces the
.I recommendations
table in a single write transaction.
In JSON mode
.RB ( "\-\-storage json" ),
it reads JSON manifests and writes a recommendations manifest.
.PP
Each member file is scored on a 0\(en100 scale using seven weighted criteria
(see
.BR filededup\-scoring\-rules (5)):
.TS
tab (@);
lb lb lb
l r lx.
Factor@Weight@Metric
_
metadata_completeness@0.30@T{
Percentage of populated metadata fields.
T}
original_date@0.20@T{
100 if original capture date is present, else 0.
T}
resolution@0.20@T{
Pixel count relative to the largest image/video in the group.
T}
format_quality@0.10@T{
Tiered score by extension (RAW 100, PNG/TIFF/FLAC/WAV 90, MP4/PDF 80, JPEG/MP3 70, other 50).
T}
information_richness@0.10@T{
File size relative to the largest member in the group.
T}
filesystem_timestamp@0.05@T{
Baseline 50 (exact duplicates tie-break toward the oldest filesystem birth
timestamp when the catalog recorded a true birth time; ignored when birth
time is unavailable).
T}
filename_quality@0.05@T{
85 for descriptive names (60 for IMG_/DSC names), +10 if longer than 20 chars (max 100).
T}
.TE
.SH OPTIONS
.TP
.BI \-\-storage " mode"
Select the storage backend:
.B lmdb
(default) or
.BR json .
.RS
.EX
duplicate_evaluator \-\-storage json \-\-groups duplicate_groups.json \e
    \-\-inventory file_inventory.json \-\-metadata file_metadata.json \e
    \-\-output duplicate_recommendations.json
.EE
.RE
.TP
.BI \-\-db " path"
Path to an existing LMDB catalog directory (default:
.IR filededup.lmdb ).
Used only in LMDB mode; the catalog is never created implicitly.
.RS
.EX
duplicate_evaluator \-\-db /var/lib/filededup/photos.lmdb
.EE
.RE
.TP
.BI \-\-config " path"
Path to a JSON scoring rules file (see
.BR filededup\-scoring\-rules (5)).
When omitted, lookup order is
.IR ./config/scoring_rules.json ,
then
.I <installation\ root>/etc/filededup/scoring_rules.json
(resolved relative to the executable location; default
.IR /usr/local/etc/filededup/scoring_rules.json ),
and finally built-in default weights.
.RS
.EX
duplicate_evaluator \-\-db photos.lmdb \-\-config ~/custom_scoring_rules.json
.EE
.RE
.\" ... remaining options (--groups, --inventory, --metadata, --output, -h/--help) ...
.SH EXAMPLES
.PP
Evaluate duplicates in the default LMDB catalog using installed scoring rules:
.RS
.EX
duplicate_evaluator
.EE
.RE
.PP
Evaluate a specific catalog with a custom scoring configuration:
.RS
.EX
duplicate_evaluator \-\-db /data/photos.lmdb \-\-config /etc/filededup/my_rules.json
.EE
.RE
.PP
Run in JSON mode specifying every manifest path explicitly:
.RS
.EX
duplicate_evaluator \-\-storage json \e
    \-\-groups out/duplicate_groups.json \e
    \-\-inventory out/file_inventory.json \e
    \-\-metadata out/file_metadata.json \e
    \-\-config config/scoring_rules.json \e
    \-\-output out/duplicate_recommendations.json
.EE
.RE
.SH "EXIT STATUS"
.TP
.B 0
Evaluation completed and recommendations were written.
.TP
.B 1
Operational error (missing/invalid LMDB catalog, write transaction failure, or output write failure).
.TP
.B 2
Invalid command-line argument or LMDB support unavailable in this build.
.SH FILES
.TP
.I ./config/scoring_rules.json
First scoring rules candidate checked when
.B \-\-config
is omitted.
.TP
.I <prefix>/etc/filededup/scoring_rules.json
Installed scoring rules fallback (default
.IR /usr/local/etc/filededup/scoring_rules.json ),
resolved relative to the executable location.
.SH "SEE ALSO"
.BR duplicate_detector (1),
.BR file_organizer (1),
.BR reporter (1),
.BR filededup\-scoring\-rules (5),
.BR filededup (7)
```

---

### 5. Build & Install Integration (`CMakeLists.txt`)

Add manual installation rules right after the existing `install(FILES ... schemas/ ...)` block in `CMakeLists.txt`:

```cmake
install(FILES
    man/man1/filededup.1
    man/man1/metadata_extractor.1
    man/man1/duplicate_detector.1
    man/man1/duplicate_evaluator.1
    man/man1/file_organizer.1
    man/man1/file_renamer.1
    man/man1/reporter.1
    man/man1/display_metadata.py.1
    man/man1/display_metadata.1
    man/man1/list_duplicates.py.1
    man/man1/list_duplicates.1
    man/man1/progress_server.py.1
    man/man1/progress_server.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
)
if(HAVE_CATALOG_STORE)
    install(FILES
        man/man1/json_to_db.1
        man/man1/db_to_json.1
        man/man1/benchmark_catalog.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
    )
endif()
install(FILES
    man/man5/filededup-settings.5
    man/man5/filededup-scoring-rules.5
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man5
)
install(FILES
    man/man7/filededup.7
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man7
)
```

#### Installation Behavior
- **`make install` and `cmake --install`:** With CMake's Unix Makefiles generator (`cmake -S . -B build`), both `sudo make -C build install` (or `cd build && sudo make install`) and `sudo cmake --install build` execute the exact same `install(...)` rules.
- **Default prefix (`/usr/local`):** Installs to `/usr/local/share/man/man1/`, `/usr/local/share/man/man5/`, and `/usr/local/share/man/man7/`. Because `/usr/local/share/man` is in `MANDATORY_MANPATH` in `/etc/manpath.config`, `man duplicate_evaluator` works immediately after install.
- **Custom prefix (`-DCMAKE_INSTALL_PREFIX="$HOME/.local"` or `cmake --install build --prefix <prefix>`):** Installs to `<prefix>/share/man/man{1,5,7}/`. When `<prefix>/bin` is on `$PATH`, `man-db` automatically searches `<prefix>/share/man` (per `manpath(5)`).
- **Staged packaging (`DESTDIR=/stage make -C build install` or `DESTDIR=/stage cmake --install build`):** Cleanly installs into `/stage/usr/local/share/man/...` without running host-side `mandb` hooks.
- **No post-install `mandb` CMake hook:** Running `mandb` inside `install(CODE ...)` would fail or mutate host state during `DESTDIR=` staged installs, non-root installs, and container builds. `man <tool>` already finds newly installed pages without `mandb`; document `sudo mandb -q` in `README.md` as an optional step to refresh `man -k` / `apropos` caches.
- **Docker image (`deployment/Dockerfile`):** `COPY --from=build /usr/local/ /usr/local/` automatically carries the man pages cleanly (small plain-text files, ~100 KiB total) without requiring `groff` or `man-db` in either build or runtime stage.
- **Uninstall:** CMake automatically records every installed man page in `build/install_manifest.txt`, so the existing `xargs rm -f < build/install_manifest.txt` command removes them cleanly.

---

### 6. Documentation Updates

1. **`README.md`:**
   - **Installed Directory Layout table:** Add `/usr/local/share/man/man{1,5,7}/` listing the installed manual pages.
   - **Verify Installation section:** Add `man filededup`, `man duplicate_evaluator`, `man 5 filededup-settings`, `man 7 filededup`, and note optional `sudo mandb -q` for `man -k filededup` (`apropos`).
   - **Installation command note:** Note that `sudo make -C build install` works equivalently to `sudo cmake --install build` when using Makefiles, and mention `man -l man/man1/<tool>.1` for previewing manuals straight from the source tree before installing.
2. **`plan/Intelligent_File_Deduplication_Development_Plan.md`:**
   - Update §14.2 directory layout tree and CMake variable table with `CMAKE_INSTALL_MANDIR` (`/usr/local/share/man`) and §14.4 verification commands.

---

## Files to Create / Modify

| File | Action | Purpose |
| --- | --- | --- |
| `man/man1/filededup.1` | Create | Full reference manual for scanner + `catalog init` / `catalog check` |
| `man/man1/metadata_extractor.1` | Create | Full reference manual for `metadata_extractor` |
| `man/man1/duplicate_detector.1` | Create | Full reference manual for `duplicate_detector` |
| `man/man1/duplicate_evaluator.1` | Create | Full reference manual for `duplicate_evaluator` |
| `man/man1/file_organizer.1` | Create | Full reference manual for `file_organizer` |
| `man/man1/file_renamer.1` | Create | Full reference manual for `file_renamer` |
| `man/man1/reporter.1` | Create | Full reference manual for `reporter` |
| `man/man1/json_to_db.1` | Create | Full reference manual for `json_to_db` |
| `man/man1/db_to_json.1` | Create | Full reference manual for `db_to_json` |
| `man/man1/benchmark_catalog.1` | Create | Full reference manual for `benchmark_catalog` |
| `man/man1/display_metadata.py.1` | Create | Full reference manual for `display_metadata.py` |
| `man/man1/display_metadata.1` | Create | `.so` alias to `man1/display_metadata.py.1` |
| `man/man1/list_duplicates.py.1` | Create | Full reference manual for `list_duplicates.py` |
| `man/man1/list_duplicates.1` | Create | `.so` alias to `man1/list_duplicates.py.1` |
| `man/man1/progress_server.py.1` | Create | Full reference manual for `progress_server.py` |
| `man/man1/progress_server.1` | Create | `.so` alias to `man1/progress_server.py.1` |
| `man/man5/filededup-settings.5` | Create | Configuration format manual for `settings.json` |
| `man/man5/filededup-scoring-rules.5` | Create | Configuration format manual for `scoring_rules.json` |
| `man/man7/filededup.7` | Create | Toolkit overview, workflow guide, and manual index |
| `CMakeLists.txt` | Modify | Install `man/man{1,5,7}/*` to `${CMAKE_INSTALL_MANDIR}/man{1,5,7}`; register man-page validation CTest |
| `tests/test_manpages.py` | Create | Automated test validating roff syntax (`groff -ww`), `lexgrog` parsing, required sections, `--help` flag coverage parity, and `man -M` lookup |
| `README.md` | Modify | Document installed man pages, `man <tool>` verification, and `man -l` preview |
| `plan/Intelligent_File_Deduplication_Development_Plan.md` | Modify | Add `CMAKE_INSTALL_MANDIR` to §14 installation layout and verification |

---

## Testing & Verification Plan

### Automated Test (`tests/test_manpages.py`, wired via `add_test` in `CMakeLists.txt`)

Run automatically under `ctest --test-dir build --output-on-failure`:

1. **Completeness check:** Every installed CLI tool has a matching `man/man1/<tool>.1`, every `.so` alias points to an existing target file, and all Section 5 / Section 7 pages exist.
2. **Required-section check:** Every non-`.so` page contains `.TH`, `.SH NAME`, `.SH SYNOPSIS` (for section 1), `.SH DESCRIPTION`, `.SH OPTIONS` (for section 1), `.SH EXAMPLES`, `.SH "EXIT STATUS"` (for section 1), and `.SH "SEE ALSO"`.
3. **Option-coverage parity check:** Invoke each built/source tool with `--help`, extract every `--flag` option, and verify each flag is documented in its man page (preventing drift when flags are added/removed in future PRs).
4. **Roff warning check (when `groff` is available):** Run `groff -man -t -Tutf8 -ww -z <page>` (using `-t` when `'\" t` is present) on every non-`.so` page and assert exit code `0` and empty stderr.
5. **`man-db` indexing check (when `lexgrog` is available):** Run `lexgrog <page>` on every non-`.so` page and assert exit code `0` (verifies `NAME` section parses for `mandb`/`whatis`/`apropos`).
6. **Live `man` resolution & render check (when `man` is available):** Run `man -M <repo>/man -w <name>` and `man --warnings=all -M <repo>/man -P cat <name>` for every tool, `.so` alias (`display_metadata`, `list_duplicates`, `progress_server`), Section 5 page, and `7 filededup`, asserting exit `0`, non-empty rendered output, and zero formatter warnings.

### Manual & Install Verification

1. **Clean build + full test suite:**
   ```bash
   cmake -S . -B build
   cmake --build build -j
   ctest --test-dir build --output-on-failure
   ```
2. **Staged install via `make install` AND `cmake --install --prefix`:**
   ```bash
   make -C build DESTDIR=/tmp/opencode/man-make-stage install
   cmake --install build --prefix /tmp/opencode/man-prefix-stage
   ```
   Confirm `share/man/man1/`, `share/man/man5/`, and `share/man/man7/` contain all 19 installed files (16 in `man1`, 2 in `man5`, 1 in `man7`) and that `build/install_manifest.txt` lists them.
3. **End-to-end `man` & `apropos` check against the staged install:**
   ```bash
   man -M /tmp/opencode/man-prefix-stage/share/man duplicate_evaluator
   man -M /tmp/opencode/man-prefix-stage/share/man display_metadata.py
   man -M /tmp/opencode/man-prefix-stage/share/man display_metadata
   man -M /tmp/opencode/man-prefix-stage/share/man 5 filededup-settings
   man -M /tmp/opencode/man-prefix-stage/share/man 7 filededup
   ```
   Inspect rendered output at 80 columns (`MANWIDTH=80`) to verify clean tables, wrapping, indentation, and copy-pasteable ASCII hyphens in all command examples.
4. **Optional `mandb` cache check on the staged tree:**
   Verify `mandb -c /tmp/opencode/man-prefix-stage/share/man` succeeds with zero warnings and `man -M /tmp/opencode/man-prefix-stage/share/man -k filededup` lists the installed manuals.
5. **No-LMDB conditional build check (or CMake inspection):**
   Confirm `json_to_db.1`, `db_to_json.1`, and `benchmark_catalog.1` install only when `HAVE_CATALOG_STORE` is true, matching their executables.

---

## Edge Cases & Risks

1. **Hyphen vs. minus copy-paste bug in roff:** Unescaped `-` in `man(7)` renders as Unicode hyphen (`U+2010`) on UTF-8 locales, breaking commands pasted from `man` into a shell. Mitigated by escaping every option/code hyphen as `\-` and checking rendered UTF-8 output in `tests/test_manpages.py` (optionally verifying no U+2010 appears inside example blocks).
2. **`tbl` preprocessor omission:** Pages using `.TS`/`.TE` tables must start with `'\" t` on line 1; otherwise `man` renders raw table directives. Mitigated by the `man --warnings=all` render check in `tests/test_manpages.py`.
3. **`.so` alias resolution with compressed man pages:** Some packaging systems gzip installed man pages (`.1` -> `.1.gz`). `man-db` resolves `.so man1/display_metadata.py.1` even when the target is compressed as `display_metadata.py.1.gz`, so `.so` links remain compatible with both uncompressed installs and downstream packaging.
4. **Python tool invocation names (`*.py`):** Because `man-db` supports `man name.section`, checking a page name with a dot could look ambiguous; we empirically verified `man display_metadata.py` resolves `man1/display_metadata.py.1` cleanly (since `py` is not in `SECTION`), and the `.so` alias covers `man display_metadata` too.
5. **Documentation drift as flags evolve:** Mitigated by the automated `--help` flag-coverage test in `tests/test_manpages.py`, which fails `ctest` if a new CLI flag is added to a tool without documenting it in its man page.
6. **Non-`man-db` or minimal environments (e.g., Docker containers without `groff`/`man`):** Build and `make install` have zero dependency on `man`, `groff`, or `lexgrog`; `tests/test_manpages.py` skips external-tool checks gracefully if those binaries are absent while still running structural and `--help` parity checks.
