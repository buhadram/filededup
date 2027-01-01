# Docker Installation and Operations Plan — Synology DS923+

- **Status:** Repository implementation complete; Synology NAS rollout and hardware validation pending
- **Created:** 2026-12-24
- **Target:** Synology DiskStation DS923+, DSM 7 with Container Manager
- **Scope:** Package, install, operate, schedule, back up, upgrade, and validate the existing `filededup` CLI tools in Docker on a Synology NAS
- **Related documents:** [Main development plan](Intelligent_File_Deduplication_Development_Plan.md), [README](../README.md), [M4 benchmark report](../reports/m4_benchmark_report.md)

> Repository deployment artifacts are implemented under `deployment/`, and the AMD64 image and Compose workflow have passed local container smoke tests. Physical NAS installation, production rollout, scheduling, and DS923+ performance validation remain device-side steps.

## 1. Objective and assumptions

Create a reproducible, non-root, AMD64 Docker deployment for all current tools:

- `filededup`
- `metadata_extractor`
- `duplicate_detector`
- `duplicate_evaluator`
- `file_organizer`
- `file_renamer`
- `reporter`
- `json_to_db`
- `db_to_json`
- `benchmark_catalog`
- `display_metadata.py`
- `list_duplicates.py` (installed in the image; not invoked by the Compose services)
- `progress_server.py` (installed in the image; its web dashboard is not used by Compose — services run with networking disabled)

Assumptions:

1. NAS Model: Synology NAS 923+
2. Platform: Docker, provided by Synology **Container Manager**.
3. The media shares and the active LMDB catalog reside on local NAS storage, not on an SMB/NFS-mounted directory or a cloud-sync-only folder.
4. The initial production catalog is new. Migrating an existing catalog requires special handling of stored absolute paths as described in §3.3.
5. Normal scans and reports are read-only with respect to media. Organizer and renamer execution is a separate, explicitly authorized write-enabled workflow.
6. No web interface is used by the Compose services, and no inbound network port, host networking, or privileged container is required (services run with `network_mode: none`).

## 2. DS923+ platform constraints

The DS923+ has an AMD Ryzen R1600, two physical cores/four threads, 64-bit x86 architecture, and 4 GB ECC memory in the base configuration. Therefore:

- Build and run **`linux/amd64`** images; do not publish an ARM-only image.
- Start with `--threads 1`; increase to `2` only after observing memory, latency, and DSM responsiveness.
- Prefer building the image on a Linux workstation and importing it into Container Manager. Building directly on the NAS is a supported alternative but consumes more temporary CPU, memory, and disk.
- Leave adequate memory for DSM and other packages. Begin with a 2 GiB container memory limit on a 4 GB NAS and tune from measurements rather than using the desktop benchmark results as NAS guarantees.
- Keep raw ExifTool/ffprobe metadata disabled unless its additional disk and memory cost is justified.
- Treat the existing M4 ext4 desktop results as a baseline only. Publish separate DS923+ measurements before defining NAS capacity expectations.

## 3. Target architecture

### 3.1 Container model

Use one multi-purpose CLI image and two Compose service definitions:

| Service | Media access | Intended use |
| --- | --- | --- |
| `cli` | Read-only | Catalog initialization/checks, scanning, metadata extraction, duplicate detection/evaluation, reporting, import/export, benchmarks |
| `mutate` | Read/write | Organizer and renamer only, after dry-run review and backup; enabled through a separate Compose profile |

Operational rules:

- Use one-shot containers through `docker compose run --rm`; do not run an unnecessary always-on shell or daemon.
- Do not expose ports or enable a Web Station portal.
- Run as a dedicated unprivileged DSM user using `PUID`/`PGID`.
- Drop Linux capabilities, enable `no-new-privileges`, and use a read-only container root filesystem with writable mounts only for `/state`, `/logs`, `/reports`, `/backups`, and `/tmp`.
- Limit Docker logs with rotation and limit container CPU, memory, and process count.
- Serialize scheduled workflows. LMDB supports coordinated access, but concurrent detector, organizer, renamer, or scanner jobs can still cause avoidable writer contention and filesystem races.

### 3.2 Host and container storage layout

Keep persistent application data outside the disposable Container Manager project directory.

