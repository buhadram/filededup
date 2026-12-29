#!/usr/bin/env bash
# Example: preview moving surplus duplicate copies to a review folder.
#
# Prerequisites: recommendations from duplicate_evaluator_example.sh.
# file_organizer only MOVES proposed copies into File_Review by category
# and never deletes anything. This example stays in --dry-run; uncomment
# the last line to perform the moves after reviewing the preview.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
REVIEW_ROOT="${REVIEW_ROOT:-File_Review}"

# Preview: prints/records planned operations without touching files.
file_organizer --db "${DB}" \
    --review-root "${REVIEW_ROOT}" \
    --dry-run \
    --log-level debug \
    --log-file /tmp/organize_preview.log

# Inspect File_Review/ and the log, then uncomment to move for real:
# file_organizer --db "${DB}" --review-root "${REVIEW_ROOT}"
