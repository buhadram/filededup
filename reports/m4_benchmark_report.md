# Phase M4 Benchmark Report — LMDB Catalog vs. JSON DOM

- **Generated at:** 2026-12-21T04:17:33Z
- **Lookups per phase:** 10000
- **Synthetic dataset:** 10% paths > 511 B, 10% duplicate `sha256`, batch size 5,000, hot `CatalogMediaMetadata` populated per row

## LMDB Results

| Rows | Build (s) | Disk apparent / alloc (MiB) | Integrity check | Open (ms) | Cold path (ms/op) | Warm path (ms/op) | Warm long >511B (ms/op) | Warm sha256 (ms/op) | Full scan (ms) | Lookup Peak RSS (MiB) |
| ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.05 | 7.9 / 7.9 | OK | 0.10 | 0.0016 | 0.0018 | 0.0029 | 0.0005 | 0.7 | 25.9 |
| 100000 | 0.67 | 97.7 / 97.7 | OK | 0.09 | 0.0023 | 0.0018 | 0.0029 | 0.0005 | 7.6 | 115.9 |
| 1000000 | 11.97 | 744.6 / 744.6 | OK | 0.10 | 0.0057 | 0.0024 | 0.0035 | 0.0009 | 93.3 | 798.6 |

## LMDB Warm Lookups, Shared Read Snapshot (one read txn per phase)

Same queries as the table above, but every lookup in a phase shares one LMDB read transaction. The difference from the per-call warm columns is the transaction setup/teardown cost paid on each call.

| Rows | Per-call warm path (ms/op) | Snapshot warm path (ms/op) | Per-call warm long >511B (ms/op) | Snapshot warm long >511B (ms/op) | Per-call warm sha256 (ms/op) | Snapshot warm sha256 (ms/op) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.0018 | 0.0014 | 0.0029 | 0.0026 | 0.0005 | 0.0003 |
| 100000 | 0.0018 | 0.0016 | 0.0029 | 0.0028 | 0.0005 | 0.0004 |
| 1000000 | 0.0024 | 0.0027 | 0.0035 | 0.0037 | 0.0009 | 0.0008 |

## JSON DOM Baseline (Capped to Avoid OOM)

| Rows | Serialize (s) | Parse (ms) | Hash-Map Index (ms) | Disk (MiB) | Path lookup (ms/op) | SHA-256 lookup (ms/op) | Peak RSS (MiB) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10000 | 0.01 | 36.6 | 5.1 | 3.2 | 0.0001 | 0.0001 | 35.3 |
| 100000 | 0.05 | 406.5 | 106.8 | 32.3 | 0.0003 | 0.0002 | 191.4 |