| NAS host path | Container path | Access | Purpose |
| --- | --- | --- | --- |
| `/volume1/docker/filededup/` | Not mounted | Host only | Clean source checkout/build context; disposable deployment workspace |
| `/volume1/docker/filededup/deployment/` | Not mounted | Host only | Dockerfile, Compose file, `.env`, ignore rules, helper scripts, and deployment documentation |
| `/volume1/filededup/state/` | `/state/` | Read/write | Active LMDB catalog and operation state |
| `/volume1/filededup/config/` | `/config/` | Read-only | Reviewed scanner, scoring, and file-type configuration |
| `/volume1/filededup/logs/` | `/logs/` | Read/write | Application logs |
| `/volume1/filededup/reports/` | `/reports/` | Read/write | Reports and small verification artifacts |
| `/volume1/filededup/backups/` | `/backups/` | Read/write | Consistent LMDB snapshots and interchange exports |
| `/volume1/media/` | `/volume1/media/` | `cli`: read-only; `mutate`: read/write | Example media shared folder |

The shipped Compose file mounts a single media share (`${MEDIA_DIR}`). Additional media shares require editing the Compose file or supplying an override — no additional-share example is provided. Do not mount all of `/volume1` merely to avoid declaring the required shares.

Where possible, place `/state` on a local SSD/NVMe-backed volume for better LMDB latency. HDD-backed Btrfs/ext4 storage remains valid. Never place the active LMDB environment on SMB, NFS, or an eventually synchronized cloud folder.

### 3.3 Preserve absolute paths

Catalog records and filesystem operations use absolute media paths. Changing `/volume1/media` on the host to `/media` in the container can make an existing catalog appear to contain a different file set and can invalidate organizer/renamer paths.

- For this deployment, mount each media share at the **same absolute path** in the container as on the NAS.
- Use those same paths in scanner roots, reports, review roots, and scheduled commands.
- For an existing catalog created with different paths, either reproduce its original path mapping or create and validate a new catalog. Do not assume that a bind mount automatically migrates stored paths.
- Keep organizer sources and review destinations on the same mounted NAS filesystem unless cross-filesystem behavior has been explicitly tested.

## 4. Required repository additions

All Docker deployment artifacts must be isolated in a repository-root **`deployment/`** subdirectory. Do not add a Dockerfile, Compose file, Docker ignore file, deployment `.env`, helper script, or deployment guide to the core repository root, `core/`, `tools/`, or `config/`.

Implemented layout:

```text
deployment/
├── Dockerfile
├── Dockerfile.dockerignore
├── compose.synology.yaml
├── synology.env.example
├── .gitignore                    # Ignore .env and generated local artifacts
├── filededup-entrypoint.sh       # Serialize jobs through a shared catalog lock
├── backup_catalog.sh
├── container_smoke.sh
└── Synology_DS923Plus_Docker.md
```

The Docker **build context** remains the repository root so the Dockerfile can read the source tree, but the deployment files themselves remain under `deployment/`. Use BuildKit's Dockerfile-specific `deployment/Dockerfile.dockerignore`; this avoids creating a root `.dockerignore`.

### 4.1 Create `deployment/Dockerfile`

- [x] Create **`deployment/Dockerfile`** with separate build and runtime stages.
- [x] Install the C++20 compiler, CMake, pkg-config, `liblmdb-dev`, `nlohmann-json3-dev`, `libssl-dev`, and CA certificates only in the build stage.
- [x] Run the normal host test suite in CI and configure the production image with `BUILD_TESTING=OFF`.
- [x] Install through CMake into `/usr/local` so binaries, default configuration, schemas, and the installed Python helpers (`display_metadata.py`, `list_duplicates.py`, `progress_server.py`) follow the existing installation contract.
- [x] Include LMDB/OpenSSL runtime libraries, `lmdb-utils`, ExifTool, FFmpeg/ffprobe, Python 3 with `python3-lmdb`, `python3-pil` (Pillow), `python3-tabulate`, `util-linux` (provides `flock`), timezone data, and CA certificates in the runtime stage.
- [x] Remove compilers, package caches, test-only dependencies, and source from the final image. Default to a numeric non-root user even when run outside Compose.
- [x] Review health-check needs; no `HEALTHCHECK` is installed because the deployment is CLI-only.

