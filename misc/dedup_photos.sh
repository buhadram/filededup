#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 1 ]]; then
	echo "Usage: $0 <path>"
	exit 1
fi

FULLPATH="${1%/}"
if [[ "$FULLPATH" != */* ]]; then
    echo "Error: Path must contain at least two components."
    exit 1
fi

LAST="${FULLPATH##*/}"
TEMP="${FULLPATH%/*}"
SECOND_LAST="${TEMP##*/}"

NAME="${SECOND_LAST}_${LAST}"

echo "DB Name: $NAME"

LMDBFILE="${HOME}/${NAME}.lmdb"
OUT_TXT="${HOME}/${NAME}_duplicates_exact.txt"
ZERO_TXT="${HOME}/${NAME}_zero_size.txt"
CFGPATH="${HOME}/.config/filededup"
CONFIG_JSON="${CFGPATH}/scoring_rules.json"
SUGGESTION_JSON="${CFGPATH}/rename_suggestions.json"
SETTINGS_JSON="${CFGPATH}/settings.json"
REVIEW_DIR=./File_Review

# 1
filededup catalog init --db "${LMDBFILE}" --config "${CONFIG_JSON}"

# 2
echo
echo running filededup ...
filededup "${FULLPATH}" --db "${LMDBFILE}" --config "${CONFIG_JSON}" --log-level debug --log-file /tmp/filededup.log

benchmark_catalog \
    --sizes 500,10000 \
    --lookups 200 \
    --json-max-rows 500 \
    --detector-max-rows 500 \
    --heap-iterations 2 \
    --work-dir /tmp/filededup-bench \
    --output /tmp/benchmark.json \
    --markdown /tmp/benchmark.md

echo "Reports: /tmp/benchmark.json /tmp/benchmark.md"

# 3
echo
echo duplicate_detector ...
duplicate_detector --db "${LMDBFILE}" --exact-only --threads $(nproc) --progress-file /tmp/dupdet.log
reporter --db "${LMDBFILE}"

# 4a
echo 
echo running list_duplocates.py
list_duplicates.py --db "${LMDBFILE}" --type exact --output "${OUT_TXT}"

# 4b - list zero-size files (cannot use --type or --limit)
echo
echo running list_duplicates.py --zero-size:
list_duplicates.py --db "${LMDBFILE}" --output "${ZERO_TXT}" --zero-size

# 5
duplicate_evaluator --db "${LMDBFILE}" --config "${CONFIG_JSON}"

# 6
echo
echo Organizing files...
file_organizer --db "${LMDBFILE}" --dry-run --log-level info --review-root ${REVIEW_DIR}

# 7
echo
echo "Content of ${OUT_TXT}:"
cat ${NAME}_duplicates_exact.txt

# 8
echo
echo file renaming ...
file_renamer --db "${LMDBFILE}" --dry-run --lowercase --fill-date-from-filename --suggestions "${SUGGESTION_JSON}" --log-level debug --log-file /tmp/renamer.log


# 9

