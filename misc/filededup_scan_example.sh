#!/usr/bin/env bash
# Example: scan directories with filededup (the scanner).
#
# Prerequisites: the tools are installed (`cmake --install`) or run from
# the build tree (adjust the command prefix). One-time catalog creation
# is included; rescans are incremental.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
ROOTS="${ROOTS:-/path/to/your/photos}"
# Hashing is ON by default; workers auto-size to CPU threads - 1.
# Pin them with THREADS=<n> (e.g. THREADS=$(nproc)).
THREADS_ARRAY=()
if [[ -n "${THREADS+x}" ]]; then
    THREADS_ARRAY=(--threads "${THREADS}")
fi

# 1. Create the catalog once (idempotent; never clears valid data).
filededup catalog init --db "${DB}"

# 2. Scan (default LMDB mode, SHA-256 hashing on, auto worker threads).
#    Live progress JSON is written for progress_server_example.sh.
filededup ${ROOTS} \
    --db "${DB}" \
    --progress-file /tmp/scan-progress.json \
    "${THREADS_ARRAY[@]}"

# 3. Verify catalog integrity at any time.
filededup catalog check --db "${DB}"
