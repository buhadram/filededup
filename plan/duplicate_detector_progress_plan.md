# Plan: Live Progress Reporting for `duplicate_detector`

**Status:** Phases 1–3 and Phase 5 implemented and verified. Phase 4 is intentionally deferred and retained below as future reference.
**Date:** 2026-12-27.

## Goal

Add `--progress-file` to `duplicate_detector` so it writes live progress JSON, and let `tools/progress_server.py` show that progress in the browser and through `/api/status`. The scanner and detector will share one progress writer, so the web service handles both tools the same way.

## Current state (from the code)

- The scanner has a progress class in `tools/scanner.cpp`, which is not reusable as-is.
- `duplicate_detector` runs through `DuplicateDetectorEngine::run(...)` in two forms: LMDB (`run(CatalogStore&, ...)`) and JSON (`run(inventory, metadata, ...)`).
- Both forms have the same heavy stages, which use `parallel_for`:
  - Exact duplicates: partial hashes, then full SHA-256 hashes
  - Images: feature extraction
  - Videos: probing (JSON form only) and frame extraction
  - Audio: probing (JSON form only) and fingerprint extraction
- The LMDB form also ends with a "save results" step.

## Design

### 1. Shared progress writer (new `core/progress_writer.{hpp,cpp}`)

- `ProgressWriter(path, tool, workflow_id, Logger&)`.
- `update(fields, force=false)` merges fields into the state, adds `started_at`, `updated_at`, `elapsed_seconds`, and writes atomically with `write_json_atomic`.
- Writes are throttled to 250 ms unless `force` is set. Phase changes and completion always force a write.
- A mutex protects the state, because detector stages update it from worker threads.
- Write failures log one warning and never stop the run.

The scanner's current class becomes a thin wrapper over this writer. Its output keys (`files_scanned`, `current_directory`, `current_root`) stay the same, so existing tests and README examples keep working.

### 2. Engine hook (`core/duplicate_detector_engine.{hpp,cpp}`)

- Add `std::function<void(const char* stage, std::size_t done, std::size_t total)> progress;` to `DetectorConfig`. The engine stays independent of the progress file.
- A small helper struct, `StageProgress`, reports the stage start, and each item reports its completion through an RAII guard. The guard reports even when a lambda returns early.
- Stage names, the same in both forms:
  - `exact_partial_hash`, `exact_full_hash`
  - `image_features`
  - `video_probe` (JSON form only), `video_frames`
  - `audio_probe` (JSON form only), `audio_fingerprints`
  - `saving_results` (LMDB form)
- Approximate sites:
  - LMDB form: about lines 1426, 1473, 1595, 1889, 2162, and the save step around 2297
  - JSON form: about lines 387, 416, 500, 667, 722, 893, 970

### 3. Detector CLI (`tools/duplicate_detector.cpp`)

- Add `--progress-file <path>` and list it in `--help`.
- Create a `ProgressWriter` and set `config.progress` to call it.
- Write these states: `loading` → `detecting` (with stage, done, total) → `saving` → `completed` / `completed_with_errors` / `failed`.
- At the end, include `groups_found` (total groups) and `errors` (count) in the file.

### 4. Progress fields (both tools)

| Field | Meaning |
| --- | --- |
| `tool` | `file_scanner` or `duplicate_detector` |
| `status` | Current state (see the list above) |
| `counter_label` | What the counter counts, e.g. "Files Scanned" or "Items Processed" |
| `items_done`, `items_total` | Progress counter; `items_total` is `null` when unknown |
| `current_label`, `current_item` | Label and value, e.g. "Current Subdirectory" or "Current Stage" |
| `errors`, `started_at`, `updated_at`, `elapsed_seconds`, `workflow_id` | Common fields |
| `groups_found` | Detector only, written at completion |

Scanner keeps its legacy keys and also writes the generic ones, so old and new consumers both work.

### 5. Web service (`tools/progress_server.py`)

- The API passes the file through, so `/api/status` needs no logic change.
- The dashboard reads the generic fields and falls back to the scanner's legacy keys for older files:
  - Shows the counter label, the value, and `/ total` with a progress bar when `items_total` is set
  - Shows the current item with its label
  - Shows the tool name and treats any unfamiliar, non-finished status as "active"
- One server watches one progress file. To monitor both tools at once, run two servers on different ports.

### 6. Docs (`README.md`)

- Add a `duplicate_detector` progress section with a "two monitors" example:
  ```bash
  python3 tools/progress_server.py --progress-file /tmp/scan_progress.json --port 8080
  python3 tools/progress_server.py --progress-file /tmp/detector_progress.json --port 8081
  ```
