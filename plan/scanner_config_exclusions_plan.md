# Plan: Centralize `filededup` Exclusions & Inclusions in Default `settings.json` + Hash/Thread Defaults

**Status:** Implemented  
**Date:** 2026-12-28  
**Branch:** `feature/scanner-config-exclusions`

## Goal

Simplify the `filededup` scanner CLI, centralize all include/exclude rules (including Synology `@eaDir` handling) into `settings.json`, support regular expressions alongside globs, and refresh the hashing/thread defaults:

1. Remove `--include-eadir`, `--ignore-eadir`, `--exclude`, and `--include` CLI flags from `filededup`.
2. Move `@eaDir` exclusion into `exclude_patterns` in `config/settings.json` (which is installed to `${CMAKE_INSTALL_SYSCONFDIR}/filededup/settings.json`, default `/usr/local/etc/filededup/settings.json`).
3. Automatically load the default `settings.json` when `--config` is not passed on the command line: `${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`), then built-in defaults if neither exists.
4. Enhance `exclude_patterns` and `include_patterns` to support **regular expressions** (case-sensitive and case-insensitive, pre-compiled once and validated at startup) in addition to existing `*`/`?` globs.
5. Enable SHA-256 hashing by default (`compute_hash`), remove the now-redundant `--hash` flag, and add a `--no-hash` opt-out.
6. Change the `--threads` default from `1` to **auto**: `max(1, CPU threads - 1)`, applied to local-file hashing workers.

---

## Current State (from the code)

- **`config/settings.json`** is already installed to `${CMAKE_INSTALL_SYSCONFDIR}/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`) by `CMakeLists.txt:283-288`. It currently contains:
  ```json
  "exclude_patterns": [".git", "build", "*.tmp"],
  "include_patterns": [],
  "ignore_eadir": true,
  "compute_hash": false,
  "threads": 1,
  ```
- **`CMakeLists.txt:98-100`** defines `FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"` **only** on `duplicate_evaluator`, not on `filededup`.
- **`tools/duplicate_evaluator.cpp:151-158`** resolves its default config when `--config` is omitted:
  1. `./config/scoring_rules.json` (working-directory / repo-root convention)
  2. `${FILEDEDUP_DEFAULT_SYSCONFDIR}/scoring_rules.json` (installed `/usr/local/etc/filededup/scoring_rules.json`)
  3. Built-in defaults if neither file exists.
- **`tools/scanner.cpp`** currently:
  - Only loads a config file when `--config <path>` is explicitly passed; otherwise uses built-in `ScannerConfig` defaults.
  - Accepts `--exclude <pattern>`, `--include <pattern>`, `--include-eadir`, and `--ignore-eadir` CLI flags.
  - Special-cases `@eaDir` via `config.ignore_eadir` and `filededup::is_eadir_path()` (both on scan roots and on directory entries during traversal).
- **`core/config.hpp` / `core/config.cpp`** define `ScannerConfig::ignore_eadir`, `is_eadir_path()`, and parse `"ignore_eadir"` in `load_scanner_config()`.
- **Hashing & threads defaults:** `core/config.hpp:37-38` sets `compute_hash = false` and `threads = 1`. `tools/scanner.cpp:352,619-620` exposes the opt-in `--hash` flag; `tools/scanner.cpp:353,621-630` exposes `--threads <N>` (integer `>= 1`, default `1`). `core/duplicate_detector_engine.hpp:16` already treats `threads = 0` as auto (`std::thread::hardware_concurrency()`), so the codebase has an auto-threads precedent to follow.

---

## Design

### 1. Default `config/settings.json`

Update `config/settings.json` (installed to `/usr/local/etc/filededup/settings.json`):