Implemented artifact: [deployment/Dockerfile](../deployment/Dockerfile). The base image is pinned to a reviewed AMD64 Debian bookworm-slim manifest. Overridable `DEBIAN_BASE`/`BUILD_JOBS` build args, a `--strip` install step, build-time `--help` self-checks, `WORKDIR /work`, `USER 65532:65532`, and a default `CMD ["filededup", "--help"]` are part of the implemented image. An isolated `/tmp/filededup-build` tree prevents host CMake caches from leaking into builds, including on legacy builders that do not honor Dockerfile-specific ignore files. The runtime installs the shared-lock entrypoint and native backup utility.

### 4.2 Create `deployment/compose.synology.yaml`

- [x] Create **`deployment/compose.synology.yaml`** for Container Manager Projects and `docker compose` CLI execution.
- [x] Define `cli` with read-only media and `mutate` with read/write media behind the `mutation` profile.
- [x] Use the `filededup:${FILEDEDUP_VERSION}` image, numeric `PUID`/`PGID`, explicit host-path variables, and no published ports. Version pinning is by documented convention (guide and `.env`): Compose requires `FILEDEDUP_VERSION` to be set but does not validate it, so an unversioned tag must be avoided by the operator.
- [x] Set a read-only root filesystem, disabled container networking, dropped capabilities, `no-new-privileges`, writable `/tmp` tmpfs (256 MiB), resource/process limits (CPU/memory defaults overridable via `CPUS`/`MEM_LIMIT`, `pids_limit: 256`), log rotation (10 MiB × 3), `working_dir: /work`, `init: true`, and `restart: "no"`. A Compose `build:` block (context = repo root) also enables Container Manager's Action → Build.
- [x] Validate the rendered configuration with `docker compose config --quiet` and run the Compose CLI workflow against the local image.

Implemented artifact: [deployment/compose.synology.yaml](../deployment/compose.synology.yaml).

### 4.3 Supporting files