- Update the status list and the "known limitations" section.
- Add the new option to the `duplicate_detector` parameter list.

## Tests

- **`ProgressWriter` unit tests:** merge behavior, throttling (forced vs unforced), atomic output, and no temp files left behind.
- **Detector CLI, LMDB mode:** progress file exists, status ends at `completed`, `items_done` equals `items_total` for each stage, `groups_found` matches the run output.
- **Detector CLI, JSON mode:** same checks.
- **Regression:** existing scanner progress tests still pass (their keys are unchanged).

## Verification

1. `cmake --build build -j` with no warnings.
2. `ctest --test-dir build --output-on-failure` passes.
3. Live run on a generated tree with many duplicates (several thousand files, some images and videos). Sample the progress file during the run and check that stages advance and totals match.
4. Serve both progress files on two ports and check `/api/status` and the dashboard HTML.
5. Measure the detector's run time with and without `--progress-file`, to confirm the overhead is small.

## Risks and how to handle them

- **Lock contention in hot loops:** the 250 ms throttle is checked under the same mutex, so worker threads wait only briefly. The overhead will be small next to hashing and decoding, and step 5 measures it.
- **Counter accuracy with threads:** the RAII guard counts completed items, not started ones, so the counter reflects real progress.
- **Stages with no work:** a stage with zero items reports `0/0` and is skipped in the UI.
- **Output schema drift:** the generic field names are documented, and the tests check them.

## Open decisions

1. **JSON storage mode too?** Plan includes it, since the same stages exist there. Could be scoped down to LMDB only.
2. **One server or two?** Plan keeps one server per progress file, and runs two servers for two tools.
3. **Status names:** `loading`, `detecting`, `saving`, `completed`, `completed_with_errors`, `failed`.
4. **Scope:** no config-file option for the detector, only the CLI flag, since the detector has no config file today.

## Discrepancy review

Checked the plan against the current code. These points differ from the earlier draft or need attention:

1. **The engine currently has no logger.** `DetectorConfig` has no logging member and the engine prints nothing. The shared writer therefore takes a logger from the CLI, and the engine hook stays a plain callback. Do not try to reuse a logger from the engine.
2. **Saving in LMDB mode is more than one step.** Around line 2297 the engine saves file records, then video/audio fingerprints, then duplicate groups and errors. The plan's single `saving_results` stage should be a phase that covers all of these writes, not one per-item counter.
3. **The JSON form runs two extra stages.** Video and audio probing (`video_probe`, `audio_probe`) happen only in the JSON form, where metadata may need to be probed from files. The LMDB form reads metadata from the catalog instead. Stage lists therefore differ between the two forms.
4. **"Same keys, backward compatible" needs a small writer extension.** The scanner currently writes keys like `files_scanned` directly. Adding generic keys while keeping the old ones means the writer must keep both sets in sync, which is slightly more than a plain merge.
5. **`groups_found` only exists at the end.** The manifest summary is built at the end of the run, so this field cannot be reported live. It appears only in the final progress write.
6. **Errors are counted at the end too (resolved in Phase 5).** The engine now exposes an optional `error_progress` callback from its two centralized `record_error` lambdas. The CLI updates the live count without implementing the per-stage Phase 4 callback.
7. **Throttling inside a hot parallel loop.** Calling `update` on every completed item from worker threads adds a mutex lock per item. The throttle makes writes rare, but the lock itself is taken each time. This is the main performance point to measure.
8. **Total is known per stage, not for the whole run.** Each stage knows its item count only once that stage starts, so there is no single "percent complete" for the whole detection run. A progress bar is per stage, not overall.
9. **`saving` vs `saving_results`.** The plan uses two names for the same idea. The implementation should use one name consistently: `saving` for the CLI status and `saving_results` for the engine stage, or pick one.

## Phases and risk levels

The work is split into five phases. Each phase ends in a working, testable state, and later phases depend on earlier ones. Risk is judged by how much existing behavior a phase can break and how much performance it can affect.

### Phase 1 — Shared progress writer and scanner refactor — LOW RISK

**What:** Extract the scanner's progress class into `core/progress_writer.{hpp,cpp}`, add the mutex and generic fields, and make the scanner use it.

**Why low risk:**
- The scanner's behavior stays the same. Existing tests (`WritesProgressFileDuringJsonScan`, `WritesProgressFileDuringLmdbScan`) check its output keys, so a regression shows up immediately.
- The change is confined to new files plus one call site in the scanner. The detector is untouched.
- The writer is single-threaded here, so the mutex adds no contention yet.

