## Summary

> **Status:** Implemented and merged. This is the original PR description, kept as a design record — figures from that time (test counts, benchmark numbers) are historical; the current suite has 102 tests (`ctest --test-dir build`).

- `reporter --list-files` prints one row per file in an LMDB catalog: `file_id`, full path, `created` (UTC ISO 8601 from `ctime_ns`), and the first 12 hex characters of the full SHA-256.
- The default output is an aligned table. `--format csv` writes RFC 4180 CSV with a header row.
- The listing replaces the summary. All rows come from one read snapshot, in `file_id` order.

## Design notes

- LMDB storage only. `--storage json` exits with code 2, because the JSON inventory records birth time only (null when unavailable). The same file would show a different `created` value than in LMDB output.
- `created` is the birth time where the filesystem reports it. Otherwise it is the inode change time, and the catalog does not record which. The plan (§3.7) and the README say so.
- Exit codes: 0 on success; 2 for a usage error (`--format` without `--list-files`, an unknown format, or `--storage json`); 1 when the catalog cannot be opened or read.
- In table output, table widths count UTF-8 code points, not terminal columns, so wide CJK characters will look misaligned. Control characters and invalid UTF-8 print as `?`.
- Table output makes two passes over the same snapshot to size the columns, so rows are not buffered in memory.

## Testing

- Full ctest: 81 of 81 pass (74 existing, plus 7 new in `tests/test_reporter_listing.cpp`).
- `tools/reporter.cpp` compiles with `-Wall -Wextra`, with and without LMDB.
- 100k-row benchmark catalog: the table lists in 0.20 s and CSV in 0.06 s. Peak RSS is about 106 MB in both modes, against a 97.7 MiB database file.
- The default summary is unchanged. No existing lines in `tools/reporter.cpp` were removed, and the existing summary assertions pass.

## Files

- `tools/reporter.cpp`: `--list-files`, `--format`, usage text
- `tests/test_reporter_listing.cpp` (new) and `CMakeLists.txt`: test target
- `plan/Intelligent_File_Deduplication_Development_Plan.md`: §3.7 and the tool table row
- `README.md`: reporter section

🤖 Generated with [Claude Code](https://claude.com/claude-code)