- [x] **`deployment/Dockerfile.dockerignore`** — exclude `.git`/`.github`, build trees, `plan/`, `reports/`, `**/*.lmdb`, `**/*.mdb`, `**/*.log`, Python caches, `deployment/.env`, and image archives/checksums from the build context without adding a root `.dockerignore`. (There are no `backups/`, `logs/`, or media-fixture patterns.)
- [x] **`deployment/synology.env.example`** — document `FILEDEDUP_VERSION`, `PUID`, `PGID`, `TZ`, `APP_DIR`, `MEDIA_DIR`, `CPUS`, and `MEM_LIMIT`. Compose supplies host-path/resource defaults for `APP_DIR`/`MEDIA_DIR`/`TZ`/`CPUS`/`MEM_LIMIT`; `FILEDEDUP_VERSION`, `PUID`, and `PGID` are required-variable enforced.
- [x] **`deployment/.gitignore`** — ignore the local `.env`, generated image archives, checksums, and other machine-specific deployment artifacts.
- [x] **`deployment/Synology_DS923Plus_Docker.md`** — provide end-user installation and operating documentation.
- [x] **`deployment/filededup-entrypoint.sh`** — default empty arguments to `filededup --help`; when a writable `/state` mount is present, hold the shared LMDB lock (fd 9) across `exec` so it is held until the tool exits.
- [x] **`deployment/backup_catalog.sh`** (installed in the image as `filededup-backup-catalog`) — create a timestamped snapshot with `mdb_copy -c` into a staging directory (`umask 027`, mode `0750`), initialize the snapshot lock file, run `catalog check`, optionally export `file_catalog.json` with `--export-json`, write `SHA256SUMS`, and atomically publish the timestamped directory (never overwriting an existing backup). Flags: `--db`, `--backup-root`, `--export-json`, `--keep N` (retention; default 14, `0` disables; prunes only directories matching the exact `filededup-<UTC timestamp>` naming, after publishing, never the current run's snapshot), `--min-free-mb M` (preflight free-space guard; default 2048; requires `max(M, twice the catalog's current on-disk size)` MiB free on the backup filesystem), and `--prune-only` (apply retention without creating a snapshot). Verify with `sha256sum -c SHA256SUMS` inside the backup directory (see guide).
- [x] **`deployment/container_smoke.sh`** — verify dependencies and final-image contents (architecture, non-root user, no source/compiler/CMake), `--help` for all installed tools, the container workflow, backup creation with `SHA256SUMS` and JSON counts, retention pruning (`--keep 1` leaves exactly the newest snapshot, which passes `catalog check`) and the free-space guard refusal (`--min-free-mb 99999999` must exit nonzero), read-only media enforcement (a write attempt must fail), and cross-container locking. It does **not** compare against a native run or restore into a new catalog.
- [x] **CI container job** — validate Compose, `sh -n` syntax-check all three shell scripts, build the final image, inspect its architecture, run CLI/dependency smoke tests, and verify that no compiler or source tree is shipped.

Pin base images and application image versions by documented convention (guide/`.env`); Compose does not enforce digests or reject an unversioned `latest` tag.

### 4.4 Runtime dependency checks

The image smoke test must verify:

```bash
filededup --help
metadata_extractor --help
duplicate_detector --help
duplicate_evaluator --help
file_organizer --help
file_renamer --help
reporter --help
json_to_db --help
db_to_json --help
benchmark_catalog --help
display_metadata.py --help
exiftool -ver
ffmpeg -version
ffprobe -version
mdb_stat -V
python3 -c "import lmdb; from PIL import Image; import tabulate"
```

Also verify that the compiled tools have catalog support and that `ldd` reports no missing shared libraries. The implemented smoke script additionally checks the `linux/amd64` architecture and `65532:65532` user, the absence of `/src`, compilers, and CMake in the final image, a failed write attempt on the read-only media mount, and cross-container lock timing (a second container's start must wait for the first to finish).

## 5. Installation plan

### D0 — Preflight and design confirmation

- [ ] Confirm the NAS model, DSM version, Container Manager version, volume filesystems, free space, installed RAM, and media share paths.
- [ ] Install Container Manager from Package Center and confirm that **Container Manager → Project** is available.
- [ ] For SSH operation, confirm `docker compose version`. Synology added `docker compose` CLI support in Container Manager 24.0.2-1543; the Project UI remains the management alternative on older supported installations.
- [ ] Create a dedicated DSM user, for example `filededup`, with no DSM administrator rights.
- [ ] Grant that user read access to media and read/write access only to the `filededup` application shared folder. Temporarily grant media write access only when the mutation service is approved.
- [ ] Record its numeric IDs using `id filededup`; place these in `deployment/.env` as `PUID` and `PGID`.
- [ ] Create the host directories from §3.2 and confirm ownership/permissions with an unprivileged write test.
- [ ] Confirm available space for `data.mdb`, backup snapshots, reports, image layers, and temporary build files.

**Exit criteria:** Exact paths and permissions are documented; the active catalog is outside the Container Manager project; a dedicated non-root user can access only the intended data.

### D1 — Create packaging, build, and import the image

Create and validate repository packaging:

- [x] Add `deployment/Dockerfile` from §4.1 and `deployment/compose.synology.yaml` from §4.2.
- [x] Add `deployment/Dockerfile.dockerignore`, `deployment/.gitignore`, `deployment/synology.env.example`, the entrypoint, backup script, smoke script, and operating guide under `deployment/`.
- [x] Validate Compose with a temporary host-specific environment; create the persistent `deployment/.env` during NAS setup.
- [x] Build the local validation image with `docker build --platform linux/amd64 --build-arg BUILD_JOBS=2 -f deployment/Dockerfile -t filededup:local-test .`.
- [x] Inspect the final image and run all dependency, workflow, backup, read-only, and locking checks from §4.4 before transferring it to the NAS.

Preferred workstation flow (the local `filededup:local-test` build and smoke tests above already pass; only the release-tagged export/import remains):

- [ ] Check out the exact release/commit and build a `linux/amd64` image tagged with that version.
- [ ] Run all host tests and the container smoke tests before export.
- [ ] Export the image with `docker save`, optionally compress it, and record its SHA-256 checksum.
- [ ] Copy the archive and checksum to the NAS and import it through Container Manager or `docker load`.
- [ ] Confirm the imported image ID and architecture before running it against production data.

NAS build alternative:

- [ ] Copy the clean source tree, including the complete `deployment/` subdirectory, into `/volume1/docker/filededup/`; do not scatter deployment files into the source root.
- [ ] In **Container Manager → Project**, create the `filededup` project and select/upload `deployment/compose.synology.yaml`.
- [ ] Use **Action → Build** and inspect the build log. Do not use **Delete** as a routine update mechanism.
- [ ] Confirm that the build does not write a catalog into the image or source tree.

**Exit criteria:** A version-pinned (by documented convention), tested AMD64 image is visible in Container Manager; all tools and media dependencies pass smoke tests.

### D2 — Configure and bootstrap

- [ ] Copy `config/settings.json`, `scoring_rules.json`, and `file_types.json` into `/volume1/filededup/config/` and review them.
- [ ] Set scanner roots to the stable absolute container path, for example `/volume1/media`.
- [ ] Set `threads` to `1`, exclude application/backup folders and irrelevant system directories, and keep symlink following disabled unless explicitly required.
- [ ] Keep `/volume1/filededup/state/filededup.lmdb/` absent before first initialization; create only its parent directory.
- [ ] Configure `deployment/.env` with the exact image tag, numeric IDs, timezone, and paths.
- [ ] Initialize and verify a new catalog using the one-shot commands in §6.
- [ ] Confirm that `data.mdb` and `lock.mdb` are owned by the dedicated user and are stored on the intended NAS volume.

**Exit criteria:** `catalog check` succeeds; no media writes occurred; the catalog survives removal and recreation of a one-shot container.

### D3 — Pilot with disposable fixtures

- [ ] Create a small NAS fixture share containing harmless copies: unique files, exact duplicates, similar images, short audio/video samples, zero-byte files, Unicode names, spaces, and a path longer than 511 bytes.
- [ ] Run scan → metadata → detect → evaluate → report using `cli` and read-only media.
- [ ] Compare output with the equivalent native/Linux run on the same fixtures.
- [ ] Verify incremental rescanning and interrupted metadata extraction/resume. *(Local container smoke already covers organizer/renamer dry-run behavior, read-only media enforcement, and cross-container locking; the NAS-fixture resume/interruption checks remain.)*
- [ ] Stop a container during a write workload, restart it, and run `catalog check` plus the documented recovery behavior.
- [ ] Run organizer and renamer with `--dry-run`; inspect all proposed operations.
- [ ] Only after a backup, test actual organizer/renamer operations on the disposable fixture through `mutate`.

**Exit criteria:** Semantic output matches native execution; no unexpected media writes occur through `cli`; recovery and dry-run behavior pass; file ownership remains correct.

### D4 — Production rollout

- [ ] Back up the media and catalog according to existing NAS policy.
- [ ] Disable automatic schedules during the first manual production run.
- [ ] Run the read-only pipeline in stages, checking logs, errors, memory, remaining disk space, and DSM responsiveness after each stage.
- [ ] Begin with a representative subdirectory before scanning all media.
- [ ] Review duplicate recommendations and generated reports before enabling any mutation.
- [ ] Require a fresh catalog backup plus `--dry-run` review before every organizer/renamer batch.
- [ ] Enable schedules only after the manual workflow and restore drill pass.

**Exit criteria:** The representative production workflow completes without integrity errors, unacceptable resource pressure, or unintended media changes.

## 6. Planned command runbook

These commands are implemented (§4 packaging is complete and locally smoke-tested); only the NAS-side `.env` and host-directory setup in §5 remains before they can run on the device.

Set the project directory and Compose arguments consistently:

```bash
cd /volume1/docker/filededup
# Every command below uses the files isolated in deployment/:
# docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm <service> <command>
```

### 6.1 Initialize and check the catalog

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup catalog init --db /state/filededup.lmdb

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup catalog check --db /state/filededup.lmdb
```

