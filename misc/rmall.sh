#!/usr/bin/env bash
set -euo pipefail

RMLIST="${1:-}"
CMD="${2:-ls}"

if [[ -z "$RMLIST" ]]; then
    echo "Usage: $0 <file_list> [command]   # command defaults to 'rm'" >&2
    exit 1
fi
if [[ ! -f "$RMLIST" ]]; then
    echo "Error: file '$RMLIST' not found" >&2
    exit 1
fi

# -d '\n' keeps spaces inside paths; -r skips empty input; -- stops option parsing.
#grep -F 'rm --' "$RMLIST" | xargs -d '\n' -r $CMD --

grep 'rm --' "$RMLIST" | sed -E "s#^[[:space:]]*rm -- #${CMD} #" | sh
