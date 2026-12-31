# Direction A (userfaultfd) Overhead Anatomy Summary

> Env: kernel=`7.0.0-48-generic` · governor=`performance` · no_turbo=`1` · THP=`always [madvise] never` · page-cluster=`3`

## Exp A1: Registration, WP Arming, & Resident Hot-Path Tax (N=5)

- `UFFDIO_REGISTER` (1×512 MiB empty): **3.0 µs** · `UNREGISTER`: **2.0 µs**
- `UFFDIO_REGISTER` (128×4 MiB empty): **205.8 µs** · `UNREGISTER`: **198.9 µs**
- Populated 512 MiB `MODE_WP REGISTER`: **5.5 µs** · `UFFDIO_WRITEPROTECT`: **11.11 ms**

| Variant | Read Ops/s | Read P50/P99 (µs) | First-Write Ops/s | First-Write P50/P99 (µs) | Steady-Write Ops/s | Steady-Write P50/P99 (µs) | MajFlt | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `mmap_plain` | 5,168,676 | 0.20 / 0.50 | 5,038,494 | 0.20 / 0.60 | 5,015,649 | 0.20 / 0.50 | 0 | 0 |
| `uffd_missing` | 5,156,858 | 0.20 / 0.50 | 5,029,886 | 0.20 / 0.60 | 4,978,955 | 0.20 / 0.50 | 0 | 0 |
| `uffd_wp_async` | 5,160,022 | 0.20 / 0.50 | 557,401 | 1.80 / 2.10 | 5,022,852 | 0.20 / 0.50 | 0 | 0 |

## Exp A2: Single-Page Fault 4-Stage Breakdown (Median across Repeats)

| Mode | Wait Policy | N | Total P50 (µs) (Min–Max) | With-Verify P50 (µs) | Total P99 (µs) | T_notify P50 | T_resolve P50 | T_resume P50 | Overlap | H-CPU (ms) | Err |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `copy` | `blocking_poll` | 5 | 14.00 (13.00–14.00) | 14.00 | 19.00 | 6.40 | 3.10 | 3.60 | 0/4096 | 35.1 | 0 |
| `copy` | `busy_poll_pinned` | 5 | 8.30 (8.20–8.30) | 8.50 | 13.00 | 2.50 | 2.80 | 3.00 | 0/4096 | 35.9 | 0 |
| `copy` | `hybrid_spin` | 5 | 8.50 (8.40–8.50) | 8.80 | 14.00 | 2.60 | 2.90 | 3.10 | 0/4096 | 36.6 | 0 |
| `move` | `blocking_poll` | 5 | 16.00 (16.00–16.00) | 16.00 | 19.00 | 6.90 | 4.00 | 5.00 | 0/4096 | 37.8 | 0 |
| `move` | `busy_poll_pinned` | 5 | 9.50 (9.40–9.80) | 9.60 | 13.00 | 2.40 | 3.50 | 3.70 | 0/4096 | 39.4 | 0 |
| `move` | `hybrid_spin` | 5 | 11.00 (10.00–11.00) | 11.00 | 14.00 | 2.70 | 3.50 | 4.00 | 0/4096 | 41.7 | 0 |
| `sigbus_copy` | `sigbus_inline` | 5 | 6.60 (6.60–6.60) | 6.60 | 11.00 | 2.80 | 2.40 | 1.50 | 0/4096 | 0.0 | 0 |
| `sigbus_copy_lz4` | `sigbus_inline` | 5 | 6.80 (6.70–6.80) | 6.90 | 12.00 | 2.80 | 2.60 | 1.50 | 0/4096 | 0.0 | 0 |
| `sigbus_move` | `sigbus_inline` | 5 | 6.20 (6.20–6.20) | 6.30 | 6.70 | 2.80 | 2.00 | 1.50 | 0/4096 | 0.0 | 0 |
| `zeropage` | `blocking_poll` | 5 | 12.00 (12.00–12.00) | 12.00 | 16.00 | 6.30 | 1.90 | 3.60 | 0/4096 | 29.0 | 0 |
| `zeropage` | `busy_poll_pinned` | 5 | 7.30 (7.30–7.30) | 7.40 | 9.90 | 2.60 | 1.80 | 3.00 | 0/4096 | 30.1 | 0 |
| `zeropage` | `hybrid_spin` | 5 | 7.50 (7.30–7.60) | 7.50 | 11.00 | 2.70 | 1.80 | 3.00 | 0/4096 | 30.7 | 0 |