- Remove `"ignore_eadir": true`.
- Update `"exclude_patterns"` to include `@eaDir` alongside the default ignore patterns:
  ```json
  {
    "roots": ["."],
    "exclude_patterns": [
      ".git",
      "build",
      "node_modules",
      "*.tmp",
      "cache",
      "@eaDir"
    ],
    "include_patterns": [],
    "follow_symlinks": false,
    "network_fs_mode": "auto",
    "stat_sync": "default",
    "io_retries": 3,
    "io_retry_delay_ms": 100,
    "compute_hash": true,
    "threads": 0,
    "log_level": "info",
    "log_file": "",
    "review_root": "File_Review"
  }
  ```
- `"compute_hash": true` — SHA-256 hashing is on by default; set `false` here (or pass the new `--no-hash` flag) to skip it for a run.
- `"threads": 0` — auto: resolved to `max(1, CPU threads - 1)` (see [Hash On By Default & Auto Worker Threads](#5-hash-on-by-default--auto-worker-threads)). Any integer `>= 1` uses that many local hashing workers.
- Users who want to add or remove patterns (including opting in to `@eaDir` or adding `include_patterns`) edit `${HOME}/.config/filededup/settings.json` (per-user, loaded first), the installed `/usr/local/etc/filededup/settings.json` (system-wide), or pass `--config /path/to/custom_settings.json`.

### 2. Automatic Default Config Lookup in `filededup`

Use the same compile-time install location as `duplicate_evaluator`, but a user-first lookup order in `tools/scanner.cpp`:

1. **Compile-time sysconfdir (`CMakeLists.txt`):**
   Add `FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"` as a **PRIVATE** compile definition on the `filededup` executable only (`add_executable(filededup tools/scanner.cpp)`), the same way `duplicate_evaluator` gets it. Do not put it on `filededup_foundation` — tests and other tools must not inherit the scanner's install path. This resolves the installed candidate to `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`).
2. **Resolution order in `tools/scanner.cpp`:**
   The process CWD is not searched (there is no `./config/settings.json` fallback).
   - If `--config <path>` is explicitly provided: load `<path>` and exit `2` if missing or invalid (unchanged).
   - If `--config` is **not** provided:
     1. If `${HOME}/.config/filededup/settings.json` exists, load it. If `HOME` is unset or empty, skip this candidate.
     2. Otherwise, if `${FILEDEDUP_DEFAULT_SYSCONFDIR}/settings.json` exists (i.e. `<installation root>/etc/filededup/settings.json`, default `/usr/local/etc/filededup/settings.json`), load it.
     3. A candidate that exists (including a dangling symlink, detected via `symlink_status`) but is malformed JSON, has invalid field types, or fails pattern compilation exits `2` with the file path and error. Do not fall through to the next candidate. A stat error other than ENOENT likewise exits `2`.
     4. If neither file exists, use built-in `ScannerConfig` defaults.
3. **Built-in `ScannerConfig` fallback defaults (`core/config.hpp`):**
   - Set default `exclude_patterns` to `{".git", "build", "node_modules", "*.tmp", "cache", "@eaDir"}` so that even when running without any `settings.json` on disk, `@eaDir` and common junk directories remain excluded.
   - Note: when `settings.json` *is* loaded and defines `"exclude_patterns"`, `read_string_array()` replaces `config.exclude_patterns` with the JSON array (so removing `"@eaDir"` from `settings.json` cleanly disables `@eaDir` exclusion).
4. **Startup logging:**
   - Log the loaded config path (or `config=builtin-defaults`) and the effective count of `exclude_patterns` / `include_patterns` in the scanner startup log line.
5. **CLI roots precedence (existing behavior preserved):**
   - `settings.json` has `"roots": ["."]`. Passing positional root paths on the CLI (`filededup /mnt/synonas/photos --db ...`) continues to override `config.roots` (`tools/scanner.cpp:659-661`).

### 3. CLI & Config Cleanup

- **`tools/scanner.cpp`:**
  - Remove `--exclude`, `--include`, `--include-eadir`, and `--ignore-eadir` from `print_usage()`, argument parsing, and the `saw_include_eadir && saw_ignore_eadir` conflict check. Passing any of these flags will now be rejected as `Unknown argument: ...` (exit `2`).
  - Remove the `config.ignore_eadir` branches in root checking and directory traversal.
  - **Root exclusion check:** Replace the `is_eadir_path(root)` root check with the same exclude matcher used during traversal, tested against **each filename component** of the root (the component is the "filename"; there is no relative path). Do **not** run `regex_search` on the absolute `root.generic_string()`: patterns spanning multiple components (e.g. `re:photos/@eaDir`) therefore never exclude an explicit root, which is intentional. Empty (trailing-slash), `.`, and `/` components are skipped so they can never match. Skipping `/photos/@eaDir` or `/photos/@eaDir/thumbs` still works, because a component equals `@eaDir`. Note regexes still use `regex_search` per component, so an unanchored `re:photos` matches the `photos` component; use anchored patterns (`re:^photos$`) for exact component control.
  - **Include patterns do not prune directories.** `include_patterns` apply only to regular files, after exclude, and an empty list means include every non-excluded file. A regex in `include_patterns` must not `disable_recursion_pending()` — otherwise `ire:\.jpe?g$` would never descend into any directory.
  - **One-off CLI excludes are intentionally gone.** `--exclude` today appends to the loaded list. After this change a one-off exclusion is a temporary settings file passed with `--config`, not a flag.
- **`core/config.hpp` / `core/config.cpp`:**
  - Remove `ScannerConfig::ignore_eadir` and `is_eadir_path()` (and remove `"ignore_eadir"` parsing from `load_scanner_config()`).
  - **This is a behavior change, not a compatible ignore.** `load_scanner_config()` replaces `exclude_patterns` whenever the key is present. An older `settings.json` that still has `"ignore_eadir": true` and `"exclude_patterns": [".git", "build", "*.tmp"]` will **stop** excluding `@eaDir`, because the JSON array replaces the built-in default that contains `@eaDir`, and the boolean is no longer read. Unknown keys do not crash, but they also do not preserve the old protection. On load, if `"ignore_eadir"` is present, log a warning that the key is ignored and `@eaDir` is excluded only when it appears in `exclude_patterns`.
  - The development plan currently says `@eaDir` is ignored independently of `exclude_patterns` so a custom list cannot drop that protection. This plan reverses that. Update those sections; do not leave them as a contradicting "note".

### 4. Regular Expression Support in `exclude_patterns` & `include_patterns`

Both `exclude_patterns` and `include_patterns` remain JSON arrays of strings, supporting **globs** (default, backward-compatible) and **ECMAScript regular expressions** (`std::regex`, no external dependency) via explicit prefixes:

| Prefix | Meaning | Example (JSON) |
| --- | --- | --- |
| *(none)* | Case-sensitive glob: `*` and `?`, **full-string** match against filename or relative path. `@eadir` does not match `@eaDir`. | `"*.tmp"`, `"@eaDir"`, `"cache"` |
| `glob:` | Explicit glob. Required when a literal glob starts with `re:`, `regex:`, `ire:`, or `iregex:`. | `"glob:re:notes*.txt"` |
| `re:` or `regex:` | Case-sensitive ECMAScript regex (`std::regex_search`) | `"re:^IMG_\\d{4}\\.JPG$"`, `"regex:(^|/)#recycle(/|$)"` |
| `ire:` or `iregex:` | Case-insensitive ECMAScript regex (`std::regex_search` with `std::regex::icase`) | `"ire:\\.(jpe?g|heic|raw)$"`, `"iregex:^thumbs\\.db$"` |

Prefixes are matched **case-sensitively** and only at the start of the string. `RE:` is a glob, not a regex.

`cache/*` does **not** prune a directory named `cache`: traversal matches the directory as filename `cache` / relative path `cache`, and `cache/*` matches neither. The walker still descends and then excludes children whose relative path matches. To skip the directory itself, use `"cache"` (or both). The default list uses `"cache"`, not `"cache/*"`.

#### Matching semantics
- **Regex search vs. full match:** Use `std::regex_search` so patterns work like `grep`/ripgrep out of the box (e.g. `"re:/#recycle/"` or `"ire:\\.bak$"`), while still supporting exact matches via `^...$` anchors.
- **Targets tested:** Same as globs — each pattern is tested against `filename` and (when non-empty) `relative_path` (normalized with forward slashes `/` via `fs::path::generic_string()`).
- **Directory pruning:** When an exclude regex matches a directory's basename or relative path, `it.disable_recursion_pending()` prunes the entire subtree without descending into it.
- **Root exclusion:** Components only (see §3): check each filename component of `root` against the compiled exclude matcher, skipping empty/`.`/`/` components, so `re:^@eaDir$` or a glob `@eaDir` skips explicitly passed excluded roots like `/photos/@eaDir`. Do not test `root.generic_string()` — see §3 for the (intentional) multi-component-pattern limitation.
- **JSON escaping:** Backslashes in JSON strings must be escaped (e.g. `"re:\\.tmp$"`). Document this with concrete examples in `README.md`.

#### Pre-compilation & fail-fast validation (`core/config.hpp`, `core/config.cpp`)
- Add a lightweight `PatternMatcher` class (holding a `std::vector<CompiledPattern>`, where each entry stores either a glob string or a pre-compiled `std::regex` with `std::regex::ECMAScript | std::regex::optimize` and optional `std::regex::icase`).
- Compile `exclude_patterns` and `include_patterns` **once** before scanning (and validate inside `load_scanner_config()`), avoiding per-file regex compilation on 100k–1M file scans.
- Validation rules (fail fast with exit `2` and a clear error message naming the field index and pattern):
  - Reject empty expressions after a regex prefix (e.g. `"re:"`, `"regex:"`, `"ire:"`, `"iregex:"`) so a typo cannot silently match every file.
  - Catch `std::regex_error` during compilation and report the offending pattern and error detail.
- Keep `matches_glob()` and the existing `matches_any_pattern(const std::vector<std::string>&, ...)` overload working (updating it or providing `PatternMatcher::compile()` + `PatternMatcher::matches(filename, relative_path)` for the scanner hot path).

### 5. Hash On By Default & Auto Worker Threads

- **`compute_hash` defaults to `true`** in both the built-in `ScannerConfig` defaults (`core/config.hpp:37`) and `config/settings.json`. SHA-256 hashes feed dedup candidates and exported inventories, so a plain `filededup <root> --db ...` run hashes by default.
- **Remove `--hash`.** With hashing on by default it is redundant; after removal it is rejected as `Unknown argument: ...` (exit `2`). Disabling hashing for a single run uses a new **`--no-hash`** flag (sets `compute_hash = false`); `"compute_hash": false` in `settings.json` does the same persistently. Last flag on the command line wins (same as today's parse order).
- **`threads` default changes from `1` to `0` = auto.** The resolved worker count is `max(1, CPU threads - 1)`: the machine's hardware concurrency minus one core left for the OS/IO, clamped to at least `1` so single-core hosts and runtimes that cannot detect CPU count stay at one worker. Resolution helper in `core/config.hpp` / `core/config.cpp`:
  ```cpp
  std::size_t resolve_worker_threads(std::size_t requested) {
      if (requested > 0) return requested;
      const unsigned hw = std::thread::hardware_concurrency();  // 0 when undetectable
      return static_cast<std::size_t>(hw == 0 ? 1 : (hw > 1 ? hw - 1 : 1));
  }
  ```
  `tools/scanner.cpp` calls `resolve_worker_threads(config.threads)` **once** after config + CLI parsing and passes the result to `parallel_for_hash_work(hash_work, resolved, ...)`. The network hashing safety limit (`kNetworkHashThreads == 1`) is unchanged — auto threads apply to local files only.
- **JSON `"threads"` accepts `0`** (auto) or any integer `>= 1`. `core/config.cpp:162-172` currently rejects values `< 1`; update the validation and error message. The CLI `--threads <N>` flag keeps requiring `N >= 1` (a `--threads 0` would be redundant with the auto default and stays rejected).
- **Help & startup log:** `print_usage()` lists `--no-hash` instead of `--hash` and shows `--threads <N>  ... (default: auto = CPU threads - 1)`. The startup log line keeps `hash=true/false` and prints the **resolved** thread count (`threads=<resolved>`, plus `threads_requested=<n>` only when auto resolution changed the value) so operators can see what actually ran.
- **Supersedes Phase 7B:** `plan/Intelligent_File_Deduplication_Development_Plan.md` records Phase 7B ("baseline concurrency default 1") as implemented; update that entry to point here. `duplicate_detector_engine` and the other tools keep their own per-tool `--threads` semantics and are not touched.

---

## Files to Modify

| File | Planned Changes |
| --- | --- |
| `config/settings.json` | Remove `"ignore_eadir"`; set `"exclude_patterns"` to `".git"`, `"build"`, `"node_modules"`, `"*.tmp"`, `"cache"`, `"@eaDir"`; set `"compute_hash": true` and `"threads": 0` (auto). |
| `CMakeLists.txt` | Define `FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"` on `filededup` (matching `duplicate_evaluator`; installed settings path `<installation root>/etc/filededup/settings.json`, default `/usr/local/etc/filededup/settings.json`). |
| `core/config.hpp` | Remove `ignore_eadir` field and `is_eadir_path()`; initialize `exclude_patterns` with built-in defaults including `"@eaDir"`; declare `PatternMatcher` (glob + `re:`/`regex:`/`ire:`/`iregex:`/`glob:` support); default `compute_hash = true` and `threads = 0`; declare `resolve_worker_threads()`. |
| `core/config.cpp` | Remove `ignore_eadir` parsing and `is_eadir_path()`; implement `PatternMatcher::compile()` and `PatternMatcher::matches()` using `<regex>`, and validate patterns in `load_scanner_config()`; accept `"threads": 0`; implement `resolve_worker_threads()` with `std::thread::hardware_concurrency()`. |
| `tools/scanner.cpp` | Auto-load `${HOME}/.config/filededup/settings.json` → `<installation root>/etc/filededup/settings.json` (`${FILEDEDUP_DEFAULT_SYSCONFDIR}/settings.json`) → built-in defaults when `--config` is omitted; remove `--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`; compile `PatternMatcher` instances once for exclude/include; generalize root-level exclusion check using the exclude matcher; remove `--hash`, add `--no-hash`; resolve auto threads once via `resolve_worker_threads()`; update startup log & `--help`. |
| `tests/filededup_tests.cpp` | See [Testing](#testing). Required, not optional. |
| `README.md` | See [README documentation](#readme-documentation). Required in the same change as the code. |
| `plan/Intelligent_File_Deduplication_Development_Plan.md` | Note the superseding change moving `@eaDir` and include/exclude patterns (with glob + regex support) exclusively to `settings.json`; update Phase 7B (threads now auto = CPU threads - 1, not 1) and the `sha256` inventory row (hashes computed by default; `--hash` removed in favor of `--no-hash`). |

---

## Testing

Tests live in `tests/filededup_tests.cpp` and run with `ctest --test-dir build --output-on-failure`. Scanner auto-load reads `${HOME}/.config/filededup/settings.json` and then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`); it does not search the process CWD. CLI tests that exercise auto-load must isolate `HOME` (point it at a temp directory) and must not depend on host user or installed settings.

### Unit tests (no scan, no host config)

- `ScannerConfig` built-in `exclude_patterns` is exactly `.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`. There is no `ignore_eadir` field.
- `ScannerConfig` built-in defaults: `compute_hash` is `true` and `threads` is `0`.
- `resolve_worker_threads(0)` equals `max(1u, std::thread::hardware_concurrency() - 1)` (computed inside the test from `std::thread::hardware_concurrency()`, itself `0`-safe), and `resolve_worker_threads(N) == N` for `N >= 1`.
- `load_scanner_config()` accepts `"threads": 0` and rejects `"threads": -1` and non-integer types with the field error.
- `PatternMatcher` globs: `*.JPG` matches `IMG_1234.JPG` and not `IMG_1234.png`; `file_00?.txt` matches `file_001.txt` and not `file_0012.txt`; `@eaDir` matches that filename and not `@eadir` (globs stay case-sensitive).
- `cache` matches a directory named `cache`; `cache/*` does not match filename `cache` or relative path `cache` (documents the prune-vs-descend distinction).
- `re:` / `regex:` are case-sensitive searches: `re:^IMG_\\d{4}\\.JPG$` matches `IMG_1234.JPG` and not `img_1234.jpg`; `regex:(^|/)#recycle(/|$)` matches relative path `photos/#recycle/a.jpg`.
- `ire:` / `iregex:` are case-insensitive: `ire:\\.jpe?g$` matches `Photo.JPEG` and `a.jpg`.
- `glob:re:notes*.txt` is a glob, not a regex, and matches `re:notes-1.txt`.
- `RE:` is not a regex prefix; it is a literal glob.
- `PatternMatcher::compile()` rejects `re:`, `regex:`, `ire:`, `iregex:`, and `glob:` with an empty expression, and rejects `re:[unterminated`. The error names the field, the index, and the pattern.
- `load_scanner_config()` on a document with those bad patterns returns false and sets `error_out`. A document that still contains `"ignore_eadir"` loads, does not set a removed field, and the warning path is covered if logging is observable; otherwise assert only that load succeeds and `exclude_patterns` is whatever the file set.
- Repo `config/settings.json` parses, has no `ignore_eadir` key, and its `exclude_patterns` array contains `@eaDir`.

### CLI tests

Existing tests to rewrite:

- `ScannerIgnoresEadirByDefaultAndHonorsIncludeEadirFlag` — drop `--include-eadir`. Default exclusion of `@eaDir` is asserted with an explicit `--config` whose `exclude_patterns` includes `@eaDir` (or by unit-testing built-in defaults, not by relying on host user/installed settings). A second run with `--config` that omits `@eaDir` must inventory the file inside `@eaDir`.
- `ScannerRejectsCombiningIncludeAndIgnoreEadir` — replace with rejection of each removed flag (`--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`, and `--hash`), exit code `2`.
- `ScannerEmitsValidatedInventoryWithMetadataExcludeIncludeHashAndLogs` already passes `--config`; keep it, drop its `--hash` (hashing is default-on, so hashes are still present in the inventory), and add a regex variant rather than relying on removed CLI flags.
- Existing scans that pass `--hash --threads N` drop the `--hash` (results unchanged). The "second scan without `--hash`" (modified-file resets to Pending and clears the hash) becomes a `--no-hash` scan and keeps its assertions.

New CLI tests, each with its own `--config` under `temp_dir`:

- Exclude regex prunes a directory (`re:(^|/)skip_me(/|$)` or `re:^skip_me$` on the directory name) so a file nested under it is absent, while a sibling file is present.
- Include regex does **not** prune directories: `include_patterns: ["ire:\\.txt$"]` still finds `keep/abc.txt` and skips `keep/photo.jpg`.
- Invalid `re:[unterminated` and empty `re:` in `--config` exit `2` before creating an inventory, and stderr names the pattern.
- Auto-load: set `HOME` to a temp directory containing `.config/filededup/settings.json` with a distinctive exclude (a fixture filename that built-in defaults would keep), run `filededup` **without** `--config`, and assert that file is absent. A malformed `.config/filededup/settings.json` in that isolated `HOME` exits `2` and must not fall through to the installed file or built-in defaults.
- Positional roots still override `roots` from the loaded settings file (using the isolated `HOME` user config).
- Hash on by default: a scan with no `--hash`/`--no-hash` still stores hashes; `--no-hash` stores none. `--threads 0` exits `2` (must be `>= 1`).
- Auto threads: with no `--threads`/config value, the startup log reports `threads=<max(1, std::thread::hardware_concurrency() - 1)>` (expected computed in the test). Explicit `--threads 4` still reports `local_threads=4` in the "Computing SHA-256 hashes" log line.

Do not add a CLI test whose result depends on whether host `${HOME}/.config/filededup/settings.json` or `/usr/local/etc/filededup/settings.json` is present; isolate `HOME` and/or pass explicit `--config`.

## README documentation

Update `README.md` in the same change. The scanner section is the source of truth for operators; `--help` text in `tools/scanner.cpp` must match it.

### Installed Directory Layout / Verify Installation

After the paragraph that describes `duplicate_evaluator` falling back to `/usr/local/etc/filededup/scoring_rules.json`, add the same rule for the scanner:

- With no `--config`, `filededup` loads `${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`), then built-in defaults if neither file exists.
- A file that exists but is invalid is an error (exit `2`). It is not skipped in favor of the next candidate.
- Say that include/exclude rules, including `@eaDir`, are edited in that JSON file; pattern and `@eaDir` rules are not CLI flags (worded without naming the removed flags, so the Verification grep stays clean).

### `### 1. File Scanner`

- Delete the four bullets for `--exclude`, `--include`, `--include-eadir`, and `--ignore-eadir`.
- Replace the `--hash` bullet: SHA-256 hashing is on by default; `--no-hash` disables it for a run (persistently: `"compute_hash": false` in `settings.json`).
- Replace the `--threads` bullet: default is auto, `max(1, CPU threads - 1)` (one core left for the OS); `"threads": 0` in `settings.json` means auto; `--threads <N>` still requires `>= 1`; network files always use one worker.
- Change the `--config` bullet so it is optional, and state the lookup order (`${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`), then built-in defaults) and the built-in default exclude list (`.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`).
- Add a short subsection **Include and exclude patterns** under the scanner section, with a copy-paste `settings.json` fragment and these rules:
  - Patterns are JSON strings. Globs are the default (`*`, `?`), case-sensitive, and must match the whole filename or the whole `/`-separated relative path.
  - `@eaDir` in `exclude_patterns` is what skips Synology metadata directories. Removing it from the array scans them. `"ignore_eadir"` is no longer read.
  - `"cache"` prunes a directory named `cache`. `"cache/*"` does not prune that directory; it only matches children.
  - Prefixes, case-sensitive, only at the start: `glob:`, `re:` / `regex:`, `ire:` / `iregex:`. Show one example of each.
  - JSON escaping: a regex backslash is `\\` in the file (`"ire:\\.(jpe?g|heic)$"`).
  - Exclude matches on a directory prune that subtree. Include patterns apply only to files; an empty `include_patterns` means all non-excluded files.
  - One-off rules: copy `settings.json` and pass `--config /path/to/copy.json`. Flags cannot add a pattern for a single run.
- Mention that `sudo cmake --install` overwrites `/usr/local/etc/filededup/settings.json`, so system-wide edits there should be merged back after installing; per-user overrides belong in `${HOME}/.config/filededup/settings.json` (loaded first) or a separate file passed with `--config`.

`--help` (`print_usage()`) must list the lookup order (`${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json`, then built-in defaults) in one or two lines, list `--no-hash` (not `--hash`) with hashing stated as default-on, show `--threads` default as `auto = CPU threads - 1`, and must not mention the removed flags (`--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`, `--hash`).

---

## Edge Cases & Risks

1. **Test isolation against host user/installed settings:**  
   If a developer has `${HOME}/.config/filededup/settings.json` or has run `sudo cmake --install build` (installing `/usr/local/etc/filededup/settings.json`), running `filededup` without `--config` will load one of those files (user file first). Tests that assert specific scan results without `--config` should isolate `HOME`, pass an explicit `--config`, or be aware of the effective `exclude_patterns` (e.g., none of their fixture paths match `.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`).
2. **Catastrophic backtracking in user-supplied `std::regex`:**  
   libstdc++'s `std::regex` uses backtracking; complex nested quantifiers can be slow or stack-heavy on very long paths. Pre-compiling with `std::regex::optimize` handles normal patterns cleanly, and keeping globs as the default avoids regex overhead for simple exclusions.
3. **Existing scripts / docs:**  
   Checked `misc/dedup_synonas_photos.sh` and `deployment/container_smoke.sh`: neither passes `--exclude`, `--include`, `--include-eadir`, or `--ignore-eadir`. `deployment/container_smoke.sh` copies `config/settings.json` and passes `--config /config/settings.json`, so it will pick up the updated format automatically.
4. **Existing installed `/usr/local/etc/filededup/settings.json` and user overrides:**  
   Re-running `sudo cmake --install build` overwrites the installed configuration with the updated default. Per-user custom patterns should live in `${HOME}/.config/filededup/settings.json` (loaded first and unaffected by install) or in a separate file passed via `--config`; system-wide customizations should be merged back after installing.
5. **Default-on hashing cost:**  
   A plain scan now hashes every file, so first NAS/datacenter scans are heavier than the old default. Metadata-only runs must pass `--no-hash` or set `"compute_hash": false`. Checked `misc/dedup_synonas_photos.sh` (never passes `--hash`) and `deployment/container_smoke.sh` (scanner invoked with explicit `--threads 1`, so immune to the auto-threads change, but it gains hash work by default — its assertions and runtime must still hold).
6. **Thread detection robustness:**  
   `std::thread::hardware_concurrency()` may return `0` on constrained runtimes/containers; `resolve_worker_threads()` clamps to `1`. Single-core hosts also resolve to `1`, so "CPU threads - 1" never drops below one worker.
7. **`HOME` unset or empty:**  
   Skip the `${HOME}/.config/filededup/settings.json` candidate and continue to `<installation root>/etc/filededup/settings.json`, then built-in defaults.

---

## Verification Plan

1. `cmake --build build -j` — clean build with no warnings.
2. `ctest --test-dir build --output-on-failure` — the [Testing](#testing) cases pass. Isolate `HOME` in auto-load tests; do not treat host `${HOME}/.config/filededup/settings.json` or `/usr/local/etc/filededup/settings.json` as fixtures.
3. README check: `README.md` scanner section and `filededup --help` no longer mention `--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`, or `--hash`; both describe `${HOME}/.config/filededup/settings.json`, then `<installation root>/etc/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`), then built-in defaults; both state hashing is default-on with a `--no-hash` opt-out and that `--threads` defaults to auto (CPU threads - 1); the README pattern subsection shows a glob, `re:`/`regex:`, `ire:`/`iregex:`, `glob:`, and a JSON-escaped backslash.
4. Staged install check (`cmake --install build --prefix /tmp/opencode/stage`) confirms `etc/filededup/settings.json` contains `"cache"` and `"@eaDir"` in `exclude_patterns`, has no `"ignore_eadir"`, has `"compute_hash": true`, and has `"threads": 0`.
5. Manual run in a clean environment (no overriding `${HOME}/.config/filededup/settings.json`; updated installed defaults or built-in fallback): `filededup <dir> --db /tmp/test.lmdb` on a multi-core host logs `hash=true` and `threads=<CPU threads - 1>` without any `--hash`/`--threads` flags; `--no-hash` logs `hash=false`; `--threads 4` logs `threads=4`.
