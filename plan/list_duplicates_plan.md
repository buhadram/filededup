# Plan: `list_duplicates.py` — one-command duplicate listing

**Status:** Implemented (`tools/list_duplicates.py`, CMake install rule, README subsection). Verification: output byte-identical to the `jq` reference listing on the development catalog (2,255 groups / 4,921 members / 7,176 lines); defaults, `--type`/`--limit`, and failure cases checked manually; staged install contains the executable script. The optional automated C++ test (step 6) was not added.
**Date:** 2026-12-27.

## Goal

Replace the two manual steps for listing duplicate groups — (1) export the LMDB catalog with `db_to_json`, then (2) join `duplicate_groups.member_file_ids` to file paths with `jq` — with a single Python script that needs **no arguments for the common case**:

```bash
python3 tools/list_duplicates.py            # from the repo root, catalog next to you
python3 tools/list_duplicates.py --db /path/to/filededup.lmdb --output duplicates.txt
```

The script writes a plain-text listing (one `Group …:` header per group, member paths indented under it) suitable for `grep`, paging, and diffing between runs.

## Current state (from the code)

- `tools/db_to_json.cpp` exports a consistent read-only snapshot of an existing LMDB catalog to the interchange JSON (`schemas/catalog.schema.json`). Its defaults are `--db filededup.lmdb` and `--output file_catalog.json`; it never creates or modifies the catalog.
- In the interchange document, records live under a top-level `records` object: `records.files[]` (`file_id`, `path`, …) and `records.duplicate_groups[]` (`group_id`, `detection_type`, `matching_algorithm`, `member_file_ids`, …). **64-bit IDs are decimal strings** (e.g. `"362"`), not numbers.
- `reporter` prints only summary counts. `tools/list_duplicates.py` (this plan, now implemented) prints duplicate-group members by exporting via `db_to_json` and joining `member_file_ids` to paths.
- The reference implementation for the join is the `jq` one-liner used to produce the current `duplicates.txt` output (see Verification below for the expected output on the development catalog).
- The Python tools in `tools/` are `display_metadata.py`, `list_duplicates.py`, and `progress_server.py` (installed), plus `compute_phash.py` (repo-only helper, not installed). They use `argparse` with hard-coded defaults mirroring the C++ tools, return `2` for usage errors and `1` for runtime failures, and the installed ones are installed via the `install(PROGRAMS …)` block in `CMakeLists.txt`.

## Design

### 1. New script `tools/list_duplicates.py`

