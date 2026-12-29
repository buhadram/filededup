# File Deduplication on Synology DS923+ with Docker

This guide deploys the existing CLI tools through Synology **Container Manager**. The tools have no web interface and require no inbound ports. All deployment-specific files are kept in `deployment/`.

## 1. Requirements

- Synology DS923+ or another AMD64 Synology model with Container Manager
- DSM 7 and Container Manager with Project support
- `docker compose` CLI support for SSH/Task Scheduler operation; Synology added it in Container Manager 24.0.2-1543
- A dedicated, non-administrator DSM account, referred to here as `filededup`
- Local Btrfs/ext4 storage for the active LMDB catalog
- Adequate free space for the catalog, image, backups, reports, and logs

Start with one worker and the supplied 2 GiB memory limit on a base 4 GB DS923+. Increase resources only after measuring the workload and DSM responsiveness.

## 2. Deployment files and storage

```text
deployment/
├── Dockerfile
├── Dockerfile.dockerignore
├── .gitignore
├── compose.synology.yaml
├── synology.env.example
├── filededup-entrypoint.sh
├── backup_catalog.sh
├── container_smoke.sh
└── Synology_DS923Plus_Docker.md
```

Create these NAS locations, preferably through Control Panel and File Station:

| Host path | Container path | Purpose |
| --- | --- | --- |
| `/volume1/docker/filededup/` | Not mounted | Source checkout and deployment workspace |
| `/volume1/docker/filededup/deployment/` | Not mounted | Dockerfile, Compose file, `.env`, ignore rules, helper scripts, and deployment documentation |
| `/volume1/filededup/state/` | `/state/` | Active LMDB catalog |
| `/volume1/filededup/config/` | `/config/` | Reviewed configuration |
| `/volume1/filededup/logs/` | `/logs/` | Application logs |
| `/volume1/filededup/reports/` | `/reports/` | Reports and renamer suggestions |
| `/volume1/filededup/backups/` | `/backups/` | Native LMDB backups and JSON exports |
| `/volume1/media/` | `/volume1/media/` | Example media share |

Grant the dedicated account read access to media and read/write access to `/volume1/filededup`. Grant media write access only when an organizer or renamer mutation has been approved. Use additional explicit mounts for additional media shares; do not mount all of `/volume1`.

**Path stability matters:** mount media at the same absolute path in the container as on the NAS. An existing catalog stores absolute paths. Do not change `/volume1/media` to `/media` unless you intentionally create and validate a new catalog.

## 3. Configure the deployment

From the repository root:

```bash
cp deployment/synology.env.example deployment/.env
chmod 600 deployment/.env
```

Edit `deployment/.env`:

- Set `FILEDEDUP_VERSION` to an immutable release or commit-derived image tag.
- Set `PUID` and `PGID` from `id filededup` on the NAS.
- Set `TZ`, `APP_DIR`, and `MEDIA_DIR` for the NAS.
- Keep the conservative `CPUS=2.0` and `MEM_LIMIT=2g` until NAS benchmarks justify changes.

Validate the rendered Compose configuration:

```bash
docker compose \
  --env-file deployment/.env \
  -f deployment/compose.synology.yaml \
  config --quiet
```

## 4. Build and verify the image

The pinned base image and the application image target `linux/amd64`. The repository root is the build context, while all deployment files remain under `deployment/`.

```bash
docker build \
  --platform linux/amd64 \
  --build-arg BUILD_JOBS=2 \
  -f deployment/Dockerfile \
  -t filededup:0.1.0 .
```

Run the automated smoke test before exporting or deploying the image:

```bash
deployment/container_smoke.sh filededup:0.1.0
```

The smoke test checks dependencies, missing shared libraries, the absence of compilers/source in the final image, the complete read-only workflow, native backup/export/restore checks, media write protection, and cross-container locking.

### Option A — Build on a workstation and import (recommended)

```bash
docker save filededup:0.1.0 | gzip > deployment/filededup_0.1.0_amd64.tar.gz
sha256sum deployment/filededup_0.1.0_amd64.tar.gz \
  > deployment/filededup_0.1.0_amd64.tar.gz.sha256
```

Copy the archive and checksum to the NAS, verify the checksum, then import through Container Manager or SSH:

```bash
sudo docker load -i /volume1/docker/filededup/deployment/filededup_0.1.0_amd64.tar.gz
```

### Option B — Build on the NAS

1. Copy the clean source tree, including `deployment/`, to `/volume1/docker/filededup/`.
2. Open **Container Manager → Project → Create**.
3. Name the project `filededup` and select `deployment/compose.synology.yaml`.
4. Choose **Action → Build** and inspect the build log.

Do not use **Clean** or **Delete** as an update shortcut. Keep the persistent catalog outside the Container Manager project and back it up before maintenance.

## 5. Prepare configuration and catalog

Copy the reviewed configuration files into the persistent configuration directory:

```bash
cp config/settings.json /volume1/filededup/config/settings.json
cp config/scoring_rules.json /volume1/filededup/config/scoring_rules.json
cp config/file_types.json /volume1/filededup/config/file_types.json
```

Edit `/volume1/filededup/config/settings.json` so scanner roots use `/volume1/media`, `threads` starts at `1`, and application/backup directories are excluded. Keep symlink following disabled unless required.

Run commands from `/volume1/docker/filededup` (the source/deploy workspace). Initialize and verify the catalog:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup catalog init --db /state/filededup.lmdb

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup catalog check --db /state/filededup.lmdb
```

## 6. Run the read-only workflow

The `cli` service mounts media read-only. Each invocation creates a fresh one-shot container and leaves the catalog in `/state`.

```bash
# 1. Scan
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup /volume1/media --db /state/filededup.lmdb \
  --config /config/settings.json --threads 1

# 2. Extract metadata and mandatory SHA-256 hashes
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  metadata_extractor --db /state/filededup.lmdb --threads 1 --batch-size 200

# 3. Detect duplicates
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  duplicate_detector --db /state/filededup.lmdb --threads 1

# 4. Evaluate recommendations
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  duplicate_evaluator --db /state/filededup.lmdb \
  --config /config/scoring_rules.json

# 5. Inspect results
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  reporter --db /state/filededup.lmdb

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  display_metadata.py --db /state/filededup.lmdb --limit 50
```

Do not add `--store-raw-metadata` routinely unless raw provenance is required and its storage cost has been measured.

## 7. Back up the catalog

Use the installed backup utility rather than copying an active `data.mdb` through File Station:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup-backup-catalog \
  --db /state/filededup.lmdb \
  --backup-root /backups \
  --keep 14 \
  --min-free-mb 2048 \
  --export-json
```

The utility uses `mdb_copy -c`, initializes the snapshot lock file, runs `catalog check`, optionally exports `file_catalog.json`, writes `SHA256SUMS`, and atomically publishes a UTC-timestamped directory. It never overwrites an existing backup.

Retention and disk protection are built in:

- `--keep N` (default `14`) retains the `N` newest `filededup-<timestamp>` snapshot directories and prunes older ones, but only after the new snapshot has been published. `--keep 0` disables pruning. Only directories that match the exact snapshot naming are ever removed; everything else under `/backups` is left untouched, and the snapshot published by the current run is never pruned.
- `--min-free-mb M` (default `2048`) is a preflight guard: the run refuses to start unless the backup filesystem has at least `max(M, 2 × the catalog's current on-disk size)` MiB free. A `--export-json` run needs additional space for `file_catalog.json`; raise the threshold when exporting large catalogs.
- If `/volume1/filededup/backups/` is already too full for a new snapshot, reclaim space first with a prune-only run:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup-backup-catalog --backup-root /backups --prune-only --keep 7
```

Verify a particular backup:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup catalog check --db /backups/filededup-YYYYMMDDTHHMMSSZ

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  sh -c 'cd "$1" && sha256sum -c SHA256SUMS' sh /backups/filededup-YYYYMMDDTHHMMSSZ
```

Back up media independently. A catalog backup does not restore moved, renamed, or lost media. Restore into a new directory and run `catalog check` before replacing an active catalog.

### Hyper Backup of snapshots and configuration

Hyper Backup complements the native snapshots: it versions and copies the *published* snapshot directories and the reviewed configuration to another location. It is not a substitute for `filededup-backup-catalog`, because a live `data.mdb` copied file-by-file is not a consistent LMDB backup.

1. **Scope the task.** In DSM, open **Hyper Backup → Create → Data backup task**, choose a destination (a local shared folder, an external drive, a remote NAS, or a cloud provider), and select the shared folder that contains `/volume1/filededup`. Everything under it — `backups/` (native snapshots and JSON exports), `config/`, `logs/`, and `reports/` — is included. `/volume1/filededup` must be a shared folder to be selectable; if it is a plain directory, create a dedicated shared folder for it in Control Panel or back up a parent shared folder that contains it. Optionally add the `docker` shared folder to also version the deployment workspace (`/volume1/docker/filededup`, including `deployment/.env`).
2. **Never restore the catalog from `state/`.** The `state/` directory is the *active* LMDB environment; a Hyper Backup copy of it is at best a crash-consistent file copy. Catalog restores always start from a `backups/filededup-<timestamp>/` snapshot created by the native backup utility.
3. **Schedule after the native snapshot.** Configure the Hyper Backup schedule so every run starts after the scheduled `filededup-backup-catalog` task finishes (for example, the native backup at 02:00 and Hyper Backup at 04:00). A Hyper Backup run that overlaps or precedes the native job must not be assumed to contain the newest snapshot. Keep the version retention consistent with the on-NAS policy: at least as many Hyper Backup versions as `--keep` on-NAS snapshots.
4. **Enable transfer encryption** for remote destinations and **notifications** for task failures.
5. **Restore drill.** Periodically restore a snapshot directory to a staging location, verify `SHA256SUMS` and run `catalog check` on the restored copy, then follow the restore guidance above. Do the full drill — catalog integrity, representative file lookups, and a read-only report — before depending on Hyper Backup in an emergency.