### 6.2 Read-only production pipeline

```bash
# 1. Scan; use the same absolute path stored in the catalog on every run.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  filededup /volume1/media --db /state/filededup.lmdb \
  --config /config/settings.json --threads 1

# 2. Extract metadata and mandatory SHA-256 hashes; resume as needed.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  metadata_extractor --db /state/filededup.lmdb --threads 1 --batch-size 200

# 3. Detect duplicates using persisted catalog features.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  duplicate_detector --db /state/filededup.lmdb --threads 1

# 4. Evaluate recommendations.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  duplicate_evaluator --db /state/filededup.lmdb \
  --config /config/scoring_rules.json

# 5. Inspect the catalog and reports.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  reporter --db /state/filededup.lmdb

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  display_metadata.py --db /state/filededup.lmdb --limit 50

# 6. (Optional) List duplicate groups with member paths.
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  list_duplicates.py --db /state/filededup.lmdb \
  --catalog /reports/file_catalog.json --output /reports/duplicates.txt
```

Do not add `--store-raw-metadata` to routine runs unless raw provenance is required and its storage cost has been measured.

### 6.3 Organizer and renamer safety gate

Always perform a dry run through the read-only service first:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  file_organizer --db /state/filededup.lmdb \
  --review-root /volume1/media/File_Review --dry-run

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
  file_renamer --db /state/filededup.lmdb \
  --suggestions /reports/rename_suggestions.json --dry-run