Standard library only (`argparse`, `json`, `shutil`, `subprocess`, `sys`, `tempfile`, `pathlib`) — no `jq`, no third-party packages, and **no direct LMDB access** (reuse `db_to_json`'s consistent snapshot and its schema validation rather than duplicating catalog decoding in Python).

Structure, mirroring `display_metadata.py`:

- `find_db_to_json(explicit)` — resolve the exporter executable (see Defaults).
- `export_catalog(db, catalog_json, exporter)` — run `db_to_json --db … --output …` via `subprocess.run` (argument list, no shell), capturing stderr; on non-zero exit, print the child's stderr and return failure.
- `load_records(catalog_json)` — `json.load`, then check the expected shape (`records.files`, `records.duplicate_groups` present); build the `file_id → path` map (keys are the exported decimal strings, used as-is).
- `write_listing(groups, by_id, out_path, …)` — write the listing (see Output format), counting groups, member files, surplus copies (members − 1 per group), and unresolved member IDs.
- `main()` — wire the above together, print a short summary to stdout, and return an exit code.

### 2. Arguments and defaults

Every argument is optional; with none given, the script exports `./filededup.lmdb` to `./file_catalog.json` and writes `./duplicates.txt`.

| Argument | Default | Meaning |
| --- | --- | --- |
| `--db` | `filededup.lmdb` | Existing LMDB catalog directory (same default as every other tool) |
| `--catalog` | `file_catalog.json` | Interchange JSON written by step 1 (same default as `db_to_json --output`) |
| `--output`, `--out` | `duplicates.txt` | Text listing to write |
| `--db-to-json` | auto-detected | Path to the `db_to_json` executable (see below) |
| `--type` | all | Optional filter: repeatable, choices `exact`, `similar_image`, `similar_video`, `similar_audio` |
| `--limit N` | none | Stop after N groups (handy for a quick peek) |
| `--quiet` | off | Suppress the stdout summary |

`db_to_json` auto-detection order when `--db-to-json` is not given:

1. `db_to_json` on `PATH` (`shutil.which`) — covers the installed case (`/usr/local/bin`),
2. `build/db_to_json` relative to the **script's** directory (`tools/../build/db_to_json`) — covers running from a build tree,
3. `build/db_to_json` relative to the current directory.

If none is found, exit `1` with a message telling the user to build (`cmake --build build`) or install, or pass `--db-to-json`.

### 3. Output format

Identical to the current `jq` output, so existing `grep` habits keep working:

```
Group 1 (exact, sha256):
  /mnt/synonas/photo/#recycle/2021/01 (1)/IMG_20210127_163615.JPG
  /mnt/synonas/photo/2021/01/IMG_20210127_163615.JPG
Group 2 (exact, sha256):
  …
```

- Groups are emitted in export order (primary-key order, i.e. ascending `group_id`); member paths keep `member_file_ids` order — no re-sorting, no deduplication.
- A member ID with no matching file record prints as `  <missing file_id 123>` and is counted in the summary as a warning; it does not abort the listing (the export is validated upstream, so this should not happen in practice).
- The file is written atomically (temporary sibling file + rename), UTF-8 encoded, so an interrupted run never leaves a truncated listing that looks complete.
- The stdout summary (unless `--quiet`) reports: groups written, member files, surplus copies beyond the first per group, and the output path.

### 4. Error handling and exit codes

Following the existing Python tools:

- `0` — success (including "no duplicate groups found": an empty listing file plus a summary line).
- `1` — runtime failure: `db_to_json` not found or failed (child stderr forwarded), catalog/JSON unreadable or malformed (missing `records` sections), or the output cannot be written.
- `2` — usage error (`argparse` handles `-h`/bad values automatically).

Precondition failures (missing catalog, exporter missing) happen before any output file is touched.

### 5. Packaging

- Add `tools/list_duplicates.py` to the `install(PROGRAMS …)` block in `CMakeLists.txt` beside `display_metadata.py` and `progress_server.py`, so it installs to `bin/` and runs by name after `cmake --install`.
- Make the script executable with a `#!/usr/bin/env python3` shebang, like the other Python tools.
- README: add `list_duplicates.py` to the installed-layout table and a short subsection under the reporter/reporting area showing the no-argument invocation and the `--db`/`--output` overrides, cross-referencing the `db_to_json` interchange section.

## Non-goals

- No new C++ tool and no changes to `reporter`, `db_to_json`, or the catalog schema.
- No direct LMDB reading from Python (the export step is the supported path).
- No keep/remove recommendations in the listing — that remains `duplicate_evaluator`'s job; a future `--show-recommendation` flag could join `records.recommendations` later.
- No streaming JSON parser: the interchange document is loaded whole (fine at the tested 28k-file scale; a 1M-file catalog would need a streaming reader, noted as a known limitation, like the DOM-based JSON baseline elsewhere in the project).

## Verification

1. **Reference check on the development catalog** (28,704 files in `/home/lutfi/filededup.lmdb`): run the script with defaults (adjusting `--db` to the catalog location) and diff its output against the current `jq`-generated listing. Expected: byte-identical 7,176-line file — **2,255 groups, 4,921 member files, 2,666 surplus copies**, starting with the `#recycle` group shown above.
2. **Defaults/no-args run:** from the directory containing `filededup.lmdb`, `python3 tools/list_duplicates.py` with no arguments creates `file_catalog.json` and `duplicates.txt` in the current directory.
3. **Overrides:** `--db`, `--catalog`, `--output` pointing at non-default paths are honored; `--type exact` and `--limit 3` produce the correspondingly filtered/shortened listing.
4. **Failure cases:** nonexistent `--db` exits `1` without creating output; a bogus `--db-to-json` path exits `1` with the resolution guidance; `--help` exits `0`.
5. **Installed run:** after `cmake --install build`, `list_duplicates.py` runs by name with `db_to_json` found on `PATH`.
6. **Optional automated test:** following the `display_metadata.py` pattern in `tests/filededup_tests.cpp`, add a case that builds a tiny catalog, runs the detector, invokes the script by path, and asserts the listing contains both member paths of the known duplicate group.
