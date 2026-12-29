#!/bin/sh
set -eu

usage() {
  echo "Usage: $0 [image]" >&2
}

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
  usage
  exit 0
fi
if [ "$#" -gt 1 ]; then
  usage
  exit 2
fi

image=${1:-filededup:local-test}
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(dirname "$script_dir")
cd "$repo_root"

command -v docker >/dev/null 2>&1 || {
  echo 'docker is required' >&2
  exit 1
}
command -v python3 >/dev/null 2>&1 || {
  echo 'python3 is required on the host' >&2
  exit 1
}

[ "$(docker image inspect "$image" --format '{{.Os}}/{{.Architecture}}')" = linux/amd64 ] || {
  echo "Image is not linux/amd64: $image" >&2
  exit 1
}
[ "$(docker image inspect "$image" --format '{{.Config.User}}')" = 65532:65532 ] || {
  echo "Image does not default to the expected non-root user: $image" >&2
  exit 1
}

# The production stage must not contain the compiler, CMake, or source tree.
docker run --rm --entrypoint sh "$image" -c '
  set -eu
  test ! -d /src
  ! command -v c++
  ! command -v g++
  ! command -v cmake
  for tool in filededup metadata_extractor duplicate_detector duplicate_evaluator file_organizer file_renamer reporter json_to_db db_to_json benchmark_catalog; do
    if ldd "/usr/local/bin/$tool" 2>/dev/null | grep -q "not found"; then
      echo "Missing library for $tool" >&2
      exit 1
    fi
  done
'

for tool in \
  filededup metadata_extractor duplicate_detector duplicate_evaluator \
  file_organizer file_renamer reporter json_to_db db_to_json \
  benchmark_catalog display_metadata.py list_duplicates.py progress_server.py; do
  docker run --rm "$image" "$tool" --help >/dev/null
done

docker run --rm --entrypoint sh "$image" -c '
  set -eu
  exiftool -ver
  ffmpeg -version >/dev/null
  ffprobe -version >/dev/null
  mdb_stat -V
  python3 -c "import lmdb; from PIL import Image; import tabulate"
'

test_dir=$(mktemp -d "${TMPDIR:-/tmp}/filededup-container-smoke.XXXXXX")
first_pid=
cleanup() {
  if [ -n "$first_pid" ]; then
    wait "$first_pid" 2>/dev/null || true
  fi
  rm -rf -- "$test_dir"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

mkdir -p \
  "$test_dir/media" \
  "$test_dir/state" \
  "$test_dir/config" \
  "$test_dir/logs" \
  "$test_dir/reports" \
  "$test_dir/backups"
cp config/settings.json config/scoring_rules.json config/file_types.json "$test_dir/config/"
printf 'duplicate payload\n' > "$test_dir/media/a.txt"
cp "$test_dir/media/a.txt" "$test_dir/media/b.txt"
printf 'unique payload\n' > "$test_dir/media/c.txt"

run_tool() {
  docker run --rm --init \
    --user "$(id -u):$(id -g)" \
    --read-only --network none --cap-drop ALL \
    --security-opt no-new-privileges:true \
    --tmpfs /tmp:rw,noexec,nosuid,size=256m \
    -v "$test_dir/state:/state:rw" \
    -v "$test_dir/config:/config:ro" \
    -v "$test_dir/logs:/logs:rw" \
    -v "$test_dir/reports:/reports:rw" \
    -v "$test_dir/backups:/backups:rw" \
    -v "$test_dir/media:$test_dir/media:ro" \
    "$image" "$@"
}

run_tool filededup catalog init --db /state/filededup.lmdb
run_tool filededup "$test_dir/media" --db /state/filededup.lmdb \
  --config /config/settings.json --threads 1
run_tool metadata_extractor --db /state/filededup.lmdb --threads 1 --batch-size 2
run_tool duplicate_detector --db /state/filededup.lmdb --threads 1
run_tool duplicate_evaluator --db /state/filededup.lmdb --config /config/scoring_rules.json
run_tool filededup catalog check --db /state/filededup.lmdb
run_tool reporter --db /state/filededup.lmdb
run_tool file_organizer --db /state/filededup.lmdb \
  --review-root "$test_dir/media/File_Review" --dry-run
run_tool file_renamer --db /state/filededup.lmdb \
  --suggestions /reports/rename_suggestions.json --dry-run

run_tool filededup-backup-catalog --db /state/filededup.lmdb \
  --backup-root /backups --export-json
backup=$(find "$test_dir/backups" -mindepth 1 -maxdepth 1 -type d -name 'filededup-*' -print)
[ -n "$backup" ]
[ -f "$backup/data.mdb" ]
[ -f "$backup/lock.mdb" ]
[ -f "$backup/file_catalog.json" ]
run_tool filededup catalog check --db "/backups/$(basename "$backup")"
(
  cd "$backup"
  sha256sum -c SHA256SUMS
)
python3 - "$backup/file_catalog.json" <<'PY'
import json
import sys
with open(sys.argv[1]) as stream:
    catalog = json.load(stream)
assert catalog['counts']['files'] == 3, catalog['counts']
assert catalog['counts']['metadata'] == 3, catalog['counts']
assert catalog['counts']['duplicate_groups'] == 1, catalog['counts']
PY

# Retention and the free-space guard. Sleep so the second snapshot gets a
# distinct UTC timestamp from the first.
first_name=$(basename "$backup")
sleep 1
run_tool filededup-backup-catalog --db /state/filededup.lmdb \
  --backup-root /backups --keep 1
retained_count=$(find "$test_dir/backups" -mindepth 1 -maxdepth 1 -type d -name 'filededup-*' | wc -l)
[ "$retained_count" -eq 1 ]
retained=$(find "$test_dir/backups" -mindepth 1 -maxdepth 1 -type d -name 'filededup-*' -print)
[ "$(basename "$retained")" != "$first_name" ]
[ -f "$retained/data.mdb" ]
run_tool filededup catalog check --db "/backups/$(basename "$retained")"
if run_tool filededup-backup-catalog --db /state/filededup.lmdb \
  --backup-root /backups --min-free-mb 99999999 >/dev/null 2>&1; then
  echo 'Free-space guard did not refuse an impossible threshold' >&2
  exit 1
fi

if run_tool sh -c 'touch "$1/unexpected-write"' sh "$test_dir/media" >/dev/null 2>&1; then
  echo 'Read-only media mount unexpectedly allowed a write' >&2
  exit 1
fi
[ ! -e "$test_dir/media/unexpected-write" ]

run_tool sh -c 'date +%s%N > /state/first-start; sleep 2; date +%s%N > /state/first-end' &
first_pid=$!
for _ in $(seq 1 50); do
  [ -f "$test_dir/state/first-start" ] && break
  sleep 0.1
done
[ -f "$test_dir/state/first-start" ]
run_tool sh -c 'date +%s%N > /state/second-start'
wait "$first_pid"
first_pid=
python3 - "$test_dir/state" <<'PY'
from pathlib import Path
import sys
state = Path(sys.argv[1])
first_end = int((state / 'first-end').read_text())
second_start = int((state / 'second-start').read_text())
assert second_start >= first_end, (first_end, second_start)
PY

printf 'Container smoke checks passed: %s\n' "$image"