### Exp A2 Gap Sweep: `hybrid_spin` vs `blocking_poll` Inter-Fault Gap (`copy`)

| Gap (µs) | Wait Policy | N | Total P50 (µs) | T_notify P50 (µs) | Handler CPU (ms) | Handler Polls | Err |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | `blocking_poll` | 5 | 13.00 | 6.50 | 4.5 | 513 | 0 |
| 0 | `hybrid_spin` | 5 | 8.40 | 2.70 | 4.1 | 0 | 0 |
| 10 | `blocking_poll` | 5 | 14.00 | 7.10 | 4.7 | 513 | 0 |
| 10 | `hybrid_spin` | 5 | 8.10 | 2.30 | 9.5 | 0 | 0 |
| 50 | `blocking_poll` | 5 | 14.00 | 7.20 | 4.8 | 513 | 0 |
| 50 | `hybrid_spin` | 5 | 8.10 | 2.30 | 29.8 | 0 | 0 |
| 200 | `blocking_poll` | 5 | 16.00 | 8.30 | 5.4 | 513 | 0 |
| 200 | `hybrid_spin` | 5 | 15.00 | 7.30 | 56.8 | 512 | 0 |
| 1000 | `blocking_poll` | 5 | 80.00 | 69.00 | 10.8 | 513 | 0 |
| 1000 | `hybrid_spin` | 5 | 80.00 | 69.00 | 62.2 | 512 | 0 |

## Exp A3: Fixed-Working-Set Multi-Page Chunk Recovery & LZ4 Analysis (busy_poll_pinned)

| Mode | LZ4 | Chunk | N | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) | Handler Decomp P50 (µs) | Handler Ioctl P50 (µs) | Handler MinFlt | Err |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `copy` | no | 1 (4KB) | 5 | - | 8.30 / 13.00 | 8.30 | 443.0 | - | 2.80 | 0 | 0 |
| `copy` | no | 2 (8KB) | 5 | - | 9.90 / 15.00 | 4.95 | 733.3 | - | 3.90 | 0 | 0 |
| `copy` | no | 4 (16KB) | 5 | - | 13.00 / 18.00 | 3.25 | 1,143.7 | - | 6.20 | 0 | 0 |
| `copy` | no | 8 (32KB) | 5 | - | 17.00 / 25.00 | 2.12 | 1,647.8 | - | 11.00 | 0 | 0 |
| `copy` | no | 16 (64KB) | 5 | - | 30.00 / 67.00 | 1.88 | 2,038.4 | - | 24.00 | 0 | 0 |
| `copy` | yes | 1 (4KB) | 5 | 4.741× | 8.60 / 14.00 | 8.60 | 425.1 | 0.50 | 2.50 | 1 | 0 |
| `copy` | yes | 2 (8KB) | 5 | 5.311× | 11.00 / 15.00 | 5.50 | 720.4 | 0.70 | 3.40 | 1 | 0 |
| `copy` | yes | 4 (16KB) | 5 | 5.663× | 13.00 / 18.00 | 3.25 | 1,113.2 | 1.30 | 5.10 | 1 | 0 |
| `copy` | yes | 8 (32KB) | 5 | 5.856× | 17.00 / 25.00 | 2.12 | 1,635.2 | 2.00 | 8.70 | 1 | 0 |
| `copy` | yes | 16 (64KB) | 5 | 5.958× | 30.00 / 68.00 | 1.88 | 2,074.6 | 3.70 | 20.00 | 1 | 0 |
| `move` | no | 1 (4KB) | 5 | - | 9.80 / 13.00 | 9.80 | 398.8 | - | 3.40 | 0 | 0 |
| `move` | no | 2 (8KB) | 5 | - | 9.60 / 13.00 | 4.80 | 787.8 | - | 3.50 | 0 | 0 |
| `move` | no | 4 (16KB) | 5 | - | 11.00 / 14.00 | 2.75 | 1,470.3 | - | 3.90 | 0 | 0 |
| `move` | no | 8 (32KB) | 5 | - | 12.00 / 15.00 | 1.50 | 2,569.2 | - | 5.30 | 0 | 0 |
| `move` | no | 16 (64KB) | 5 | - | 15.00 / 19.00 | 0.94 | 3,885.2 | - | 8.30 | 0 | 0 |
| `move` | yes | 1 (4KB) | 5 | 4.741× | 13.00 / 20.00 | 13.00 | 288.9 | 2.80 | 3.50 | 32,768 | 0 |
| `move` | yes | 2 (8KB) | 5 | 5.311× | 17.00 / 24.00 | 8.50 | 459.4 | 5.30 | 3.80 | 32,767 | 0 |
| `move` | yes | 4 (16KB) | 5 | 5.663× | 22.00 / 44.00 | 5.50 | 673.8 | 11.00 | 4.10 | 32,765 | 0 |
| `move` | yes | 8 (32KB) | 5 | 5.856× | 32.00 / 41.00 | 4.00 | 916.6 | 20.00 | 5.30 | 32,761 | 0 |
| `move` | yes | 16 (64KB) | 5 | 5.958× | 58.00 / 84.00 | 3.62 | 1,066.1 | 44.00 | 8.00 | 32,753 | 0 |

