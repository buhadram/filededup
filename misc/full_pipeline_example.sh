#!/usr/bin/env bash
# Example: the full deduplication pipeline, end to end, generically.
#
#   init -> scan -> extract metadata -> detect similar duplicates ->
#   evaluate -> report/list -> organizer preview
#
# Mutating steps stay in preview mode (file_organizer --dry-run); the
# real organize/rename commands are shown commented at the end.
# Override locations with ROOTS=... DB=... environment variables.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
ROOTS="${ROOTS:-/path/to/your/photos}"
THREADS="${THREADS:-$(nproc)}"
CONFIG="${SCORING_RULES:-/usr/local/etc/filededup/scoring_rules.json}"

filededup catalog init --db "${DB}"
filededup ${ROOTS} --db "${DB}" --threads "${THREADS}" \
    --progress-file /tmp/scan-progress.json

metadata_extractor --db "${DB}" --threads "${THREADS}"

# Full detection: exact + similar images/videos/audio, all CPU threads,
# progress published to /tmp/dupdet.log for progress_server_example.sh.
duplicate_detector --db "${DB}" --threads "${THREADS}" \
    --progress-file /tmp/dupdet.log

duplicate_evaluator --db "${DB}" --config "${CONFIG}"

reporter --db "${DB}"
list_duplicates.py --db "${DB}" --output duplicates.txt

# Preview moves into File_Review; uncomment the second line to apply.
file_organizer --db "${DB}" --dry-run
# file_organizer --db "${DB}" --review-root File_Review
