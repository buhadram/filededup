# Plan: Opt-in Deleted/Missing File Tracking in the `filededup` Scanner

**Status:** Implemented  
**Date:** 2027-01-01  
**Branch:** `feature/logging_mechanism`

## Goal

Track files that were in the LMDB catalog but are no longer present under the scanned roots (deletions), recording them as `ScanStatus::Missing` so operators can audit what disappeared between scans. This is the deletion half of the incremental story; **moves/renames are already tracked** (the scanner matches `(device_id, inode, size_bytes, mtime_ns)` and preserves the `file_id`). The feature is **opt-in**: nothing is marked unless the user passes a new flag.

## Current state (from the code)

- `ScanStatus` enum (`core/catalog_store.hpp`) already defines `Active`, `Missing`, and `Moved`, and the catalog interchange (`core/catalog_interchange.cpp`) already serializes all three names — but the scanner only ever writes `ScanStatus::Active` (`tools/scanner.cpp`). `Missing`/`Moved` are effectively reserved values today.
- The scan loop walks each root and per discovered file either skips it (`unchanged`), rewrites it (`updated`), re-paths it (`moved`, via `find_files_by_dev_inode` + `claimed_moved_ids`), or inserts it (`added`). Files absent from disk are simply not re-seen; nothing records that fact.
- The summary reports `added=`, `updated=`, `moved=`, `unchanged=`, `errors=` — there is no `missing=` counter.
- Root failures are known to the loop: a root that cannot be opened records an error and is skipped (`continue`), and a repeated-transient-error mount outage aborts that root (`break`). These are the exact conditions under which marking missing would be unsafe (an unreachable root must never be mistaken for mass deletion; see plan §9.I).
- No downstream tool reads `scan_status`, so a `Missing` mark is purely an audit state until (optionally) downstream skipping is added later.

## Design

### 1. Flag and configuration (opt-in)

- New scanner flag: **`--track-missing`** (default off).
- New `ScannerConfig` setting: **`"track_missing": false`** in `config/settings.json` (so it can also be enabled persistently), mirroring how other scanner behaviors are configurable.
- LMDB only: combining `--track-missing` with `--storage json` is a usage error (exit `2`), because JSON mode regenerates the inventory from scratch on every run and has no persistent state to reconcile.

### 2. Reconciliation pass (after a successful scan)

After the walk/diff phase and its batched LMDB commit, and **only when** `--track-missing` is enabled and **every scan root completed** (no root open-failure and no mount-outage abort):

1. Collect `seen_ids` — the set of `file_id`s touched by this run (unchanged, updated, and moved records; new files have no prior ID and are irrelevant). This requires one `unordered_set<uint64_t>` insert per unchanged file (the `existing->file_id` is already in hand) plus the existing `claimed_moved_ids`.
2. In one write transaction, iterate the `files` DBI and for every record with:
   - `scan_status == Active`,
   - path **under one of the scanned roots** (`path == root` or `path` starts with `root + "/"`), and
   - `file_id` **not** in `seen_ids` and not in `claimed_moved_ids`,
   rewrite the record with `scan_status = Missing` (via the existing `upsert_file`, which keeps all secondary indexes consistent).
3. Report: add `missing=N` to the scan summary line and to the completion log record (JSON-lines).

Cost: one pass over `files` (≈32 ms per 1M hot rows per plan §13.4) — acceptable for an opt-in feature.

### 3. Safety rules

- **Mount-outage / failed-root guard:** if any root could not be opened or was aborted (`break` on the outage threshold), the pass is skipped entirely and a warning explains why (`missing tracking skipped: root <x> did not complete`). This prevents a transient unmount from being recorded as thousands of deletions.
- **Subset-scan guard:** only paths under the roots that were actually scanned are eligible, so scanning `/photos` never marks `/videos` entries (cataloged by an earlier, different scan) as missing.
- **Recovery:** if a missing file reappears at its path, a later scan finds it by path and rewrites it as `Active` again — no manual un-marking needed.
- **Move vs. delete heuristic unchanged:** a moved-and-edited file (size/mtime changed) is seen as a new file and the old record becomes `Missing`, exactly as it does implicitly today.

