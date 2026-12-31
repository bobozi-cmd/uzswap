# N-10 方向 A（userfaultfd）前置实验方案：uffd 额外开销解剖

> 关联需求：Inkloop `N-10`（方向 A：userfaultfd）  
> 目标分支：`remake-main`  
> 语言标准：C++17（`-std=c++17`）  
> 实验环境：`ub26-y7000`（Linux 7.0.0-48-generic，`pokey-uzswap-run`，已实测 `uffd features=0x1ffff`，原生支持 `UFFDIO_MOVE` / `WP_ASYNC` / `SIGBUS`）

---

## 一、实验目标与对照标尺

在动手写完整的 `uffd` 用户态 `zswap` 引擎之前，必须先**剥离压缩池和淘汰策略的干扰，精准测出引入 `userfaultfd` 本身在页生命周期各个环节带来的“固定税”**。

基于 `N-09`（`baseline-v3`，`N=5`）已在同一台 `ub26-y7000` 上测出的内核标尺：
- **驻留页访问**：`P50 = 0.20 µs`、`P99 = 0.40–0.50 µs`；
- **内核 `zswap` 隔离单页换入**（`mincore` 校验，`pswpin = 0`）：
  - `zswap_lz4`：**P50 = 3.10 µs / P90 = 3.50 µs / P99 = 203 µs**；
  - `zswap_lzo`：**P50 = 3.30 µs / P90 = 3.60 µs / P99 = 198 µs**；
  - `zswap_zstd`：**P50 = 3.80 µs / P90 = 4.50 µs / P99 = 785 µs**。

本实验的核心问题是：**纯 `uffd` 机制税到底是多少微秒？花在哪个子环节？通过哪些 Linux 7.0 特性（`UFFDIO_MOVE` / `HybridSpin` / `SIGBUS` / 多页块）能压到多少？**

---

## 二、五组正交开销解剖实验（Exp A1 – Exp A5）

### Exp A1：注册开销与驻留热路径零开销验证（Registration & Resident Tax）
- **目的**：验证引入 `uffd` 对“不缺页的热数据”是否产生额外税。
- **测试项**：
  1. `UFFDIO_REGISTER` / `UFFDIO_UNREGISTER` 耗时：单次注册 `512 MiB` 连续区域 vs 分 128 次注册 `4 MiB` 区域；
  2. 驻留页访问对照：对已填充且 `mincore()` 验证全驻留（`majflt == 0`）的 `512 MiB` 区域，对比：
     - 未注册 `MmapRegion`；
     - 注册 `UFFDIO_REGISTER_MODE_MISSING`；
     - 注册 `MODE_MISSING | MODE_WP`（开启 `UFFD_FEATURE_WP_ASYNC`），分别测纯读与含写（首次写保护开销 vs 后续写）。
- **产出**：确认热路径零衰减（或量化 `WP_ASYNC` 写保护首写税）。

### Exp A2：单页缺页恢复纯机制税拆解（Trap → Notify → Resolve → Resume）
- **目的**：在**不做任何压缩**的前提下，精准拆解单次 4KB 缺页每一微秒的去向，并与内核 `zswap_lz4`（`3.10 µs` P50）直接比对。
- **实验矩阵（恢复原语 × 事件等待模式）**：
  - **恢复原语（4 种）**：
    1. `UFFDIO_ZEROPAGE`（纯缺页陷入 + 装零页，测跨线程下界）；
    2. `UFFDIO_COPY`（4KB 拷贝 + 内核页分配）；
    3. `UFFDIO_MOVE`（Linux 7.0 零拷贝 PTE 原子移交，源页为预分配页对齐匿名页）；
    4. `UFFD_FEATURE_SIGBUS` + `UFFDIO_COPY` / `UFFDIO_MOVE`（同线程信号原地处理，消除跨线程唤醒）。
  - **事件等待与绑核策略（3 种，仅跨线程模式）**：
    1. `blocking_poll`：标准 `poll()` + `read()`；
    2. `hybrid_spin`：非阻塞 `read()` 自旋 `100 µs` 后退化 `poll()`；
    3. `busy_poll_pinned`：handler 与业务线程分别绑独立物理核（如 core 0 / core 1）纯非阻塞自旋，测物理下界。
- **四段细粒度打点**（跨线程模式下用单调时钟 `CLOCK_MONOTONIC_RAW` / `steady_clock` 共享槽记录）：
  - `T_total = t3 - t0`（业务线程端到端单次缺页耗时）；
  - `T_notify = t1 - t0`（硬件 `#PF` → 内核入队 → handler `read()` 拿到 `uffd_msg`）；
  - `T_resolve = t2 - t1`（handler 执行 `ioctl(UFFDIO_COPY / MOVE / ZEROPAGE)` 耗时）；
  - `T_resume = t3 - t2`（内核唤醒业务线程 → 业务线程恢复执行）。

