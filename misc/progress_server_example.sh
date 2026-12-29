#!/usr/bin/env bash
# Example: watch a scan/detection progress file in a web dashboard.
#
# Start this script in one terminal BEFORE launching the tool run, then
# in a second terminal run e.g.:
#   filededup /path/to/scan --db filededup.lmdb \
#       --progress-file /tmp/scan-progress.json
# or: duplicate_detector --db filededup.lmdb \
#       --progress-file /tmp/dupdet.log
set -euo pipefail

PROGRESS_FILE="${PROGRESS_FILE:-/tmp/scan-progress.json}"
HOST="${HOST:-127.0.0.1}"
PORT="${PORT:-8080}"

echo "Dashboard: http://${HOST}:${PORT}/  (watching ${PROGRESS_FILE})"
echo "JSON API:  http://${HOST}:${PORT}/api/status"

# --exit-on-complete is intentionally off: the dashboard stays up so the
# final result remains visible. Add it to stop when the run finishes.
exec progress_server.py \
    --progress-file "${PROGRESS_FILE}" \
    --host "${HOST}" \
    --port "${PORT}" \
    --poll-ms 1000