**What could still go wrong:** the legacy keys (`files_scanned`, `current_directory`, `current_root`) drifting out of sync with the new generic keys. Mitigation: keep both sets written from one place, and rely on the existing tests.

**Gate:** scanner progress tests pass, and the scanner's progress file is unchanged in shape apart from added keys.

**Implemented:** `core/progress_writer.{hpp,cpp}` now owns retained state, throttling, timestamps, atomic writes, and warning-once behavior. The scanner wrapper writes both legacy and generic fields. Scanner regression tests and `ProgressWriterMergesStateAndThrottlesUpdates` pass.

### Phase 2 — Web service updates — LOW RISK

**What:** Teach the dashboard to read the generic fields with fallback to the scanner's legacy keys, and add the tool name and per-stage progress display.

**Why low risk:**
- The API already passes the progress file through unchanged, so only the HTML/JavaScript changes.
- No C++ code is involved, and a broken dashboard cannot affect a running scan or detection.
- The fallback logic keeps old scanner-only progress files working.

**What could still go wrong:** displaying `null` or missing fields badly, or mislabeling a stage as finished. Mitigation: test with hand-written progress files covering every status, including idle and error.

**Gate:** dashboard renders correctly for scanner, detector, idle, and error progress files.

**Implemented:** the dashboard displays the tool, dynamic counter/current-item labels, optional totals and progress bar, and detector `groups_found`, with legacy scanner fallbacks. Live detector API/dashboard checks and JavaScript syntax validation pass.

## Phase 3 — Detector CLI wiring without engine changes — LOW RISK

**What:** Add `--progress-file` to `duplicate_detector`, create the writer, and report `loading`, then a single `detecting` state with an unknown total, then `saving`, then the final status with `groups_found` and `errors`.
**Implemented:** both storage modes accept `--progress-file` and report loading/detection/final or failed states, with final groups and errors. New CLI tests cover both modes; a live LMDB run was also sampled through the web service. The engine was not changed.

### Phase 4 — Engine stage instrumentation — HIGH RISK — FUTURE / NOT IMPLEMENTED

**Decision recorded:** Phase 4 is deliberately **not implemented**. The user chose lifecycle monitoring plus live error reporting (Phase 5) without per-stage counters. Revisit this phase only if users need the current stage name, per-stage `done/total` counts, a moving stage progress bar, or more frequent proof that detection is advancing.

**Future scope (unchanged):** Add a separate `progress` callback to `DetectorConfig`, the `StageProgress` helper with the RAII guard, and instrument every parallel stage in both engine forms. The existing `error_progress` callback implemented for Phase 5 is intentionally narrower and does **not** provide stage counters or constitute Phase 4.
**Implemented:** both storage modes accept `--progress-file` and report loading/detection/final or failed states, with final groups and errors. New CLI tests cover both modes; a live LMDB run was also sampled through the web service. The engine was not changed.


**Decision recorded:** Phase 4 is deliberately **not implemented**. The user chose lifecycle monitoring plus live error reporting (Phase 5) without per-stage counters. Revisit this phase only if users need the current stage name, per-stage `done/total` counts, a moving stage progress bar, or more frequent proof that detection is advancing.

**Future scope (unchanged):** Add a separate `progress` callback to `DetectorConfig`, the `StageProgress` helper with the RAII guard, and instrument every parallel stage in both engine forms. The existing `error_progress` callback implemented for Phase 5 is intentionally narrower and does **not** provide stage counters or constitute Phase 4.

**Why high risk:**
- **Performance.** The callback fires once per completed item from worker threads, each time taking a lock. This runs in the same code paths measured by `benchmark_catalog`, including the 100k-image detector scaling check. A careless implementation slows the detector down for everyone, even without `--progress-file`.
- **Shared engine code.** Both the LMDB and JSON forms change, in seven stage sites in the LMDB form and seven in the JSON form. A mistake affects detection results, not just reporting.
- **Counter correctness under threads.** Completion must be counted exactly once per item, including early returns inside lambdas. An incorrect count is worse than no count.
- **Schema drift.** Stage names and totals must match between the two forms, or the dashboard shows inconsistent information depending on storage mode.

**How to reduce the risk:**
- Make the callback default to empty, and check `if (config.progress)` before doing any progress work, so the no-progress path costs one branch per stage, not per item.
- Use the RAII guard for counting so early returns cannot skip a count.
- Keep stage totals taken from the vectors the engine already builds, never from a separate estimate.
- Do not change any detection logic; only add reporting around it.
- Re-run `benchmark_catalog --detector-max-rows 10000` before and after, and compare detector wall time with and without the callback set.

