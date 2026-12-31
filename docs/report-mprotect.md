# 方向 B（`mprotect + SIGSEGV`）开销解剖实验报告与最终结论

> 关联节点：Inkloop `N-11`（设计 `N-24`，实现 `N-25`） · 原始汇总：[mprotect-raw.md](mprotect-raw.md)  
> 测试环境：`ub26-y7000` · Linux `7.0.0-48-generic` · 锁定定频 `governor=performance, no_turbo=1`（2.3 GHz）· `N = 3` 中位数 · 0 校验错误（与 `uffd-v5` 完全同频同机对照）

---

## 一、最终结论（Executive Verdict）

**方向 B（`mprotect(PROT_NONE) + SIGSEGV`）在所有维度上均被方向 A（`userfaultfd`）严格支配（Strictly Dominated），且存在不可逾越的 VMA 分裂硬墙（`vm.max_map_count`），不具备继续工程投入的价值，直接否决收口。**

| 对比维度（2.3 GHz 定频同机） | 方向 B (`mprotect + SIGSEGV`) | 方向 A (`uffd SIGBUS / COPY`) | 胜出方与差距 |
| :--- | ---: | ---: | :--- |
| **Exp B1 单页 + LZ4 P50** | `8.70 µs` (`T_resolve = 4.80 µs`) | `6.80 µs` (`sigbus_copy_lz4`) | **方向 A 快 28%**（`mprotect` 改 VMA + 触发二次 demand-zero 缺页） |
| **Exp B2 25K 离散页 VMA 数** | **`52,100` VMAs**（逼近 65,530 上限） | **`~35` VMAs**（零 VMA 分裂） | **方向 B 存在 ~125 MiB 离散页硬死墙**（`ENOMEM`） |
| **Exp B2 换出单页延迟** | `6.20 µs/页` | `2.43 µs/页`（`madvise` 1T） | **方向 A 快 2.5×** |
| **Exp B3 8T 并发吞吐 / P50** | `356K faults/s` / `23.0 µs` | `504K faults/s` / `14.0 µs` | **方向 A 快 42%**（`mprotect` 独占 `mmap_write_lock`） |
| **Exp B4 64KB + LZ4 带宽** | `1,277 MB/s` (`50.0 µs` 首字节) | `2,075 MB/s` (`30.0 µs` 首字节) | **方向 A 快 62%**（16 次逐页 demand-zero vs 单次 `UFFDIO_COPY`） |
| **透明性与信号安全** | 内核态访问 `-EFAULT` + 信号死锁 + JVM/ASan 冲突 | 跨线程 `uffd` 无此问题；仅 `SIGBUS` 同受限 | **方向 A 跨线程模式完胜** |

---

## 二、核心实测数据明细（`mprotect-v1`，`N=3` 中位数）

### 2.1 Exp B1：单页 `SIGSEGV + mprotect` 三段拆解
| Mode | Total P50 (µs) | With-Verify P50 (µs) | P99 (µs) | T_notify | T_resolve | T_resume |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `memcpy` | 8.60 | 8.70 | 14.00 | 2.60 | 4.70 | 1.50 |
| `lz4` | 8.70 | 8.70 | 13.00 | 2.60 | 4.80 | 1.50 |

### 2.2 Exp B2：VMA 分裂墙与 `/proc/self/maps` 爆炸
| Target Split VMAs | Actual Process VMAs | Evict `mprotect` P50/P99 (µs) | Fault `SIGSEGV` P50/P99 (µs) |
| ---: | ---: | ---: | ---: |
| 1 | 2,103 | 6.10 / 17.00 | 9.90 / 16.00 |
| 5,000 | 12,100 | 6.10 / 13.00 | 11.00 / 18.00 |
| 15,000 | 32,100 | 6.20 / 13.00 | 11.00 / 20.00 |
| **25,000** | **52,100** | 6.20 / 13.00 | 11.00 / 17.00 |

### 2.3 Exp B3：多线程并发缺页（`mmap_write_lock` 争用）
| Threads | Faults/s | Faults/CPU-s | CPU U/S (ms) | P50 / P99 (µs) |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 111,333 | 112,657 | 12.2 / 24.4 | 8.70 / 14.00 |
| 2 | 210,626 | 105,695 | 27.8 / 49.7 | 9.20 / 14.00 |
| 4 | 330,774 | 89,673 | 53.2 / 118.8 | 9.70 / 21.00 |
| 8 | 356,186 | 45,383 | 132.0 / 594.9 | 23.00 / 32.00 |

### 2.4 Exp B4：固定 64 MiB 多页块 + LZ4 恢复
| Chunk | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) |
| :--- | ---: | ---: | ---: | ---: |
| 1 (4KB) | 4.741× | 8.70 / 14.00 | 8.70 | 435.8 |
| 4 (16KB) | 5.663× | 17.00 / 22.00 | 4.25 | 916.4 |
| 16 (64KB) | 5.958× | 50.00 / 55.00 | 3.12 | 1,277.3 |
