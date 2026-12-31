# Direction B (`mprotect + SIGSEGV`) Overhead & Scaling Summary

## Exp B1: Single-Page `SIGSEGV + mprotect` Breakdown

| Mode | N | Total P50 (µs) | With-Verify P50 (µs) | P99 (µs) | T_notify | T_resolve | T_resume | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `lz4` | 3 | 8.70 | 8.70 | 13.00 | 2.60 | 4.80 | 1.50 | 0 |
| `memcpy` | 3 | 8.60 | 8.70 | 14.00 | 2.60 | 4.70 | 1.50 | 0 |

## Exp B2: VMA Splitting Wall & `/proc/self/maps` Explosion

| Target Split VMAs | Actual Process VMAs | N | Evict `mprotect` P50/P99 (µs) | Fault `SIGSEGV` P50/P99 (µs) | Err |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 2,103 | 3 | 6.10 / 17.00 | 9.90 / 16.00 | 0 |
| 1,000 | 4,101 | 3 | 6.30 / 13.00 | 10.00 / 17.00 | 0 |
| 5,000 | 12,100 | 3 | 6.10 / 13.00 | 11.00 / 18.00 | 0 |
| 15,000 | 32,100 | 3 | 6.20 / 13.00 | 11.00 / 20.00 | 0 |
| 25,000 | 52,100 | 3 | 6.20 / 13.00 | 11.00 / 17.00 | 0 |

## Exp B3: Multi-Threaded Concurrent Fault Scaling (`mmap_write_lock`)

| Threads | N | Faults/s Median | Faults/CPU-s | CPU U/S (ms) | Vol/Invol CSW | P50 / P99 (µs) | Err |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 3 | 111,333 | 112,657 | 12.2/24.4 | 1/0 | 8.70 / 14.00 | 0 |
| 2 | 3 | 210,626 | 105,695 | 27.8/49.7 | 2/0 | 9.20 / 14.00 | 0 |
| 4 | 3 | 330,774 | 89,673 | 53.2/118.8 | 8/2 | 9.70 / 21.00 | 0 |
| 8 | 3 | 356,186 | 45,383 | 132.0/594.9 | 65/14 | 23.00 / 32.00 | 0 |

## Exp B4: Fixed-64MiB Multi-Page Chunk + LZ4 Recovery

| Chunk | N | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 (4KB) | 3 | 4.741× | 8.70 / 14.00 | 8.70 | 435.8 | 0 |
| 2 (8KB) | 3 | 5.311× | 12.00 / 16.00 | 6.00 | 671.1 | 0 |
| 4 (16KB) | 3 | 5.663× | 17.00 / 22.00 | 4.25 | 916.4 | 0 |
| 8 (32KB) | 3 | 5.856× | 27.00 / 35.00 | 3.38 | 1,125.3 | 0 |
| 16 (64KB) | 3 | 5.958× | 50.00 / 55.00 | 3.12 | 1,277.3 | 0 |

