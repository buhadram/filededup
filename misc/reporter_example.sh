#!/usr/bin/env bash
# Example: print catalog summary counts for a deduplication run.
# Read-only: reporter never creates or modifies the catalog.
set -euo pipefail

DB="${DB:-filededup.lmdb}"

# Summary: total files, exact/similar groups, duplicate files,
# zero-byte files, missing-date files, manual-review recommendations.
reporter --db "${DB}"

# Full per-file listing (LMDB only) as CSV for a spreadsheet:
reporter --db "${DB}" --list-files --format csv > all_files.csv

# Or the default aligned table:
#   reporter --db "${DB}" --list-files