## Exp A4: Race-Free madvise(MADV_DONTNEED), TLB Shootdowns, & Dirty-Page Scan

### Part 1: `madvise(MADV_DONTNEED)` Batch Size × Threads × Noise Mode

| Threads | Noise | Batch Pages | N | Total (ms / 64MiB) | Per-Page (µs) | Batch P50/P99 (µs) | TLB Shootdowns |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `active` | 1 (4KB) | 5 | 39.79 | 2.428 | 2.30 / 2.70 | 0 |
| 1 | `active` | 4 (16KB) | 5 | 18.64 | 1.137 | 4.10 / 4.60 | 0 |
| 1 | `active` | 16 (64KB) | 5 | 13.67 | 0.834 | 13.00 / 20.00 | 0 |
| 1 | `active` | 64 (256KB) | 5 | 7.58 | 0.463 | 32.00 / 41.00 | 0 |
| 1 | `active` | 256 (1024KB) | 5 | 6.95 | 0.424 | 117.00 / 145.00 | 0 |
| 4 | `active` | 1 (4KB) | 5 | 61.31 | 3.742 | 3.60 / 4.60 | 0 |
| 4 | `active` | 4 (16KB) | 5 | 23.68 | 1.445 | 5.40 / 7.60 | 0 |
| 4 | `active` | 16 (64KB) | 5 | 14.96 | 0.913 | 14.00 / 20.00 | 0 |
| 4 | `active` | 64 (256KB) | 5 | 7.73 | 0.472 | 27.00 / 42.00 | 0 |
| 4 | `active` | 256 (1024KB) | 5 | 6.89 | 0.421 | 114.00 / 141.00 | 0 |
| 4 | `sleeping` | 1 (4KB) | 5 | 40.42 | 2.467 | 2.40 / 2.70 | 0 |
| 4 | `sleeping` | 64 (256KB) | 5 | 7.55 | 0.461 | 26.00 / 39.00 | 0 |
| 8 | `active` | 1 (4KB) | 5 | 88.64 | 5.410 | 5.20 / 5.70 | 0 |
| 8 | `active` | 4 (16KB) | 5 | 32.18 | 1.964 | 7.30 / 8.50 | 0 |
| 8 | `active` | 16 (64KB) | 5 | 19.11 | 1.167 | 17.00 / 30.00 | 0 |
| 8 | `active` | 64 (256KB) | 5 | 10.12 | 0.618 | 35.00 / 58.00 | 0 |
| 8 | `active` | 256 (1024KB) | 5 | 8.79 | 0.537 | 120.00 / 188.00 | 0 |

### Part 2: `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN` Dirty-Page Tracking (512 MiB)

| Dirty % | N | Expected Dirty | Found Dirty | Read-Hot / Cold | Exact Set Match | Rescan Dirty | Scan Time (ms) | µs / 1K pages |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10% | 5 | 13,110 | 13,110 | 26,220 / 91,742 | 5/5 | 0 | 0.92 | 6.99 |
| 50% | 5 | 65,550 | 65,550 | 26,220 / 39,302 | 5/5 | 0 | 2.87 | 21.89 |
| 100% | 5 | 131,072 | 131,072 | 0 / 0 | 5/5 | 0 | 5.37 | 40.98 |

