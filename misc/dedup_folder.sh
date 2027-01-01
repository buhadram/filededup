#!/usr/bin/env bash
# Generic photo/file deduplication pipeline.
# Override locations via environment variables (OUT_DIR, LMDBFILE, DUPLICATE_LIST,
# ZEROSIZE_LIST, SUGGESTION_JSON, CFGPATH, CONFIG_JSON, SETTINGS_JSON, REVIEW_DIR,
# LOG_DIR, THREADS, RUN_BENCH).
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "Usage: $0 <path>"
    exit 1
fi

FULLPATH="${1}"
while [[ "${FULLPATH}" != "/" && "${FULLPATH}" == */ ]]; do
    FULLPATH="${FULLPATH%/}"
done
if [[ -z "${FULLPATH}" || "${FULLPATH}" == "/" || "${FULLPATH}" != */* ]]; then
    echo "Error: Path must contain at least two components."
    exit 1
fi

LAST="${FULLPATH##*/}"
TEMP="${FULLPATH%/*}"
SECOND_LAST="${TEMP##*/}"

if [[ -n "${SECOND_LAST}" ]]; then
    NAME="${SECOND_LAST}_${LAST}"
else
    NAME="${LAST}"
fi

echo "DB Name: ${NAME}"

OUT_DIR="${OUT_DIR:-.}"
mkdir -p "${OUT_DIR}"

LMDBFILE="${LMDBFILE:-${OUT_DIR}/${NAME}.lmdb}"
DUPLICATE_LIST="${DUPLICATE_LIST:-${OUT_DIR}/${NAME}_duplicates_exact.txt}"
ZEROSIZE_LIST="${ZEROSIZE_LIST:-${OUT_DIR}/${NAME}_zero_size.txt}"
SUGGESTION_JSON="${SUGGESTION_JSON:-${OUT_DIR}/${NAME}_rename_suggestions.json}"
REVIEW_DIR="${REVIEW_DIR:-${OUT_DIR}/File_Review}"
THREADS="${THREADS:-$(nproc)}"

if [[ -n "${LOG_DIR:-}" ]]; then
    mkdir -p "${LOG_DIR}"
else
    LOG_DIR="$(mktemp -d "${TMPDIR:-/tmp}/filededup-${NAME}.XXXXXX")"
fi

CFGPATH="${CFGPATH:-${XDG_CONFIG_HOME:-${HOME}/.config}/filededup}"

resolve_config() {
    local filename="$1"
    local candidate
    for candidate in \
        "${CFGPATH}/${filename}" \
        "./config/${filename}" \
        "/usr/local/etc/filededup/${filename}"; do
        if [[ -f "${candidate}" ]]; then
            printf '%s\n' "${candidate}"
            return 0
        fi
    done
    return 1
}

CONFIG_JSON="${CONFIG_JSON:-$(resolve_config scoring_rules.json || true)}"
SETTINGS_JSON="${SETTINGS_JSON:-$(resolve_config settings.json || true)}"

SCAN_CFG_ARGS=()
if [[ -n "${SETTINGS_JSON}" ]]; then
    SCAN_CFG_ARGS=(--config "${SETTINGS_JSON}")
fi

EVAL_CFG_ARGS=()
if [[ -n "${CONFIG_JSON}" ]]; then
    EVAL_CFG_ARGS=(--config "${CONFIG_JSON}")
fi

echo
echo LMDBFILE="${LMDBFILE}"
echo DUPLICATE_LIST="${DUPLICATE_LIST}"
echo ZEROSIZE_LIST="${ZEROSIZE_LIST}"
echo SUGGESTION_JSON="${SUGGESTION_JSON}"
echo REVIEW_DIR="${REVIEW_DIR}"
echo THREADS="${THREADS}"

echo "Output dir: ${OUT_DIR}"
echo "Log dir:    ${LOG_DIR}"

# 1
filededup catalog init --db "${LMDBFILE}"

# 2
echo
echo "running filededup ..."
filededup "${FULLPATH}" \
    --db "${LMDBFILE}" \
    "${SCAN_CFG_ARGS[@]}" \
    --threads "${THREADS}" \
    --track-missing \
    --log-level debug

if [[ "${RUN_BENCH:-0}" == "1" ]]; then
    benchmark_catalog \
        --sizes 500,10000 \
        --lookups 200 \
        --json-max-rows 500 \
        --detector-max-rows 500 \
        --heap-iterations 2 \
        --work-dir "${LOG_DIR}/filededup-bench" \
        --output "${LOG_DIR}/benchmark.json" \
        --markdown "${LOG_DIR}/benchmark.md"

    echo "Reports: ${LOG_DIR}/benchmark.json ${LOG_DIR}/benchmark.md"
fi

# 3
echo
echo "duplicate_detector ..."
duplicate_detector \
    --db "${LMDBFILE}" \
    --exact-only \
    --threads "${THREADS}" \
    --progress-file "${LOG_DIR}/dupdet.log"

# 4
echo "reporter ..."
reporter --db "${LMDBFILE}" --list-files --duplicates
reporter --db "${LMDBFILE}" --list-files --missing

# 5a
echo
echo "running list_duplicates.py ..."
list_duplicates.py --db "${LMDBFILE}" --type exact --output "${DUPLICATE_LIST}"

# 5b - list zero-size files (cannot use --type or --limit)
echo
echo "running list_duplicates.py --zero-size ..."
list_duplicates.py --db "${LMDBFILE}" --output "${ZEROSIZE_LIST}" --zero-size

# 6
duplicate_evaluator --db "${LMDBFILE}" "${EVAL_CFG_ARGS[@]}"

# 7
echo
echo "Organizing files..."
file_organizer --db "${LMDBFILE}" --dry-run --log-level info --review-root "${REVIEW_DIR}"

# 8a
echo
echo "Content of ${DUPLICATE_LIST}:"
cat "${DUPLICATE_LIST}"

# 8b
echo
echo "Content of ${ZEROSIZE_LIST}:"
cat "${ZEROSIZE_LIST}"


# 9
echo
echo "file renaming (dry-run)..."
file_renamer \
    --db "${LMDBFILE}" \
    --dry-run \
    --lowercase \
    --fill-date-from-filename \
    --suggestions "${SUGGESTION_JSON}" \
    --log-level debug

echo
echo "Progress saved in: ${LOG_DIR}"

