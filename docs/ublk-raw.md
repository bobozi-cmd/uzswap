# Direction C (`ublk` Userspace Compressed Swap) Benchmark Summary

## Exp C2: Isolated Single-Page Swap-In Latency (`uzswap_fault_probe`, 2.3 GHz)

| Profile | page-cluster | N | Fault-In P50 (µs) | P90 (µs) | P99 (µs) | Resident P50 (µs) | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_lz4` | 0 | 3 | 4.80 | 5.40 | 395.00 | 0.20 | 0 |
| `kernel_zswap_lz4` | 3 | 3 | 4.90 | 5.30 | 390.00 | 0.20 | 0 |
| `ublk_ram_lz4` | 0 | 3 | 18.00 | 18.00 | 31.00 | 0.20 | 0 |
| `ublk_ram_lz4` | 3 | 3 | 18.00 | 19.00 | 32.00 | 0.20 | 0 |
| `ublk_ram_raw` | 0 | 3 | 18.00 | 18.00 | 62.00 | 0.20 | 0 |
| `ublk_ram_raw` | 3 | 3 | 17.00 | 18.00 | 64.00 | 0.20 | 0 |
| `ublk_ram_zstd` | 0 | 3 | 18.00 | 19.00 | 24.00 | 0.20 | 0 |
| `ublk_ram_zstd` | 3 | 3 | 18.00 | 19.00 | 24.00 | 0.20 | 0 |

## Exp C3: End-to-End `seq_rw` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)

| Profile | page-cluster | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_lz4` | 0 | 3 | 82,825 | 4.50 / 380.00 | 131,076 | 0 |
| `kernel_zswap_lz4` | 3 | 3 | 83,328 | 2.10 / 411.00 | 16,520 | 0 |
| `ublk_ram_lz4` | 0 | 3 | 50,626 | 18.00 / 198.00 | 110,923 | 0 |
| `ublk_ram_lz4` | 3 | 3 | 102,595 | 2.20 / 194.00 | 15,331 | 0 |
| `ublk_ram_raw` | 0 | 3 | 52,120 | 18.00 / 189.00 | 112,530 | 0 |
| `ublk_ram_raw` | 3 | 3 | 101,677 | 2.20 / 203.00 | 16,133 | 0 |
| `ublk_ram_zstd` | 0 | 3 | 42,958 | 18.00 / 302.00 | 125,834 | 0 |
| `ublk_ram_zstd` | 3 | 3 | 87,237 | 2.20 / 283.00 | 14,367 | 0 |

## Exp C3: End-to-End `rand_zipf` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)

| Profile | page-cluster | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_lz4` | 0 | 3 | 464,786 | 0.20 / 5.60 | 13,699 | 0 |
| `kernel_zswap_lz4` | 3 | 3 | 518,794 | 0.20 / 5.60 | 13,711 | 0 |
| `ublk_ram_lz4` | 0 | 3 | 352,263 | 0.20 / 21.00 | 9,995 | 0 |
| `ublk_ram_lz4` | 3 | 3 | 360,154 | 0.20 / 19.00 | 9,968 | 0 |
| `ublk_ram_raw` | 0 | 3 | 391,915 | 0.20 / 19.00 | 10,035 | 0 |
| `ublk_ram_raw` | 3 | 3 | 376,710 | 0.20 / 20.00 | 10,010 | 0 |
| `ublk_ram_zstd` | 0 | 3 | 239,074 | 0.20 / 19.00 | 12,036 | 0 |
| `ublk_ram_zstd` | 3 | 3 | 231,838 | 0.20 / 20.00 | 10,060 | 0 |

