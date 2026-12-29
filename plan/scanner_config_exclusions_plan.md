# Plan: Centralize `filededup` Exclusions & Inclusions in Default `settings.json`

**Status:** Draft  
**Date:** 2026-12-28  
**Branch:** `feature/scanner-config-exclusions`

## Goal

Simplify the `filededup` scanner CLI, centralize all include/exclude rules (including Synology `@eaDir` handling) into `settings.json`, and support regular expressions alongside globs:

1. Remove `--include-eadir`, `--ignore-eadir`, `--exclude`, and `--include` CLI flags from `filededup`.
2. Move `@eaDir` exclusion into `exclude_patterns` in `config/settings.json` (which is installed to `${CMAKE_INSTALL_SYSCONFDIR}/filededup/settings.json`, default `/usr/local/etc/filededup/settings.json`).
3. Automatically load the default `settings.json` when `--config` is not passed on the command line.
4. Enhance `exclude_patterns` and `include_patterns` to support **regular expressions** (case-sensitive and case-insensitive, pre-compiled once and validated at startup) in addition to existing `*`/`?` globs.

---

## Current State (from the code)

- **`config/settings.json`** is already installed to `${CMAKE_INSTALL_SYSCONFDIR}/filededup/settings.json` (default `/usr/local/etc/filededup/settings.json`) by `CMakeLists.txt:283-288`. It currently contains:
  ```json
  "exclude_patterns": [".git", "build", "*.tmp"],
  "include_patterns": [],
  "ignore_eadir": true,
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
    "compute_hash": false,
    "threads": 1,
    "log_level": "info",
    "log_file": "",
    "review_root": "File_Review"
  }
  ```
- Users who want to add or remove patterns (including opting in to `@eaDir` or adding `include_patterns`) edit `/usr/local/etc/filededup/settings.json` or pass `--config /path/to/custom_settings.json`.

### 2. Automatic Default Config Lookup in `filededup`

Mirror `duplicate_evaluator`'s resolution order in `tools/scanner.cpp`:

1. **Compile-time sysconfdir (`CMakeLists.txt`):**
   Add `FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"` as a **PRIVATE** compile definition on the `filededup` executable only (`add_executable(filededup tools/scanner.cpp)`), the same way `duplicate_evaluator` gets it. Do not put it on `filededup_foundation` — tests and other tools must not inherit the scanner's install path.
2. **Resolution order in `tools/scanner.cpp`:**
   The first candidate is **CWD-relative** `config/settings.json`, not "the repository root". `ctest` runs with the build directory as CWD, so CLI tests do not automatically see the repo's `config/settings.json`.
   - If `--config <path>` is explicitly provided: load `<path>` and exit `2` if missing or invalid (unchanged).
   - If `--config` is **not** provided:
     1. If `config/settings.json` exists relative to the process CWD, load it.
     2. Otherwise, if `${FILEDEDUP_DEFAULT_SYSCONFDIR}/settings.json` exists (e.g. `/usr/local/etc/filededup/settings.json`), load it.
     3. A candidate that exists but is malformed JSON, has invalid field types, or fails pattern compilation exits `2` with the file path and error. Do not fall through to the next candidate.
     4. If neither file exists, use built-in `ScannerConfig` defaults.
3. **Built-in `ScannerConfig` fallback defaults (`core/config.hpp`):**
   - Set default `exclude_patterns` to `{".git", "build", "node_modules", "*.tmp", "cache/*", "@eaDir"}` so that even when running without any `settings.json` on disk, `@eaDir` and common junk directories remain excluded.
   - Note: when `settings.json` *is* loaded and defines `"exclude_patterns"`, `read_string_array()` replaces `config.exclude_patterns` with the JSON array (so removing `"@eaDir"` from `settings.json` cleanly disables `@eaDir` exclusion).
4. **Startup logging:**
   - Log the loaded config path (or `config=builtin-defaults`) and the effective count of `exclude_patterns` / `include_patterns` in the scanner startup log line.
5. **CLI roots precedence (existing behavior preserved):**
   - `settings.json` has `"roots": ["."]`. Passing positional root paths on the CLI (`filededup /mnt/synonas/photos --db ...`) continues to override `config.roots` (`tools/scanner.cpp:659-661`).

### 3. CLI & Config Cleanup

- **`tools/scanner.cpp`:**
  - Remove `--exclude`, `--include`, `--include-eadir`, and `--ignore-eadir` from `print_usage()`, argument parsing, and the `saw_include_eadir && saw_ignore_eadir` conflict check. Passing any of these flags will now be rejected as `Unknown argument: ...` (exit `2`).
  - Remove the `config.ignore_eadir` branches in root checking and directory traversal.
  - **Root exclusion check:** Replace the `is_eadir_path(root)` root check with the same exclude matcher used during traversal, tested against **each path component** of the root (the component is the "filename"; there is no relative path). Do **not** run `regex_search` on the absolute `root.generic_string()`. An unanchored pattern such as `re:photos` would otherwise skip an explicitly requested root like `/mnt/photos`. Skipping `/photos/@eaDir` or `/photos/@eaDir/thumbs` still works, because a component equals `@eaDir`.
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
- **Root exclusion:** Check each component of `root` as well as `root.generic_string()` against the compiled exclude matcher so regex patterns like `"re:^@eaDir$"` or `"re:(^|/)#recycle(/|$)"` also skip explicitly passed excluded roots.
- **JSON escaping:** Backslashes in JSON strings must be escaped (e.g. `"re:\\.tmp$"`). Document this with concrete examples in `README.md`.

