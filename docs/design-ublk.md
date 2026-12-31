# 方向 C（`ublk` 用户态压缩交换块设备）实验设计

> 关联节点：Inkloop `N-12`（方向 C：ublk）  
> 核心目标：基于 Linux 7.0 原生 `ublk_drv`（`io_uring` 用户态块设备）实现轻量 C++17 用户态压缩 swap 后端 `uzswap_ublk_drv`（`/dev/ublkb0` + `mkswap` + `swapon`），在**全系统透明、100% 复用内核 MGLRU、零用户态双层内存税**的前提下，与内核 `zswap_lz4` 进行同口径单页延迟与端到端轨迹对比。

## 为什么 `ublk` 是最具潜力的通用透明路线？
1. **彻底消除方向 A/B 的结构性缺陷**：不劫持页表、不分裂 VMA、无 `SIGBUS`/`SIGSEGV` 信号安全与 `-EFAULT` 限制，任何进程与内核 syscall 完全透明；
2. **彻底消除 N-22 暴露的用户态双层内存税**：目标进程独占其 `cgroup memory.max` 全部用于未压缩常驻页，淘汰决策 100% 复用内核 MGLRU，`ublk` 守护进程在独立 `mlockall()` 内存空间内专职做批量压缩/解压（支持 LZ4、Zstd 及未来异构分级）。

## 实验矩阵（Exp C1 – Exp C3）

1. **Exp C1（`uzswap_ublk_drv` 极简无死锁用户态压缩块设备实现）**：
   - 基于 Linux `ublk_cmd.h` + `liburing` 实现多线程/多队列用户态块设备，启动时调用 `mlockall(MCL_CURRENT | MCL_FUTURE)` 防止 swap-on-self 死锁；
   - 支持三种后端模式：
     - `ram_raw`（无压缩内存块设备，量化纯 `swap + blk-mq + io_uring + ublk` 往返物理下界）；
     - `ram_lz4`（按 4KB 页/请求块 LZ4 实时压缩，同口径对标内核 `zswap_lz4`）；
     - `ram_zstd`（Zstd level 1 高压缩比用户态 swap）。
2. **Exp C2（单页隔离换入延迟探针 — 复用 `uzswap_fault_probe`）**：
   - 关闭内核 `zswap`，挂载 `/dev/ublkb0` 为唯一 swap 设备，使用 `N-09` 同款 `uzswap_fault_probe` 在锁定定频（2.3 GHz）下测出 `ublk_raw` / `ublk_lz4` / `ublk_zstd` vs 内核 `zswap_lz4` 的单页换入 P50 / P90 / P99。
3. **Exp C3（同轨迹同预算端到端对照 — 复用 `uzswap_a6_bench`）**：
   - 复用 Exp A6 的 `seq_scan` / `block_16k` / `rand_zipf`（256 MiB WS，160 MiB 内存压力），对比内核 `zswap_lz4` vs `ublk_raw` / `ublk_lz4` / `ublk_zstd`（分别测 `vm.page-cluster=0` 与 `=3`，检验内核多页 I/O 合并能否摊薄 `blk-mq + io_uring` 往返税！）。
