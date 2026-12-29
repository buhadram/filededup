#!/usr/bin/env bash
# Example: list every duplicate group member path, or every zero-size
# file as bare paths for reviewed deletion.
set -euo pipefail

DB="${DB:-filededup.lmdb}"

# Duplicate groups (exports the catalog read-only via db_to_json):
list_duplicates.py --db "${DB}" --output duplicates.txt
head -n 20 duplicates.txt

# Zero-size files: one absolute path per line. PREVIEW first, then the
# interactive deletion line below is commented out on purpose:
list_duplicates.py --db "${DB}" --zero-size --output zero_size.txt
wc -l zero_size.txt
head zero_size.txt
# xargs -d '\n' -r -a zero_size.txt rm -i --