### 4. Surfacing the state

- The scan summary itself (`missing=N`) is the primary signal.
- `reporter` gains a filter so the audit is queryable: **`--list-files --missing`** lists only `scan_status == Missing` records (same columns and table/CSV machinery as today). It requires `--list-files` and LMDB (`--storage json` or `--missing` without `--list-files` are usage errors, exit `2`).

## Non-goals (explicitly deferred)

- **Downstream skipping:** `duplicate_detector`, `duplicate_evaluator`, `file_organizer`, and the reporter summary continue to process `Missing` records as before. Making them skip missing files changes grouping/recommendation invariants and is a separate, riskier change.
- **Removing missing records** or their secondary-index entries: records stay for audit/history.
- **JSON mode:** no equivalent (regenerates each run); the flag is rejected there.
- **Per-file audit entries** in the `errors`/`operations` DBIs for each missing file (would bloat large catalogs); status + count only.

## Implementation outline

- `core/config.hpp` / `core/config.cpp`: add `bool track_missing = false;` to `ScannerConfig`, parse `"track_missing"` (default false, validated boolean).
- `tools/scanner.cpp`:
  - Parse `--track-missing`; reject with `--storage json` (exit `2`).
  - Track `seen_ids` in the per-file loop; track `roots_complete` (false on root open-failure or outage abort).
  - After the walk commit, run the reconciliation pass described above; count and log `missing=N`.
- `tools/reporter.cpp`: add `--missing` to `--list-files` parsing and the snapshot filter; extend usage errors.
- `config/settings.json`: add `"track_missing": false`.

## Tests

- New `tests/test_scanner_missing.cpp` (subprocess tests against the built `filededup`, following `filededup_tests.cpp` conventions):
  1. Delete a file, re-scan with `--track-missing` → record marked `Missing`, summary `missing=1`.
  2. Same, without the flag → nothing marked.
  3. Rename (move) a file within the tree → **not** marked missing (moved detection claims it; `file_id` preserved).
  4. Delete a file **outside** the scanned root → not marked (subset guard).
  5. Unchanged and modified files → never marked.
  6. A missing file reappears → next scan flips it back to `Active`.
  7. `--track-missing --storage json` → exit `2` with a clear message.
  8. Unopenable root (nonexistent root) with `--track-missing` → pass skipped, nothing marked, warning logged.
- `tests/test_reporter_listing.cpp`: `--list-files --missing` filter (one missing + one active record → only missing listed); usage errors (`--missing` without `--list-files`; `--storage json`).
- `tests/test_catalog_interchange.cpp`: set one fixture record to `ScanStatus::Missing` so the LMDB → JSON → LMDB round trip exercises the state.
- `tests/test_manpages.py`: add `--track-missing` to `EXPECTED_FLAGS["filededup"]` and `--missing` to `EXPECTED_FLAGS["reporter"]`.

## Manual & documentation

- `man/man1/filededup.1`: document `--track-missing` (opt-in, LMDB only, mount-outage guard, `missing=N` in the summary).
- `man/man1/reporter.1`: document `--list-files --missing`.
- `README.md` (+ regenerated `README.txt`): scanner option list and a short note under the scanner section; reporter `--list-files` note.
- `plan/Intelligent_File_Deduplication_Development_Plan.md`: §3.1 scanner bullet for opt-in missing tracking; §3.7 reporter `--list-files --missing`.

## Decisions (resolved)

1. **Reporter surfacing:** `--list-files --missing` filter (default `--list-files` output unchanged).
2. **Flag name:** `--track-missing`.
3. **Scope of marking:** status + summary count only (no per-file `errors` entries).