```

After reviewing the operations and completing a verified backup, run the intended command without `--dry-run` through the separate write-enabled profile:

```bash
docker compose --env-file deployment/.env -f deployment/compose.synology.yaml \
  --profile mutation run --rm mutate \
  file_organizer --db /state/filededup.lmdb \
  --review-root /volume1/media/File_Review

docker compose --env-file deployment/.env -f deployment/compose.synology.yaml \
  --profile mutation run --rm mutate \
  file_renamer --db /state/filededup.lmdb \
  --suggestions /reports/rename_suggestions.json
```

Omitting `--dry-run` can change media files. Never expose the `mutate` service to routine scan/report schedules.

### 6.4 Backup, export, and restore validation

- Use the installed `filededup-backup-catalog` utility (source: `deployment/backup_catalog.sh`) for native `mdb_copy -c` snapshots; do not copy an active `data.mdb` with File Station or a normal file-copy job. Inside a container it is run like:

  ```bash
  docker compose --env-file deployment/.env -f deployment/compose.synology.yaml run --rm cli \
    filededup-backup-catalog --db /state/filededup.lmdb --backup-root /backups \
    --keep 14 --min-free-mb 2048 --export-json
  ```

  This atomically publishes a UTC-timestamped directory (`/backups/filededup-<timestamp>/`) containing the snapshot, an optional `file_catalog.json` interchange export, and `SHA256SUMS`; it never overwrites an existing backup. Retention and a preflight free-space guard are built in: `--keep N` prunes the oldest timestamped snapshots after publishing (default 14; `--keep 0` disables), `--min-free-mb M` refuses to start when the backup filesystem holds less than `max(M, twice the current catalog size)` MiB (default 2048), and `--prune-only` applies retention without creating a snapshot. Verify with `catalog check` on the snapshot and `sha256sum -c SHA256SUMS` inside its directory.
- Run `db_to_json --db /state/filededup.lmdb --output /backups/file_catalog.json` only for a direct portable interchange export, not as a substitute for the native backup procedure above.
- Run `filededup catalog check` against every restored snapshot before it becomes active.
- Restore into a new directory first. Never overwrite the only active catalog during a restore test.
- Back up media independently; a catalog backup does not restore moved, renamed, or lost media.

## 7. Scheduling, monitoring, and maintenance

### 7.1 DSM Task Scheduler

Create separate scheduled tasks for scan/metadata, detection/evaluation, and backup:

- Run tasks under the dedicated account and use the same Compose project and `deployment/.env` file as manual runs.
- Schedule Hyper Backup (if used; see §7.2) to start only after the native backup task completes, so every off-box copy includes the newest snapshot.
- Schedule them sequentially with sufficient separation. When a writable `/state` mount is present, the implemented image entrypoint also holds `/state/.filededup-operation.lock` across each command, so an overlapping container waits for the active job to exit.
- Do not schedule organizer or renamer mutations automatically during initial deployment.
- Capture stdout/stderr by redirecting task output (or passing tool `--log-file`) into `/logs`; Compose mounts `/logs` but does not itself redirect output there. Docker's own json-file logs are separate and rotated per §4.2.
- Alert on nonzero exit status, `catalog check` failure, extraction errors, low free space, and container OOM kills.

### 7.2 Backup and restore

- Take a consistent native catalog snapshot before each mutation batch and before upgrades.
- Keep timestamped snapshots under a documented retention policy with a free-space guard. *(Implemented: `backup_catalog.sh --keep N --min-free-mb M` prunes old `filededup-<timestamp>` snapshots after publishing and refuses to start when the backup filesystem has less than `max(M, 2 × current catalog size)` MiB free; defaults `--keep 14`, `--min-free-mb 2048`; `--prune-only` reclaims space without creating a snapshot. Documented in the guide's §7 and covered by `container_smoke.sh`.)*
- Include catalog snapshots and configuration in Hyper Backup only after the native snapshot has been created; do not treat a live filesystem copy as a consistent LMDB backup. *(Documented: the guide's §7 includes a Hyper Backup procedure covering task scoping, the `state/` live-copy caveat, scheduling after the native snapshot job, version retention, and the restore drill.)*
- Perform a restore drill that verifies catalog integrity, representative file lookups, and a read-only report.

### 7.3 Upgrade and rollback

1. Disable schedules and wait for active tasks to finish.
2. Back up the catalog and configuration; run `catalog check`.
3. Import the new versioned image and run dependency/read-only fixture smoke tests.
4. Update only `FILEDEDUP_VERSION`, recreate one-shot containers through Compose, and rerun the read-only fixture workflow.
5. Resume production schedules only after validation.
6. Keep the previous image and a pre-upgrade catalog snapshot until compatibility is confirmed. A rollback must also account for any catalog schema changes.

Do not use Container Manager **Clean** or **Delete** as an upgrade shortcut. Synology documents Clean as removing project containers/networks/volumes/images and Delete as removing project data; persistent bind-mounted catalogs must remain outside the project and backed up regardless.

## 8. Performance and capacity validation

- [ ] Start with one worker and conservative memory/CPU limits; observe Container Manager statistics and DSM Resource Monitor.
- [ ] Measure a representative NAS fixture and publish the DS923+ benchmark report (the guide's capped command writes `/reports/synology_ds923plus_benchmark_report.md`, i.e. `/volume1/filededup/reports/` on the NAS; copy it into the repo's `reports/` directory if it is to be published there) without overwriting the existing desktop M4 report.
- [ ] Record DSM, Container Manager, image digest, RAM, volume type/filesystem, HDD/SSD/NVMe placement, RAID/SHR layout, and concurrent NAS workload.
- [ ] Measure cold/warm scans, metadata throughput, detector runtime, peak RSS, catalog disk size, and repeated-run heap behavior.
- [x] Cap the JSON benchmark to avoid DOM-driven OOM. *(Implemented: the guide specifies a capped command — `--json-max-rows 10000`, `--detector-max-rows 10000`, 10k/100k sizes — and CI smoke runs use caps as well.)* A full 1M-row benchmark is optional and must have explicit disk/time/memory headroom.
- [ ] Compare HDD-only media with SSD/NVMe-backed catalog placement before recommending a storage layout.
- [ ] Increase threads or memory limits only when measurements show that DSM remains responsive and no OOM or excessive swapping occurs.

## 9. Final acceptance criteria

The Docker deployment is complete when:

Repository-verified (local build, Compose rendering, and container smoke tests — see §4/§5 D1):

- [x] A version-pinned `linux/amd64` image builds reproducibly and contains every installed tool and required runtime dependency.
- [x] No container runs as root, in privileged mode, on the host network, or with published ports.
- [x] `cli` cannot modify media; `mutate` is profile-gated and documented as a separate safety decision.
- [x] Catalog, configuration, reports, logs, and backups persist outside the disposable project and image.
- [x] All deployment-specific source files, local environment configuration, helper scripts, and documentation are contained under `deployment/`; the core repository root has no Dockerfile, Compose file, `.dockerignore`, or deployment `.env`.

Still to demonstrate on the NAS:

- [ ] Media paths remain stable across native/container runs and container recreation.
- [ ] The fixture pipeline matches native semantic output, including long paths, duplicate hashes, and media similarity.
- [ ] Incremental resume, interruption recovery, catalog integrity, and JSON/LMDB interchange pass in the container.
- [ ] Backup and restore are demonstrated on the NAS, including a successful `catalog check` on the restored copy.
- [ ] Scheduled jobs cannot overlap and never perform unsupervised organizer/renamer mutations by default.
- [ ] DS923+ resource measurements are published and schedules/limits are tuned to those results.
- [x] Installation, daily operation, backup, restore, upgrade, rollback, and troubleshooting documentation is available in `deployment/Synology_DS923Plus_Docker.md`.

## 10. Official references

- [Synology DS923+ hardware specifications](https://global.download.synology.com/download/Document/Hardware/ProductSpec/DiskStation/23-year/DS923%2B/enu/Product_Spec_DS923%2B_enu.pdf)
- [Synology Container Manager — Project](https://kb.synology.com/en-us/DSM/help/ContainerManager/docker_project?version=7)
- [Synology Container Manager overview](https://www.synology.com/en-global/dsm/feature/docker)
- [Synology Container Manager release notes](https://www.synology.com/en-us/releaseNote/ContainerManager?os=DSM&version=7_x_series)
