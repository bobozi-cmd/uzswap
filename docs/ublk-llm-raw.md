# Direction C Extreme (`ublk v2` 4Q+Spin) & LLM BF16 Offloading Summary

## Suite 1a: Single-Page Swap-In (`uzswap_fault_probe`, 2.3 GHz)

| Profile | pc | N | Fault-In P50 (µs) | P90 (µs) | P99 (µs) | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_p20` | 3 | 3 | 4.80 | 5.40 | 395.00 | 0 |
| `ublk_4q_spin_lz4` | 3 | 3 | 53.00 | 54.00 | 104.00 | 0 |

## Suite 1b: 4-Thread `seq_rw` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)

| Profile | pc | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_p20` | 3 | 3 | 221,913 | 2.60 / 512.00 | 25,907 | 0 |
| `kernel_zswap_p20` | 5 | 3 | 223,372 | 2.40 / 567.00 | 6,898 | 0 |
| `ublk_4q_spin_lz4` | 3 | 3 | 204,354 | 3.10 / 290.00 | 21,113 | 0 |
| `ublk_4q_spin_lz4` | 5 | 3 | 259,719 | 2.90 / 331.00 | 8,805 | 0 |

## Suite 1b: 4-Thread `mt_zipf` (256 MiB WS / 160 MiB Cgroup, 2.3 GHz)

| Profile | pc | N | Ops/s Median | P50 / P99 (µs) | MajFlt | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_p20` | 3 | 3 | 1,015,337 | 0.30 / 12.00 | 14,561 | 0 |
| `ublk_4q_spin_lz4` | 3 | 3 | 634,145 | 0.30 / 56.00 | 10,410 | 0 |

## Suite 2: Authentic BF16 LLM Offloading (512 MiB Tensors / 320 MiB Cgroup, 4T)

- Measured BF16 Tensor Compression Ratios (100% Bit-Exact): raw LZ4 = **`1.000×`** · BF16-shuffled LZ4 = **`1.102×`** · BF16-shuffled Zstd-1 = **`1.261×`**

### LLM Workload: `kv_attn`

| Profile | N | Tokens/s Median | Effective BW (GB/s) | Step P50 / P99 (ms) | MajFlt | pswp (in/out) | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_p20` | 1 | 0.08 | 0.01 | 9790.0 / 10000.0 | 39,829 | 36,731 / 82,583 | 0 |
| `kernel_zswap_p50` | 1 | 0.10 | 0.01 | 7640.0 / 10000.0 | 41,877 | 35,144 / 81,314 | 0 |
| `ublk_4q_raw_lz4` | 3 | 5.53 | 0.69 | 170.0 / 280.0 | 105,175 | 433,159 / 129,496 | 0 |
| `ublk_4q_bf16_lz4` | 3 | 4.52 | 0.56 | 190.0 / 420.0 | 99,177 | 431,740 / 131,270 | 0 |
| `ublk_4q_bf16_zstd` | 3 | 2.61 | 0.33 | 290.0 / 810.0 | 87,337 | 437,794 / 131,217 | 0 |

### LLM Workload: `moe_gemv`

| Profile | N | Tokens/s Median | Effective BW (GB/s) | Step P50 / P99 (ms) | MajFlt | pswp (in/out) | Err |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_p20` | 1 | 0.13 | 0.01 | 1810.0 / 10000.0 | 25,518 | 15,987 / 82,667 | 0 |
| `kernel_zswap_p50` | 1 | 0.18 | 0.01 | 1740.0 / 9090.0 | 21,744 | 16,081 / 77,290 | 0 |
| `ublk_4q_raw_lz4` | 3 | 13.68 | 0.85 | 65.2 / 140.0 | 33,671 | 138,462 / 117,668 | 0 |
| `ublk_4q_bf16_lz4` | 3 | 9.70 | 0.61 | 79.3 / 240.0 | 30,639 | 137,640 / 118,676 | 0 |
| `ublk_4q_bf16_zstd` | 3 | 6.64 | 0.41 | 130.0 / 360.0 | 27,688 | 139,611 / 118,107 | 0 |

## `ublk` Daemon Compression Pool Stats

- `bf16_lz4` (Q=4, spin=50µs): stored=`262,138` pages, pool=`928.8 MiB`, **pool_ratio = `1.102×`**
- `ram_lz4` (Q=4, spin=50µs): stored=`262,144` pages, pool=`982.9 MiB`, **pool_ratio = `1.042×`**

