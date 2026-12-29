#!/usr/bin/env bash
# Example: score duplicate groups and recommend keep/move decisions.
#
# Prerequisites: duplicate groups from duplicate_detector_similar_example.sh.
# This tool never moves or deletes files; it only writes recommendations.
set -euo pipefail

DB="${DB:-filededup.lmdb}"

# Prefer the repository scoring rules when run from the project root,
# otherwise the installed /usr/local/etc/filededup/scoring_rules.json
# (the tool also falls back to built-in weights when neither exists).
CONFIG="${SCORING_RULES:-}"
if [[ -z "${CONFIG}" ]]; then
    if [[ -f config/scoring_rules.json ]]; then
        CONFIG="config/scoring_rules.json"
    else
        CONFIG="/usr/local/etc/filededup/scoring_rules.json"
    fi
fi

duplicate_evaluator --db "${DB}" --config "${CONFIG}"