**Gate:** all existing detector and benchmark tests pass, stage counters are exact in a live run, and measured detector overhead without `--progress-file` is negligible.

### Phase 5 — Live errors, docs, and final verification — MEDIUM RISK — IMPLEMENTED

**Implemented behavior:** Both JSON and LMDB engine forms report their existing cumulative error count through an optional `DetectorConfig::error_progress` callback immediately after appending each error. Calls remain serialized by the existing `errors_mutex`; monitoring exceptions are caught so they cannot affect detection. The CLI installs the callback only when `--progress-file` is enabled, and lifecycle updates no longer reset the count to zero. Final `groups_found` and `errors` still come from the manifest.

**Risk controls applied:**
- Only the two centralized `record_error` lambdas changed; hashing, grouping, comparisons, and persistence were untouched.
- No callback executes for successful files, and ordinary CLI runs without progress reporting do not install one.
- Atomic progress writes remain throttled even during error bursts; error-callback bookkeeping itself still adds overhead in pathological error-heavy runs. On the 50,000-missing-file verification workload, the best of three runs was 0.484 s without progress and 0.594 s with progress (about 23% overhead). Successful files invoke no error callback, and runs without `--progress-file` do not install it.
- Unit tests cover JSON and LMDB callback counts, final manifest agreement, and containment of a callback exception.
- A live 50,000-error JSON run was sampled through `/api/status`; nonzero error counts were observed while status was still `detecting`, and the final count matched all 50,000 manifest errors.

**Documentation and verification:** README usage, API fields, statuses, limitations, and the deferred Phase 4 reference are updated. The complete test suite passes with 100 tests.

**Remaining limitation:** the live count includes the error categories the engine already records; it does not invent new errors or provide per-stage progress.

## Current stopping point and future reconsideration

- **Current implementation:** Phases 1–3 and Phase 5 are complete. Both storage modes provide lifecycle monitoring, live cumulative error counts, and final duplicate-group totals.
- **Deferred:** Phase 4 is not scheduled. Its detailed design, risks, mitigations, and verification gate remain recorded above for future use.
- **When to reconsider Phase 4:** if lifecycle status and live errors are insufficient because long runs need stage names, exact per-stage counters, or progress bars. Until then, do not add per-item success callbacks or modify the parallel detection loops.

### Phase 5 — Live errors, docs, and final verification — MEDIUM RISK

**Implemented behavior:** Both JSON and LMDB engine forms report their existing cumulative error count through an optional `DetectorConfig::error_progress` callback immediately after appending each error. Calls remain serialized by the existing `errors_mutex`; monitoring exceptions are caught so they cannot affect detection. The CLI installs the callback only when `--progress-file` is enabled, and lifecycle updates no longer reset the count to zero. Final `groups_found` and `errors` still come from the manifest.

**Risk controls applied:**
- Only the two centralized `record_error` lambdas changed; hashing, grouping, comparisons, and persistence were untouched.
- No callback executes for successful files, and ordinary CLI runs without progress reporting do not install one.
- Atomic progress writes remain throttled even during error bursts; error-callback bookkeeping itself still adds overhead in pathological error-heavy runs. On the 50,000-missing-file verification workload, the best of three runs was 0.484 s without progress and 0.594 s with progress (about 23% overhead). Successful files invoke no error callback, and runs without `--progress-file` do not install it.
- Unit tests cover JSON and LMDB callback counts, final manifest agreement, and containment of a callback exception.
- A live 50,000-error JSON run was sampled through `/api/status`; nonzero error counts were observed while status was still `detecting`, and the final count matched all 50,000 manifest errors.

**Documentation and verification:** README usage, API fields, statuses, limitations, and the deferred Phase 4 reference are updated. The complete test suite passes with 100 tests.

**Remaining limitation:** the live count includes the error categories the engine already records; it does not invent new errors or provide per-stage progress.

## Current stopping point and future reconsideration

- **Current implementation:** Phases 1–3 and Phase 5 are complete. Both storage modes provide lifecycle monitoring, live cumulative error counts, and final duplicate-group totals.
- **Deferred:** Phase 4 is not scheduled. Its detailed design, risks, mitigations, and verification gate remain recorded above for future use.
- **When to reconsider Phase 4:** if lifecycle status and live errors are insufficient because long runs need stage names, exact per-stage counters, or progress bars. Until then, do not add per-item success callbacks or modify the parallel detection loops.
