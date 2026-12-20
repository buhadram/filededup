# Phase M4 Benchmark Report — LMDB Catalog vs. JSON DOM

- **Generated at:** 2026-12-20T09:14:40Z
- **Build:** `Release` (`g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0`, C++20, LMDB `0.9.31`)
- **Hardware & OS:** `Intel(R) Core(TM) i7-8700 CPU @ 3.20GHz` (6 cores / 12 threads), 15 GiB RAM, `Linux 7.0.0-48-generic x86_64`
- **Storage:** `ext4` on `/dev/sda2` (persistent disk, not `tmpfs`)
- **Lookups per phase:** 10,000 pseudo-random queries (`cold` after `posix_fadvise(..., POSIX_FADV_DONTNEED)` on `data.mdb`, then `warm` immediately afterward)
- **Synthetic dataset:** 10% paths > 511 B (exercising `SHA-256(path)` indexing past LMDB's 511 B key limit), 10% duplicate `sha256`, write batch size 5,000, hot `CatalogMediaMetadata` populated per row

## LMDB Results

| Rows | Build (s) | Disk apparent / alloc (MiB) | Integrity check | Open (ms) | Cold path (ms/op) | Warm path (ms/op) | Warm long >511B (ms/op) | Warm sha256 (ms/op) | Full scan (ms) | Lookup Peak RSS (MiB)* |
| ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 0.18 | 7.9 / 7.9 | OK | 1.35 | 0.0074 | 0.0019 | 0.0036 | 0.0005 | 1.0 | 25.3 |
| 100,000 | 2.89 | 97.7 / 97.7 | OK | 2.23 | 0.1016 | 0.0027 | 0.0037 | 0.0007 | 15.4 | 112.6 |
| 1,000,000 | 48.38 | 744.6 / 744.6 | OK | 5.76 | 0.7356 | 0.0055 | 0.0037 | 0.0008 | 691.9 | 782.1 |

*\*Note on RSS:* LMDB maps `data.mdb` directly into virtual memory via `mmap`, so the kernel counts faulted clean file-backed page-cache pages in `ru_maxrss` during random lookups and full cursor scans (`744.6 MiB` file → `782.1 MiB` mapped RSS at 1M rows). Application heap usage stays small and bounded; the OS can evict clean LMDB pages under memory pressure without swapping.

## JSON DOM Baseline (Capped at 100k Rows to Avoid OOM)

| Rows | Serialize (s) | Parse (ms) | Hash-Map Index (ms) | Disk (MiB) | Path lookup (ms/op) | SHA-256 lookup (ms/op) | Peak RSS (MiB) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 0.02 | 87.7 | 12.6 | 3.2 | 0.0004 | 0.0003 | 35.2 |
| 100,000 | 0.14 | 434.9 | 74.5 | 32.3 | 0.0003 | 0.0003 | 191.5 |

## Key Observations

- **Startup latency:** At 100k rows, LMDB opens in **2.23 ms** (and **5.76 ms** at 1M rows), compared to **434.9 ms parse + 74.5 ms index = 509.4 ms** for JSON DOM at 100k rows (~**228× faster** startup before the first query).
- **Consistent warm lookups across scale:** Warm `sha256` lookup stays under **0.0008 ms/op** from 10k to 1M rows; warm >511 B path lookup stays flat at **0.0036–0.0037 ms/op**; warm normal path lookup scales from **0.0019 ms/op** (10k) to **0.0055 ms/op** (1M).
- **Cold-cache behavior on ext4:** Random cold lookups fault pages from `/dev/sda2` (**0.10 ms/op** at 100k, **0.74 ms/op** at 1M), reflecting storage latency rather than B+tree CPU cost.
- **Memory & scalability:** JSON DOM allocates **191.5 MiB** of private heap at 100k rows (~1.9 KiB/row, extrapolating to ~1.9 GiB+ heap at 1M rows), whereas LMDB keeps private heap flat and delegates caching to the OS page cache.
- **Integrity:** All three scales passed `CatalogStore::check_integrity()` with zero issues (all primary records, `by_path`, `by_sha256`, `by_size`, `by_dev_inode`, and `by_meta_state` secondary indexes verified).
- **Reproduction:**
  ```bash
  ./build/benchmark_catalog \
    --sizes 10000,100000,1000000 \
    --lookups 10000 \
    --json-max-rows 100000 \
    --work-dir build/bench_tmp \
    --markdown reports/m4_benchmark_report.md
  ```