## 8. Organizer and renamer safety gate

Dry-run operations still write plans to the catalog, but the `cli` service prevents media changes. Write renamer suggestions to the writable reports mount:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  file_organizer --db /state/filededup.lmdb \
  --review-root /volume1/media/File_Review --dry-run

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  file_renamer --db /state/filededup.lmdb \
  --suggestions /reports/rename_suggestions.json --dry-run
```

Review the proposed operations, make a verified backup, and only then use the `mutate` profile without `--dry-run`:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml \
  --profile mutation run --rm mutate \
  file_organizer --db /state/filededup.lmdb \
  --review-root /volume1/media/File_Review
```

Omitting `--dry-run` can change media files. Never use `mutate` for routine scan/report schedules.

## 9. Schedule and monitor

Use DSM Task Scheduler for separate scan/metadata, detection/evaluation, and backup tasks:

- Run from `/volume1/docker/filededup` with the same `deployment/.env` and Compose file.
- Schedule stages sequentially with enough separation.
- The image entrypoint holds `/state/.filededup-operation.lock` for every container using a writable `/state`; an overlapping job waits rather than accessing the catalog concurrently.
- Schedule any Hyper Backup task (see §7) to start only after the native backup task completes, never before or during it.
- Do not schedule organizer/renamer mutations automatically during initial deployment.
- Capture output in `/logs` and alert on nonzero exits, integrity failures, extraction errors, low disk space, and OOM kills.
- Observe Container Manager statistics and DSM Resource Monitor during initial runs.

## 10. Upgrade and rollback

1. Disable schedules and wait for active jobs to finish.
2. Create and verify a catalog backup.
3. Build/import a new immutable image tag.
4. Run `deployment/container_smoke.sh <new-image>` on a compatible Docker host.
5. Update only `FILEDEDUP_VERSION` in `deployment/.env`.
6. Run `catalog check` and a representative read-only workflow on the NAS before resuming schedules.
7. Keep the previous image and pre-upgrade catalog snapshot until compatibility is confirmed. Rollback must account for catalog schema changes.

## 11. Benchmark on the DS923+

After the fixture workflow passes, run a conservative NAS benchmark. This writes only to the reports mount and does not use the active `/state/filededup.lmdb` catalog:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  benchmark_catalog \
  --sizes 10000,100000 \
  --work-dir /reports/benchmark-work \
  --lookups 5000 \
  --json-max-rows 10000 \
  --detector-max-rows 10000 \
  --heap-iterations 3 \
  --output /reports/synology_ds923plus_benchmark_report.json \
  --markdown /reports/synology_ds923plus_benchmark_report.md
```

The reports appear under `/volume1/filededup/reports/` on the NAS. Record DSM, Container Manager, installed RAM, image digest, RAID/SHR layout, filesystem, catalog/media device placement, and concurrent NAS activity alongside the results. Keep the JSON baseline capped to avoid DOM-driven memory pressure. Attempt the optional 1M-row LMDB benchmark only with explicit time, disk, and memory headroom.

## 12. Troubleshooting

- **Permission denied:** confirm numeric `PUID`/`PGID`, shared-folder ACLs, and write access to `/state`, `/backups`, `/logs`, and `/reports`.
- **Missing catalog:** initialize it explicitly with `catalog init`; normal tool opens do not create one.
- **Files appear new after moving to Docker:** check that media absolute paths match those stored in the catalog.
- **Renamer cannot write suggestions:** pass `--suggestions /reports/rename_suggestions.json`; `/work` and the root filesystem are read-only.
- **A job appears to wait:** another container may hold `/state/.filededup-operation.lock`. Inspect active tasks before stopping anything.
- **OOM or DSM pressure:** keep one worker, lower the batch size, reduce memory-heavy JSON use, and review container/DSM resource statistics before increasing limits.
- **Backup fails:** confirm `/backups` is writable and that no same-second destination already exists. An `insufficient free space` failure is the preflight guard: reclaim space with `--prune-only` or lower `--min-free-mb` only after verifying real headroom. A `retention could not remove` failure means the new snapshot was published but an old one could not be deleted; fix permissions on the old snapshot directory and rerun. The utility leaves the source catalog unchanged.

## 13. References

- [Deployment plan](../plan/Docker_Synology_DS923Plus_Deployment_Plan.md)
- [Synology DS923+ specifications](https://global.download.synology.com/download/Document/Hardware/ProductSpec/DiskStation/23-year/DS923%2B/enu/Product_Spec_DS923%2B_enu.pdf)
- [Synology Container Manager Projects](https://kb.synology.com/en-us/DSM/help/ContainerManager/docker_project?version=7)