### Exp A3：多页块（Multi-Page Chunk）批量恢复与 LZ4 叠加拐点测试
- **目的**：量化 `design-v1.md` 中的 **Insight 1**——一次缺页批量恢复多页能否把单页均摊成本压到内核 `zswap_lz4`（`3.10 µs/页`）以下？
- **测试项**：
  - `chunk_pages ∈ {1 (4KB), 2 (8KB), 4 (16KB), 8 (32KB), 16 (64KB)}`；
  - 对每个 `chunk_pages` 分别测：
    1. **纯机制**：单次 `UFFDIO_COPY` / `UFFDIO_MOVE` 恢复整块，计算 **均摊单页延迟 `T_total / chunk_pages`** 与 **有效吞吐（MB/s）**；
    2. **叠加真实 LZ4 解压**（使用 `N-09` 校准的 `high` 4.74× 数据集）：测 `uffd 恢复 + LZ4 解压整块` 的均摊单页延迟，以及 4KB → 64KB 的真实压缩比变化。
- **产出**：画出“Chunk 大小 vs 单页均摊延迟”曲线，找到打平/超越 `3.10 µs/页` 的精确拐点。

### Exp A4：换出释放（`madvise` + TLB Shootdown）与冷热扫描（`PAGEMAP_SCAN`）税
- **目的**：换入快还不够，必须量化**换出路径**与**冷热追踪路径**的用户态额外税。
- **测试项**：
  1. **`madvise(MADV_DONTNEED)` 批量释放开销**：释放 `4KB / 16KB / 64KB / 256KB / 1MB` 连续页的单页均摊耗时，对比 **1 线程（无 IPI）vs 4 / 8 活跃工作线程（多核 TLB Shootdown IPI）**；
  2. **冷热页批量追踪开销**：在 `512 MiB`（`131,072` 页）区域上，测 `UFFD_FEATURE_WP_ASYNC` + `ioctl(PAGEMAP_SCAN)` 扫描并清零脏/写位的全量耗时（ms / 131K 页，以及 µs / 千页），评估扫描频率对业务线程的影响。

### Exp A5：多线程并发缺页扩展性（Handler 排队与分片税）
- **目的**：评估多线程并发触发缺页时 `uffd` 的扩展性瓶颈（对标 `baseline-v3` 的 `mt_zipf 4T/8T`）。
- **测试项**：1 / 2 / 4 / 8 个业务线程并发触发已 `MADV_DONTNEED` 的页面缺页，对比 4 种调度拓扑：
  1. **单 `uffd` fd + 1 handler 线程**；
  2. **单 `uffd` fd + N handler 线程**（多线程共享读同一 `uffd`）；
  3. **多 `uffd` fd 分片**（地址空间按 shard 拆分为 K 个子区域，各配独立 `uffd` + 独立 handler）；
  4. **`UFFD_FEATURE_SIGBUS` 同线程并发**（无中心 handler 排队，测并发信号处理上限）。
- **产出**：各拓扑在 1/2/4/8 线程下的聚合缺页吞吐（faults/s）与 P50/P99 延迟。

---

## 三、方法论与工程约束（沿用 `N-09` 严格口径）

1. **纯净实验口径**：
   - 沿用 `StartGate` 两段计时边界（`t0` 前零提前执行）；
   - 每次缺页测试前用 `MADV_DONTNEED` + `mincore()` 校验目标页确实处于非驻留状态，并在恢复后验证 `verify_page()` 数据完整性（`0` 校验错误）；
   - 使用固定内存 `LatencyHistogram`，每组独立重复 `N = 5` 次，报告中位数与 Min–Max；
   - 完整 `config_fingerprint` + `manifest.txt` 隔离汇总。
2. **代码形态（轻量可复用）**：
   - 复用 `uzswap` 仓库 `remake-main` 的 CMake（C++17）工程与 `bench/` 公共组件（`data_pattern.h`、`latency_histogram.h`、`sync_barrier.h`）；
   - 新增独立探针可执行程序 `uzswap_uffd_probe`（`bench/uffd_probe.cc`）与编排脚本 `bench/run_uffd_overhead.sh`；
   - 不提前写重型引擎，等 Exp A1–A5 拿到真实微秒级拆解报告后，再基于数据决定方向 A 完整原型的架构选型（跨线程 vs `SIGBUS`、单 fd vs 分片、`COPY` vs `MOVE`、默认 chunk 大小）。
