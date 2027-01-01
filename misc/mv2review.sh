#!/usr/bin/env bash

set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $(basename "$0") <duplicates.txt>" >&2
    exit 1
fi

DUPLIST="$1"

OUT_DIR="${OUT_DIR:-.}"
REVIEW_DIR="${REVIEW_DIR:-${OUT_DIR}/File_Review}"

mkdir "${REVIEW_DIR}"

grep 'rm --' "$DUPLIST" | sed 's/^[[:space:]]*rm --/mv/; s#$# ./For_Review#' | sh
