#!/bin/sh
set -eu

usage() {
  cat >&2 <<'EOF'
Usage: filededup-backup-catalog [--db PATH] [--backup-root PATH] [--export-json]

Create a consistent native LMDB snapshot, verify it, and atomically publish a
timestamped backup directory. Defaults: /state/filededup.lmdb and /backups.
EOF
}

fail() {
  printf 'Backup failed: %s\n' "$*" >&2
  exit 1
}

db=/state/filededup.lmdb
backup_root=/backups
export_json=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --db)
      [ "$#" -ge 2 ] || fail "--db requires a path"
      db=$2
      shift 2
      ;;
    --backup-root)
      [ "$#" -ge 2 ] || fail "--backup-root requires a path"
      backup_root=$2
      shift 2
      ;;
    --export-json)
      export_json=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      fail "unknown argument: $1"
      ;;
  esac
done

case "$db" in
  /*) ;;
  *) fail "--db must be an absolute path" ;;
esac
case "$backup_root" in
  /*) ;;
  *) fail "--backup-root must be an absolute path" ;;
esac

[ -f "$db/data.mdb" ] || fail "catalog does not exist: $db"
[ -d "$backup_root" ] || fail "backup root does not exist: $backup_root"
[ -w "$backup_root" ] || fail "backup root is not writable: $backup_root"

for command in mdb_copy filededup sha256sum; do
  command -v "$command" >/dev/null 2>&1 || fail "missing command: $command"
done
if [ "$export_json" -eq 1 ]; then
  command -v db_to_json >/dev/null 2>&1 || fail "missing command: db_to_json"
fi

timestamp=$(date -u +%Y%m%dT%H%M%SZ)
destination=$backup_root/filededup-$timestamp
staging=$backup_root/.filededup-$timestamp-$$
[ ! -e "$destination" ] || fail "backup already exists: $destination"
[ ! -e "$staging" ] || fail "staging path already exists: $staging"

umask 027
mkdir -m 0750 "$staging"

cleanup() {
  rm -f -- \
    "$staging/data.mdb" \
    "$staging/lock.mdb" \
    "$staging/file_catalog.json" \
    "$staging/SHA256SUMS"
  rmdir -- "$staging" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# mdb_copy -c compacts while reading a consistent LMDB snapshot. The destination
# directory must already exist and must not contain a data.mdb.
mdb_copy -c "$db" "$staging"
filededup catalog init --db "$staging"
filededup catalog check --db "$staging"

if [ "$export_json" -eq 1 ]; then
  db_to_json --db "$staging" --output "$staging/file_catalog.json"
fi

(
  cd "$staging"
  if [ "$export_json" -eq 1 ]; then
    sha256sum data.mdb file_catalog.json > SHA256SUMS
  else
    sha256sum data.mdb > SHA256SUMS
  fi
)

# Never overwrite an existing backup. -T treats the destination as the exact
# directory path rather than moving staging inside an existing directory.
mv -T -- "$staging" "$destination"
trap - EXIT HUP INT TERM
printf 'Backup created: %s\n' "$destination"
