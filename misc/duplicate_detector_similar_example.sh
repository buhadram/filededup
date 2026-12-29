#!/usr/bin/env bash
# Example: detect exact AND similar duplicates across images, videos,
# and audio (full detection -- no --exact-only, no --no-* toggles).
#
# Prerequisites: catalog scanned by filededup_scan_example.sh and
# metadata extracted by metadata_extractor_example.sh for the richest
# similarity results. Progress JSON is written to /tmp/dupdet.log so
# progress_server_example.sh can watch this run live.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
THREADS="${THREADS:-$(nproc)}"   # one worker per CPU

duplicate_detector --db "${DB}" \
    --threads "${THREADS}" \
    --progress-file /tmp/dupdet.log

# Defaults cover every similarity stage:
#   exact SHA-256 duplicates, image pHash+dHash (thresholds 8/10,
#   aspect tolerance 0.15), video frame pHashes (5 frames, threshold 10,
#   duration tolerance 2.0s), and audio fingerprints (similarity >= 0.85,
#   duration tolerance 2.0s).
#
# Faster exact-only first pass instead:
#   duplicate_detector --db "${DB}" --exact-only
