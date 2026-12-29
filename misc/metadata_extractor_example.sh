#!/usr/bin/env bash
# Example: extract metadata and guarantee SHA-256 hashes.
#
# Prerequisites: a catalog created and scanned by
# filededup_scan_example.sh, plus exiftool/ffprobe on PATH.
# Extraction is resumable: only pending records are processed, so an
# interrupted run can simply be repeated to finish the rest.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
THREADS="${THREADS:-$(nproc)}"

# Bounded first pass: one batch of 50, then stop; rerun to resume.
metadata_extractor --db "${DB}" \
    --threads "${THREADS}" \
    --batch-size 50 \
    --max-batches 1

# Finish the remaining pending files, keeping raw ExifTool/ffprobe JSON
# in the catalog for debugging (optional flag).
metadata_extractor --db "${DB}" \
    --threads "${THREADS}" \
    --store-raw-metadata \
    --log-level info \
    --log-file /tmp/metadata_extract.log