- **MISSING + WP_ASYNC Interaction**: plain `UFFDIO_COPY` dirty=`1` · `UFFDIO_COPY_MODE_WP` before_write=`0` → after_write=`1` · `UFFDIO_MOVE` before_write=`1`

## Exp A5: Multi-Threaded Concurrent Fault Scaling

| Topology | Mode | Wait | Pattern | Fault T | Total T | N | Faults/s Median (Min–Max) | Faults/CPU-s | CPU U/S (ms) | Vol/Invol CSW | EEXIST | P50/P99 (µs) | Err |
| :--- | :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sharded_fd` | `copy` | `blocking_poll` | `disjoint` | 1 | 2 | 5 | 73,904 (73,800–74,570) | 68,200 | 35.9/84.3 | 16,384/0 | 0 | 13.00 / 18.00 | 0 |
| `sharded_fd` | `copy` | `blocking_poll` | `disjoint` | 2 | 4 | 5 | 124,844 (122,086–145,759) | 60,697 | 71.1/198.8 | 32,763/0 | 0 | 14.00 / 23.00 | 0 |
| `sharded_fd` | `copy` | `blocking_poll` | `disjoint` | 4 | 8 | 5 | 201,425 (200,722–203,720) | 46,569 | 171.9/527.9 | 65,506/19 | 0 | 19.00 / 28.00 | 0 |
| `sharded_fd` | `copy` | `blocking_poll` | `disjoint` | 8 | 16 | 5 | 350,157 (314,509–363,742) | 49,046 | 275.4/1046.3 | 89,219/42,977 | 0 | 19.00 / 52.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `disjoint` | 1 | 2 | 5 | 112,443 (111,194–112,838) | 74,470 | 40.1/70.8 | 8,194/0 | 0 | 8.40 / 13.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `disjoint` | 2 | 4 | 5 | 195,287 (181,487–199,723) | 62,840 | 92.5/171.1 | 16,388/2 | 0 | 10.00 / 16.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `disjoint` | 4 | 8 | 5 | 285,376 (279,021–286,683) | 47,433 | 234.1/455.5 | 32,780/4 | 0 | 14.00 / 22.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `disjoint` | 8 | 16 | 5 | 324,212 (313,152–445,873) | 49,488 | 364.0/948.2 | 65,949/37,085 | 0 | 17.00 / 41.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `disjoint` | 1 | 1 | 5 | 145,102 (145,008–146,499) | 145,617 | 13.8/42.6 | 1/1 | 0 | 6.60 / 12.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `disjoint` | 2 | 2 | 5 | 271,293 (269,204–271,510) | 135,953 | 40.7/79.6 | 2/0 | 0 | 7.10 / 12.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `disjoint` | 4 | 4 | 5 | 499,071 (438,336–503,409) | 125,496 | 74.5/194.1 | 6/0 | 0 | 7.60 / 13.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `disjoint` | 8 | 8 | 5 | 504,042 (501,474–558,238) | 74,457 | 196.9/686.7 | 12/30 | 0 | 14.00 / 22.00 | 0 |
| `single_fd_1h` | `copy` | `blocking_poll` | `disjoint` | 1 | 2 | 5 | 74,159 (70,400–74,424) | 68,538 | 36.6/85.8 | 16,383/0 | 0 | 13.00 / 18.00 | 0 |
| `single_fd_1h` | `copy` | `blocking_poll` | `disjoint` | 2 | 3 | 5 | 198,816 (191,782–209,919) | 102,726 | 49.0/112.1 | 16,460/0 | 0 | 10.00 / 16.00 | 0 |
| `single_fd_1h` | `copy` | `blocking_poll` | `disjoint` | 4 | 5 | 5 | 196,674 (179,054–207,803) | 92,899 | 92.2/266.2 | 32,788/1 | 0 | 21.00 / 28.00 | 0 |
| `single_fd_1h` | `copy` | `blocking_poll` | `disjoint` | 8 | 9 | 5 | 184,392 (178,281–200,060) | 87,434 | 191.3/558.3 | 65,557/4 | 0 | 44.00 / 54.00 | 0 |
| `single_fd_1h` | `copy` | `hybrid_spin` | `disjoint` | 1 | 2 | 5 | 112,958 (112,169–114,042) | 74,698 | 41.9/68.3 | 8,193/0 | 0 | 8.40 / 13.00 | 0 |
| `single_fd_1h` | `copy` | `hybrid_spin` | `disjoint` | 2 | 3 | 5 | 209,188 (169,907–215,548) | 105,399 | 38.8/116.0 | 16,387/0 | 0 | 8.80 / 15.00 | 0 |
| `single_fd_1h` | `copy` | `hybrid_spin` | `disjoint` | 4 | 5 | 5 | 211,241 (179,173–216,849) | 96,449 | 97.0/246.9 | 32,773/1 | 0 | 19.00 / 26.00 | 0 |
| `single_fd_1h` | `copy` | `hybrid_spin` | `disjoint` | 8 | 9 | 5 | 185,016 (174,548–189,419) | 88,067 | 200.2/544.0 | 65,552/4 | 0 | 42.00 / 54.00 | 0 |
| `single_fd_nh` | `copy` | `blocking_poll` | `disjoint` | 1 | 2 | 5 | 74,319 (73,873–74,775) | 68,676 | 32.5/86.7 | 16,384/0 | 0 | 13.00 / 18.00 | 0 |
| `single_fd_nh` | `copy` | `blocking_poll` | `disjoint` | 2 | 4 | 5 | 151,250 (135,829–192,813) | 64,350 | 61.0/191.4 | 32,282/0 | 0 | 12.00 / 21.00 | 0 |
| `single_fd_nh` | `copy` | `blocking_poll` | `disjoint` | 4 | 8 | 5 | 235,956 (227,861–245,960) | 44,839 | 138.7/588.2 | 57,976/18 | 0 | 16.00 / 27.00 | 0 |
| `single_fd_nh` | `copy` | `blocking_poll` | `disjoint` | 8 | 16 | 5 | 215,205 (204,138–223,162) | 28,027 | 255.5/2098.7 | 76,581/39,981 | 0 | 32.00 / 159.00 | 0 |
| `single_fd_nh` | `copy` | `hybrid_spin` | `disjoint` | 1 | 2 | 5 | 110,983 (110,732–112,061) | 73,866 | 40.8/70.3 | 8,194/1 | 0 | 8.40 / 13.00 | 0 |
| `single_fd_nh` | `copy` | `hybrid_spin` | `disjoint` | 2 | 4 | 5 | 208,263 (197,115–210,106) | 68,556 | 78.4/159.1 | 16,392/1 | 0 | 9.10 / 14.00 | 0 |
| `single_fd_nh` | `copy` | `hybrid_spin` | `disjoint` | 4 | 8 | 5 | 277,609 (273,095–285,077) | 44,035 | 174.5/565.1 | 32,840/17 | 0 | 14.00 / 22.00 | 0 |
| `single_fd_nh` | `copy` | `hybrid_spin` | `disjoint` | 8 | 16 | 5 | 147,714 (146,590–149,902) | 19,283 | 506.7/2904.2 | 87,760/25,256 | 0 | 18.00 / 1100.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `shared_random` | 4 | 8 | 5 | 241,577 (234,775–243,519) | 41,854 | 280.1/508.8 | 32,825/4 | 0 | 15.00 / 31.00 | 0 |
| `sharded_fd` | `copy` | `hybrid_spin` | `shared_random` | 8 | 16 | 5 | 166,565 (147,424–175,483) | 22,850 | 1019.2/1848.9 | 70,790/36,506 | 0 | 23.00 / 477.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `shared_random` | 4 | 4 | 5 | 475,789 (410,687–489,861) | 120,268 | 73.5/199.4 | 6/1 | 0 | 7.90 / 14.00 | 0 |
| `sigbus` | `copy` | `sigbus_inline` | `shared_random` | 8 | 8 | 5 | 550,186 (499,581–564,375) | 71,306 | 204.5/675.1 | 11/32 | 0 | 14.00 / 23.00 | 0 |