#### Pre-compilation & fail-fast validation (`core/config.hpp`, `core/config.cpp`)
- Add a lightweight `PatternMatcher` class (holding a `std::vector<CompiledPattern>`, where each entry stores either a glob string or a pre-compiled `std::regex` with `std::regex::ECMAScript | std::regex::optimize` and optional `std::regex::icase`).
- Compile `exclude_patterns` and `include_patterns` **once** before scanning (and validate inside `load_scanner_config()`), avoiding per-file regex compilation on 100k–1M file scans.
- Validation rules (fail fast with exit `2` and a clear error message naming the field index and pattern):
  - Reject empty expressions after a regex prefix (e.g. `"re:"`, `"regex:"`, `"ire:"`, `"iregex:"`) so a typo cannot silently match every file.
  - Catch `std::regex_error` during compilation and report the offending pattern and error detail.
- Keep `matches_glob()` and the existing `matches_any_pattern(const std::vector<std::string>&, ...)` overload working (updating it or providing `PatternMatcher::compile()` + `PatternMatcher::matches(filename, relative_path)` for the scanner hot path).

---

## Files to Modify

| File | Planned Changes |
| --- | --- |
| `config/settings.json` | Remove `"ignore_eadir"`; set `"exclude_patterns"` to `".git"`, `"build"`, `"node_modules"`, `"*.tmp"`, `"cache"`, `"@eaDir"`. |
| `CMakeLists.txt` | Define `FILEDEDUP_DEFAULT_SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}/filededup"` on `filededup` (matching `duplicate_evaluator`). |
| `core/config.hpp` | Remove `ignore_eadir` field and `is_eadir_path()`; initialize `exclude_patterns` with built-in defaults including `"@eaDir"`; declare `PatternMatcher` (glob + `re:`/`regex:`/`ire:`/`iregex:`/`glob:` support). |
| `core/config.cpp` | Remove `ignore_eadir` parsing and `is_eadir_path()`; implement `PatternMatcher::compile()` and `PatternMatcher::matches()` using `<regex>`, and validate patterns in `load_scanner_config()`. |
| `tools/scanner.cpp` | Auto-load `./config/settings.json` → `${FILEDEDUP_DEFAULT_SYSCONFDIR}/settings.json` → built-in defaults when `--config` is omitted; remove `--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`; compile `PatternMatcher` instances once for exclude/include; generalize root-level exclusion check using the exclude matcher; update startup log & `--help`. |
| `tests/filededup_tests.cpp` | See [Testing](#testing). Required, not optional. |
| `README.md` | See [README documentation](#readme-documentation). Required in the same change as the code. |
| `plan/Intelligent_File_Deduplication_Development_Plan.md` | Note the superseding change moving `@eaDir` and include/exclude patterns (with glob + regex support) exclusively to `settings.json`. |

---

## Testing

Tests live in `tests/filededup_tests.cpp` and run with `ctest --test-dir build --output-on-failure`. `ctest` uses the build directory as CWD, so a CLI test does **not** see the repo's `config/settings.json` unless it `chdir`s or passes `--config`. Do not assert "no `--config`" behavior against the host's `/usr/local/etc/filededup/settings.json`.

### Unit tests (no scan, no host config)

- `ScannerConfig` built-in `exclude_patterns` is exactly `.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`. There is no `ignore_eadir` field.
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

- `ScannerIgnoresEadirByDefaultAndHonorsIncludeEadirFlag` — drop `--include-eadir`. Default exclusion of `@eaDir` is asserted with an explicit `--config` whose `exclude_patterns` includes `@eaDir` (or by unit-testing built-in defaults, not by hoping the host sysconfdir matches). A second run with `--config` that omits `@eaDir` must inventory the file inside `@eaDir`.
- `ScannerRejectsCombiningIncludeAndIgnoreEadir` — replace with rejection of each removed flag (`--exclude`, `--include`, `--include-eadir`, `--ignore-eadir`), exit code `2`.
- `ScannerEmitsValidatedInventoryWithMetadataExcludeIncludeHashAndLogs` already passes `--config`; keep it, and add a regex variant rather than relying on removed CLI flags.

New CLI tests, each with its own `--config` under `temp_dir`:

- Exclude regex prunes a directory (`re:(^|/)skip_me(/|$)` or `re:^skip_me$` on the directory name) so a file nested under it is absent, while a sibling file is present.
- Include regex does **not** prune directories: `include_patterns: ["ire:\\.txt$"]` still finds `keep/abc.txt` and skips `keep/photo.jpg`.
- Invalid `re:[unterminated` and empty `re:` in `--config` exit `2` before creating an inventory, and stderr names the pattern.
- Auto-load: `chdir` to a temp directory that contains `config/settings.json` with a distinctive exclude (a fixture filename that built-in defaults would keep), run `filededup` **without** `--config`, and assert that file is absent. A malformed `config/settings.json` in that CWD exits `2` and must not fall through to built-in defaults.
- Positional roots still override `roots` from the loaded settings file.

Do not add a CLI test whose result depends on whether `/usr/local/etc/filededup/settings.json` is installed.

## README documentation

Update `README.md` in the same change. The scanner section is the source of truth for operators; `--help` text in `tools/scanner.cpp` must match it.

### Installed Directory Layout / Verify Installation

After the paragraph that describes `duplicate_evaluator` falling back to `/usr/local/etc/filededup/scoring_rules.json`, add the same rule for the scanner:

- With no `--config`, `filededup` loads CWD-relative `config/settings.json`, then `/usr/local/etc/filededup/settings.json`, then built-in defaults.
- A file that exists but is invalid is an error (exit `2`). It is not skipped in favor of the next candidate.
- Say that include/exclude rules, including `@eaDir`, are edited in that JSON file. There are no `--exclude`, `--include`, `--include-eadir`, or `--ignore-eadir` flags.

### `### 1. File Scanner`

- Delete the four bullets for `--exclude`, `--include`, `--include-eadir`, and `--ignore-eadir`.
- Change the `--config` bullet so it is optional, and state the lookup order and the built-in default exclude list (`.git`, `build`, `node_modules`, `*.tmp`, `cache`, `@eaDir`).
- Add a short subsection **Include and exclude patterns** under the scanner section, with a copy-paste `settings.json` fragment and these rules:
  - Patterns are JSON strings. Globs are the default (`*`, `?`), case-sensitive, and must match the whole filename or the whole `/`-separated relative path.
  - `@eaDir` in `exclude_patterns` is what skips Synology metadata directories. Removing it from the array scans them. `"ignore_eadir"` is no longer read.
  - `"cache"` prunes a directory named `cache`. `"cache/*"` does not prune that directory; it only matches children.
  - Prefixes, case-sensitive, only at the start: `glob:`, `re:` / `regex:`, `ire:` / `iregex:`. Show one example of each.
  - JSON escaping: a regex backslash is `\\` in the file (`"ire:\\.(jpe?g|heic)$"`).
  - Exclude matches on a directory prune that subtree. Include patterns apply only to files; an empty `include_patterns` means all non-excluded files.
  - One-off rules: copy `settings.json` and pass `--config /path/to/copy.json`. Flags cannot add a pattern for a single run.
- Mention that `sudo cmake --install` overwrites `/usr/local/etc/filededup/settings.json`, so local edits there should be merged or kept in a separate file passed with `--config`.

`--help` (`print_usage()`) must list the same lookup order in one or two lines and must not mention the removed flags.

---

## Edge Cases & Risks

1. **Test isolation against host `/usr/local/etc/filededup/settings.json`:**  
   If a developer has already run `sudo cmake --install build`, running `filededup` in a temporary directory without `--config` will load `/usr/local/etc/filededup/settings.json`. Tests that assert specific scan results without `--config` should either pass an explicit `--config` or be aware of the default `exclude_patterns` (e.g., none of their fixture paths match `.git`, `build`, `node_modules`, `*.tmp`, `cache/*`, `@eaDir`).
2. **Catastrophic backtracking in user-supplied `std::regex`:**  
   libstdc++'s `std::regex` uses backtracking; complex nested quantifiers can be slow or stack-heavy on very long paths. Pre-compiling with `std::regex::optimize` handles normal patterns cleanly, and keeping globs as the default avoids regex overhead for simple exclusions.
3. **Existing scripts / docs:**  
   Checked `misc/dedup_synonas_photos.sh` and `deployment/container_smoke.sh`: neither passes `--exclude`, `--include`, `--include-eadir`, or `--ignore-eadir`. `deployment/container_smoke.sh` copies `config/settings.json` and passes `--config /config/settings.json`, so it will pick up the updated format automatically.
4. **Existing user `/usr/local/etc/filededup/settings.json`:**  
   Re-running `sudo cmake --install build` will overwrite `/usr/local/etc/filededup/settings.json` with the updated default. Users with custom patterns should either merge their changes or pass a separate file via `--config`.

---

## Verification Plan

1. `cmake --build build -j` — clean build with no warnings.
2. `ctest --test-dir build --output-on-failure` — the [Testing](#testing) cases pass. Do not treat a host `/usr/local/etc/filededup/settings.json` as the fixture.
3. README check: `README.md` scanner section and `filededup --help` no longer mention `--exclude`, `--include`, `--include-eadir`, or `--ignore-eadir`; both describe CWD-relative `config/settings.json`, then the installed settings file, then built-in defaults; the README pattern subsection shows a glob, `re:`/`regex:`, `ire:`/`iregex:`, `glob:`, and a JSON-escaped backslash.
4. Staged install check (`cmake --install build --prefix /tmp/opencode/stage`) confirms `etc/filededup/settings.json` contains `"cache"` and `"@eaDir"` in `exclude_patterns` and has no `"ignore_eadir"`.
