# N-30: Real `llama.cpp` (Qwen2.5-0.5B-Instruct) Multi-Session FP16 KV-Cache Offloading Summary

| Profile | TTFT P50 (ms) | Decode (tok/s) | 12-Turn Wall (s) | Reclaim (ms) | Peak VmSwap (MiB) | Nonzero Ratio (Pool MB) | Quantized Pages | Token Match | Exact Turns | Mean \|Δlogp\| | PPL (Δ%) |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- | ---: | ---: | ---: | ---: | ---: |
| `ram_no_swap` | 369.0 | 27.32 | 18.34 | 0 | 0.0 | 1.00× (RAM) | - | 100.0% | 12/12 | 0.0000 | 1.197 (+0.00%) |
| `kernel_zswap_lz4` | 446.1 | 24.96 | 58.54 | 24549 | 839.8 | zswap+HDD | - | 100.0% | 12/12 | 0.0000 | 1.197 (+0.00%) |
| `ublk_ram_lz4` | 475.0 | 23.84 | 21.77 | 243 | 0.0 | **1.00×** (119.9M) | 0 | 100.0% | 12/12 | 0.0000 | 1.197 (+0.00%) |
| `ublk_fp16_zstd` | 501.6 | 24.36 | 21.78 | 243 | 0.0 | **1.07×** (112.9M) | 0 | 100.0% | 12/12 | 0.0000 | 1.197 (+0.00%) |
| `ublk_kv_f16_q8` | 508.9 | 24.20 | 21.83 | 244 | 0.0 | **1.88×** (64.0M) | 37,524 | 71.2% | 6/12 | 0.0130 | 1.184 (-1.10%) |
| `ublk_kv_f16_q4` | 566.8 | 23.79 | 23.03 | 244 | 0.0 | **3.56×** (33.9M) | 35,162 | 21.2% | 0/12 | 0.1398 | 1.469 (+22.67%) |

## Sample Factual Recall (Slot 0 Turn 0: AtlasKV-9 Port & Raft Timeout)

- **`ram_no_swap`**: `The primary coordinator port of AtlasKV-9 is 7419, and the Raft election timeout is 450 milliseconds.`
- **`kernel_zswap_lz4`**: `The primary coordinator port of AtlasKV-9 is 7419, and the Raft election timeout is 450 milliseconds.`
- **`ublk_ram_lz4`**: `The primary coordinator port of AtlasKV-9 is 7419, and the Raft election timeout is 450 milliseconds.`
- **`ublk_fp16_zstd`**: `The primary coordinator port of AtlasKV-9 is 7419, and the Raft election timeout is 450 milliseconds.`
- **`ublk_kv_f16_q8`**: `The primary coordinator port of AtlasKV-9 is 7419, and the Raft election timeout is 450 milliseconds.`
- **`ublk_kv_f16_q4`**: `The primary coordinator port of AtlasKV-9 is 7419. The default Raft election timeout of AtlasKV-9 is 450`
