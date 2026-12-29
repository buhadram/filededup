#!/bin/sh
set -eu

usage() {
  cat >&2 <<'EOF'
Usage: filededup-backup-catalog [OPTIONS]

Create a consistent native LMDB snapshot, verify it, and atomically publish a
timestamped backup directory. Defaults: /state/filededup.lmdb and /backups.

Options:
  --db PATH           Active catalog directory (default: /state/filededup.lmdb).
  --backup-root PATH  Backup destination directory (default: /backups).
  --export-json       Also write file_catalog.json into the snapshot.
  --keep N            Retention: keep the N newest filededup-<timestamp>
                      snapshot directories and prune older ones after the new
                      snapshot is published. 0 disables pruning. Default: 14.
  --min-free-mb M     Free-space guard: refuse to start unless the backup
                      filesystem has at least max(M, twice the catalog's
                      current on-disk size) MiB free. Default: 2048.
  --prune-only        Apply retention to existing snapshots and exit without
                      creating a new backup.
  -h, --help          Show this help.
EOF
}

fail() {
  printf 'Backup failed: %s\n' "$*" >&2
  exit 1
}

# Retention: keep the $keep newest published snapshots under $backup_root and
# remove older ones. Only directories named exactly like a published snapshot
# (filededup-<UTC timestamp>) are ever considered, so everything else in the
# backup root, and the snapshot published by this run, are never removed.
prune_backups() {
  [ "$keep" -gt 0 ] || return 0
  # POSIX glob expansion is sorted, so the oldest timestamps come first.
  set -- "$backup_root"/filededup-[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]T[0-9][0-9][0-9][0-9][0-9][0-9]Z
  total=0
  for candidate in "$@"; do
    [ -d "$candidate" ] && total=$((total + 1))
  done
  to_remove=$((total - keep))
  if [ "$to_remove" -le 0 ]; then
    printf 'Retention: %d snapshot(s), none pruned.\n' "$total"
    return 0
  fi
  removed=0
  while [ "$#" -gt 0 ] && [ "$removed" -lt "$to_remove" ]; do
    candidate=$1
    shift
    [ -d "$candidate" ] || continue
    [ "$candidate" != "${destination:-}" ] || continue
    rm -rf -- "$candidate" || fail "retention could not remove: $candidate"
    printf 'Pruned old backup: %s\n' "$candidate"
    removed=$((removed + 1))
  done
  printf 'Retention: pruned %d, retained %d of %d snapshot(s).\n' \
    "$removed" "$((total - removed))" "$total"
}

db=/state/filededup.lmdb
backup_root=/backups
export_json=0
keep=14
min_free_mb=2048
prune_only=0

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
    --keep)
      [ "$#" -ge 2 ] || fail "--keep requires a count"
      keep=$2
      shift 2
      ;;
    --min-free-mb)
      [ "$#" -ge 2 ] || fail "--min-free-mb requires a size in MiB"
      min_free_mb=$2
      shift 2
      ;;
    --prune-only)
      prune_only=1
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
case $keep in
  ''|*[!0-9]*) fail "--keep must be a non-negative integer" ;;
esac
case $min_free_mb in
  ''|*[!0-9]*) fail "--min-free-mb must be a positive integer" ;;
esac
[ "$min_free_mb" -ge 1 ] || fail "--min-free-mb must be a positive integer"
[ "$min_free_mb" -le 2147483647 ] || fail "--min-free-mb is unreasonably large"

[ -d "$backup_root" ] || fail "backup root does not exist: $backup_root"
[ -w "$backup_root" ] || fail "backup root is not writable: $backup_root"

if [ "$prune_only" -eq 1 ]; then
  if [ "$keep" -eq 0 ]; then
    printf 'Pruning disabled (--keep 0); nothing to do.\n'
  else
    prune_backups
  fi
  exit 0
fi

[ -f "$db/data.mdb" ] || fail "catalog does not exist: $db"

for command in mdb_copy filededup sha256sum; do
  command -v "$command" >/dev/null 2>&1 || fail "missing command: $command"
done
if [ "$export_json" -eq 1 ]; then
  command -v db_to_json >/dev/null 2>&1 || fail "missing command: db_to_json"
fi

# Free-space guard. The compacted snapshot needs roughly the catalog's current
# on-disk size, and a JSON export needs more; refuse to start unless the backup
# filesystem has the larger of --min-free-mb and twice that size available.
catalog_kib=$(du -sk -- "$db/data.mdb" | { read -r blocks _path; echo "${blocks:-}"; })
case $catalog_kib in
  ''|*[!0-9]*) fail "could not measure catalog size: $db/data.mdb" ;;
esac
catalog_mib=$(( (catalog_kib + 1023) / 1024 ))
df_summary=$(df -Pk -- "$backup_root" | {
  read -r _filesystem _blocks _used _available _capacity _mountpoint
  read -r _filesystem _blocks _used _available _capacity _mountpoint
  printf '%s %s\n' "${_available:-}" "${_capacity:-}"
})
available_kib=${df_summary%% *}
case ${df_summary#* } in
  [0-9]*%) ;;
  *) fail "could not read free space for: $backup_root" ;;
esac
case $available_kib in
  ''|*[!0-9]*) fail "could not read free space for: $backup_root" ;;
esac
available_mib=$((available_kib / 1024))
required_mib=$((2 * catalog_mib))
if [ "$min_free_mb" -gt "$required_mib" ]; then
  required_mib=$min_free_mb
fi
if [ "$available_mib" -lt "$required_mib" ]; then
  fail "insufficient free space on $backup_root: ${available_mib} MiB available, ${required_mib} MiB required (catalog is ${catalog_mib} MiB, --min-free-mb is ${min_free_mb})"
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
prune_backups
