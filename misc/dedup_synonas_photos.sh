#!/usr/bin/bash
set -euo pipefail

NAME="synonasphotos"
LMDBFILE="${HOME}/${NAME}.lmdb"
OUT_TXT="${HOME}/${NAME}_duplicates_exact.txt"
CONFIG_JSON="/usr/local/etc/filededup/scoring_rules.json"

filededup catalog init --db "${LMDBFILE}"
filededup /mnt/synonas/photos --db "${LMDBFILE}"
duplicate_detector --db "${LMDBFILE}" --exact-only --threads $(nproc) --progress-file /tmp/dupdet.log
reporter --db "${LMDBFILE}"
list_duplicates.py --db "${LMDBFILE}" --type exact --output "${OUT_TXT}"
duplicate_evaluator --db "${LMDBFILE}" --config "${CONFIG_JSON}"

echo
echo Organizing files...
file_organizer --db "${LMDBFILE}" --dry-run

echo
echo "Content of ${OUT_TXT}:"
cat ${NAME}_duplicates_exact.txt
