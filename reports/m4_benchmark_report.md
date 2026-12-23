# Phase M4 Benchmark Report — LMDB Catalog vs. JSON DOM

- **Generated at:** 2026-12-23T07:22:30Z
- **Lookups per phase:** 10000
- **Synthetic dataset:** 10% paths > 511 B, 10% duplicate `sha256`, batch size 5,000, hot `CatalogMediaMetadata` and cached image hashes populated per row
- **Cache methodology:** `posix_fadvise(POSIX_FADV_DONTNEED)` before cold phases; warm phases are immediate repeats. Cold results are best-effort, not a rebooted-system cache.
- **Heap methodology:** repeated warm workloads; growth budget is 8 MiB for both Linux `VmData` and glibc allocated heap after warmup.

## Environment

| Item | Value |
| --- | --- |
| Kernel / architecture | Linux 7.0.0-48-generic / x86_64 |
| CPU | Intel(R) Core(TM) i7-8700 CPU @ 3.20GHz (12 logical CPUs) |
| Memory | 15.4 GiB |
| Storage | Fanxiang S101 1T; non-rotational (SSD); /dev/sda1 |
| Filesystem | **ext4** at /home (rw,relatime) |
| Compiler / build | 15.2.0; **Release** |
| LMDB | LMDB 0.9.31: (July 10, 2023) |

## M4 Verification

- **Overall:** PASS
- Shared-fixture LMDB/JSON lookup parity: PASS
- Repeated-operation heap stability: PASS
- Detector cold/warm/repeated output parity and catalog integrity: PASS

## LMDB Results

| Rows | Build (s) | Build Peak RSS (MiB) | Disk apparent / alloc (MiB) | Integrity check | Open (ms) | Cold path (ms/op) | Warm path (ms/op) | Warm long >511B (ms/op) | Warm sha256 (ms/op) | Full scan (ms) | Lookup Peak RSS (MiB) |
| ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.11 | 31.6 | 7.9 / 7.9 | OK | 22.61 | 0.0100 | 0.0028 | 0.0047 | 0.0008 | 0.8 | 26.2 |
| 100000 | 5.60 | 134.7 | 97.7 / 97.7 | OK | 2.19 | 0.0804 | 0.0039 | 0.0062 | 0.0010 | 23.8 | 113.6 |
| 1000000 | 404.88 | 800.6 | 744.6 / 744.6 | OK | 1.54 | 0.7421 | 0.0045 | 0.0068 | 0.0017 | 907.4 | 746.2 |

## LMDB Warm Lookups, Shared Read Snapshot (one read txn per phase)

Same queries as the table above, but every lookup in a phase shares one LMDB read transaction. The difference from the per-call warm columns is the transaction setup/teardown cost paid on each call.

| Rows | Per-call warm path (ms/op) | Snapshot warm path (ms/op) | Per-call warm long >511B (ms/op) | Snapshot warm long >511B (ms/op) | Per-call warm sha256 (ms/op) | Snapshot warm sha256 (ms/op) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.0028 | 0.0028 | 0.0047 | 0.0041 | 0.0008 | 0.0004 |
| 100000 | 0.0039 | 0.0040 | 0.0062 | 0.0051 | 0.0010 | 0.0008 |
| 1000000 | 0.0045 | 0.0045 | 0.0068 | 0.0061 | 0.0017 | 0.0013 |

## JSON DOM Baseline (Capped to Avoid OOM)

| Rows | Serialize (s) | Parse (ms) | Hash-Map Index (ms) | Disk (MiB) | Path lookup (ms/op) | SHA-256 lookup (ms/op) | Peak RSS (MiB) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.01 | 65.4 | 8.7 | 3.2 | 0.0002 | 0.0002 | 35.5 |
| 100000 | 0.19 | 1839.9 | 133.5 | 32.3 | 0.0003 | 0.0002 | 191.6 |

## LMDB Cached Image Detector Scaling

Single-threaded image similarity using persisted pHash/dHash values; exact, video, and audio stages are disabled so this measures indexing and cached-feature matching without media decoding. Every run replaces and verifies the same semantic groups.

| Rows | Cold (s) | Warm (s) | Cold/Warm Speedup | Similar Groups | Output Parity | Integrity | Peak RSS (MiB) |
| ---: | ---: | ---: | ---: | ---: | :---: | :---: | ---: |
| 10000 | 0.264 | 0.285 | 0.93x | 2 | PASS | OK | 42.5 |
| 100000 | 17.348 | 16.830 | 1.03x | 2 | PASS | OK | 198.5 |

## Repeated-Operation Heap Stability

An additional warm-up pass runs before each baseline to trigger lazy allocator initialization. Stable or negative deltas indicate allocator reuse rather than monotonically growing live state.

| Rows | Workload | Iterations | VmData Growth (MiB) | Allocated Heap Growth (MiB) | Result |
| ---: | --- | ---: | ---: | ---: | :---: |
| 10000 | LMDB point lookups | 3 | 0.000 | 0.001 | PASS |
| 10000 | LMDB cached image detector | 3 | 0.000 | 0.001 | PASS |
| 100000 | LMDB point lookups | 3 | 0.000 | 0.001 | PASS |
| 100000 | LMDB cached image detector | 3 | 0.000 | 0.003 | PASS |
| 1000000 | LMDB point lookups | 3 | 0.000 | 0.001 | PASS |
