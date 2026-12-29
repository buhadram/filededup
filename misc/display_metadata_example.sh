#!/usr/bin/env bash
# Example: display catalog metadata as a table.
# Read-only; requires python3-lmdb (or use --storage json).
set -euo pipefail

DB="${DB:-filededup.lmdb}"

# First page of the catalog table:
display_metadata.py --db "${DB}" --limit 20

# Page through results, and look up one file by path or by content hash:
display_metadata.py --db "${DB}" --offset 20 --limit 20
display_metadata.py --db "${DB}" --path "/mnt/photos/IMG_1234.JPG"
# display_metadata.py --db "${DB}" --sha256 <64-hex-character-digest>

# JSON-mode equivalent (metadata manifest from metadata_extractor):
#   display_metadata.py --storage json --input file_metadata.json --limit 20
