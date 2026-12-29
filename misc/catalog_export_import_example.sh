#!/usr/bin/env bash
# Example: back up a catalog to canonical JSON, then restore and verify it.
#
# db_to_json exports a read-only snapshot; json_to_db --catalog rebuilds a
# fresh catalog from it (new destination, --create required) and publishes
# it atomically only after full validation.
set -euo pipefail

DB="${DB:-filededup.lmdb}"
SNAPSHOT="${SNAPSHOT:-file_catalog.json}"
RESTORED="${RESTORED:-restored.lmdb}"

db_to_json --db "${DB}" --output "${SNAPSHOT}"

# Refuse to clobber an existing restore destination.
if [[ -e "${RESTORED}" ]]; then
    echo "Refusing to overwrite existing ${RESTORED}" >&2
    exit 1
fi

json_to_db --catalog "${SNAPSHOT}" --db "${RESTORED}" --create
filededup catalog check --db "${RESTORED}"
