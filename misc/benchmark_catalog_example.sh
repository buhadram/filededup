#!/usr/bin/env bash
# Example: quick benchmark smoke run (small synthetic catalog).
# Never touches a production catalog; artifacts go to the work dir and
# are deleted afterwards (omit --keep to also keep them).
set -euo pipefail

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
