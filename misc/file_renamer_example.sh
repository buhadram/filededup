#!/usr/bin/env bash
# Example: rename kept media files with a capture-date prefix.
#
# Prerequisite: files already organized/deduplicated (or at least scanned
# and metadata-extracted). This example stays in --dry-run; uncomment the
# last line to apply the renames after reviewing the preview.
# Output names look like: 2026-12-27_20-38-01_IMG_1234.JPG
set -euo pipefail

DB="${DB:-filededup.lmdb}"

# Preview renames using embedded capture dates (default --date-source).
file_renamer --db "${DB}" --dry-run

# Preview filename-date backfill without renaming (embedded metadata only;
# only valid together with the option below):
#   file_renamer --db "${DB}" --fill-date-from-filename --no-rename --dry-run

# Uncomment to apply the previewed renames for real:
# file_renamer --db "${DB}"
#
# Variants:
#   --date-source filesystem-modified   # use mtime when no EXIF date exists
#   --lowercase                         # lowercase the whole new filename
#   --fill-date-from-filename           # also write inferred dates into
#                                       # embedded metadata (needs exiftool)
