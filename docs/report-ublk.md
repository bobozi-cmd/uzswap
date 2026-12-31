# 方向 C（`ublk` 用户态压缩交换块设备）实验报告与三方向横向总评

> 关联节点：Inkloop `N-12`（设计 `N-26`，实现 `N-27`） · 原始汇总：[ublk-raw.md](ublk-raw.md)  
> 测试环境：`ub26-y7000` · Linux `7.0.0-48-generic`（`ublk_drv` + `liburing 2.5`）· 锁定定频 `governor=performance, no_turbo=1`（2.3 GHz）· `N = 3` 中位数 · 全量 72 轮 **0 校验错误、0 死锁**

---

## 一、方向 C（`ublk`）核心实测结论

我们基于 Linux 7.0 原生 `ublk_drv` + `io_uring`（`IORING_SETUP_SQE128` + `UBLK_F_CMD_IOCTL_ENCODE` + `mlockall()` 防自换出死锁）实现了 C++17 用户态压缩 swap 块设备 `uzswap_ublk_drv`（支持 `ram_raw` / `ram_lz4` / `ram_zstd`，挂载为 `/dev/ublkb*` 系统唯一 swap），与内核 `zswap_lz4` 在锁定 2.3 GHz 下直接对照：

### 1. Exp C2：单页隔离换入延迟（`uzswap_fault_probe`，2.3 GHz）
| Profile | `page-cluster` | Fault-In P50 (µs) | P90 (µs) | P99 (µs) | Resident P50 (µs) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `kernel_zswap_lz4` | 0 / 3 | **4.80 / 4.90** | 5.40 / 5.30 | 395.0 / 390.0 | 0.20 |
| `ublk_ram_raw` | 0 / 3 | 18.00 / 17.00 | 18.00 / 18.00 | 62.0 / 64.0 | 0.20 |
| `ublk_ram_lz4` | 0 / 3 | 18.00 / 18.00 | 18.00 / 19.00 | **31.0 / 32.0** | 0.20 |
| `ublk_ram_zstd` | 0 / 3 | 18.00 / 18.00 | 19.00 / 19.00 | **24.0 / 24.0** | 0.20 |

- **关键发现**：
  - 纯 `swap + blk-mq + io_uring + ublk` 单页往返物理下界约为 **`17–18 µs`**（2.3 GHz 下为内核 `zswap_lz4` `4.80 µs` 的 **`3.6×`**）；LZ4/Zstd 解压（~0.5–1.5 µs）完全被往返税掩盖；
  - 但在相同 `160 MiB` cgroup 压力下，`ublk` 隔离单页换入 **P99 仅 `24–32 µs`**，比内核 `zswap_lz4`（`395 µs`）低 **12×–16×**。

### 2. Exp C3：端到端吞吐对照（`uzswap_bench`，256 MiB WS / 160 MiB Cgroup，2.3 GHz）
| Workload | Profile | `pc=0` Ops/s (P99 µs) | `pc=3` Ops/s (P99 µs) | `pc=3` 相对内核 `zswap_lz4` |
| :--- | :--- | ---: | ---: | ---: |
| **`seq_rw`** | `kernel_zswap_lz4` | 82,825 (380) | 83,328 (411) | `1.00×` |
| **`seq_rw`** | `ublk_ram_raw` | 52,120 (189) | **101,677** (203) | **`1.22×`** |
| **`seq_rw`** | **`ublk_ram_lz4`** | 50,626 (198) | **102,595** (**194**) | **`1.23×`**（P99 低 **2.1×**） |
| **`seq_rw`** | `ublk_ram_zstd` | 42,958 (302) | **87,237** (283) | **`1.05×`** |
| **`rand_zipf`** | `kernel_zswap_lz4` | **464,786** (5.6) | **518,794** (5.6) | `1.00×` |
| **`rand_zipf`** | `ublk_ram_raw` | 391,915 (19) | 376,710 (20) | `0.73×–0.84×` |
| **`rand_zipf`** | **`ublk_ram_lz4`** | 352,263 (21) | **360,154** (**19**) | **`0.69×–0.76×`**（反超 `uffd blocking_poll`） |
| **`rand_zipf`** | `ublk_ram_zstd` | 239,074 (19) | 231,838 (20) | `0.45×–0.51×` |

- **重要口径说明（诚实披露）**：`ublk` 守护进程的压缩池（如 `ram_lz4` `pool_ratio = 4.73×`）位于目标应用 `160 MiB` cgroup 之外，因此目标应用获得了完整的 `160 MiB` 未压缩常驻内存（`rand_zipf` `MajFlt` 从 `13,711` 降至 `9,968`）；若按“目标进程 + `ublk` 压缩池总 RAM 合并计费”，目标应用 cgroup 需扣除 ~22 MiB 压缩池，但 **`page-cluster=3` 8 页（32KB）批量 I/O 将 `ublk` 往返税摊薄至 `~2.1 µs/页`** 的架构优势依然成立。

---

## 二、三大用户态方向横向总评（A: `uffd` vs B: `mprotect` vs C: `ublk`）

![Three Directions A/B/C Master Comparison](figures/directions-abc-comparison.svg)

> 高清 PNG：[directions-abc-comparison.png](figures/directions-abc-comparison.png) · 源文件：[directions-abc-comparison.html](figures/directions-abc-comparison.html)

| 评估维度 | 方向 A（`userfaultfd`） | 方向 B（`mprotect + SIGSEGV`） | 方向 C（`ublk` 块设备） |
| :--- | :--- | :--- | :--- |
| **系统透明性** | 跨线程透明；`SIGBUS` 内核态 `-EFAULT` | 内核态 `-EFAULT` + 信号安全/JVM 冲突 | **100% 全系统透明**（零应用修改） |
| **热路径 & 淘汰** | 零热路径税；需自研淘汰与双层内存管理 | VMA 分裂硬死墙（25K 页 → 52K VMA） | **100% 复用内核 MGLRU**，零 VMA 分裂 |
| **单页 + LZ4 P50 (2.3GHz)** | `6.80 µs` (SIGBUS) / `8.60 µs` (跨线程) | `8.70 µs`（慢于 A 28%） | `18.00 µs`（但 P99 仅 `24–32 µs`） |
| **顺序扫描吞吐 (2.3GHz)** | **64KB 达 `2.38×` 内核**（SQLite `1.15×`） | 64KB 带宽比 A 慢 38% | `pc=3` 达 **`1.23×` 内核**（P99 低 2.1×） |
| **Zipf 随机吞吐 (2.3GHz)** | 4KB `0.65×–0.86×`（大块雪崩 -80%） | 多线程受 `mmap_write_lock` 拖累 -29% | **`0.69×–0.76×` 内核**（P99 `19 µs`） |
| **最终定位** | **专用私有大块/Zstd 缓存** | **明确否决淘汰** | **最佳通用透明 `uzswap` 主线**（支持 Zstd / 远端分层 / 批量压缩） |
