# `uzswap` 内核基线性能评测报告（v3 · 校准稳态口径）

> 关联需求：Inkloop `N-09`（实现节点 `N-14`，PR [#2](https://github.com/bobozi-cmd/uzswap/pull/2)）  
> 修订说明：针对 PR #2 两轮评审意见一次性完成全部校准并重测 **`baseline-v3`**（`N = 5` 独立重复）：
> - **P0-1**：4 轮 cycle-walking Feistel 双射 Zipf 置换（`131,072` 页 0 碰撞）+ 分离选页/读写/Zipf 独立随机流；
> - **P0-2**：两段 `StartGate` 计时闸门（单测验证 `t0` 之前已完成操作数为 `0`）、1 轮预热（`131,072 ops`）+ 2 轮稳态测量（`262,144 ops`）、同组一致操作数、完整配置指纹（含 `SWAP_TOTAL_MB` / `ZSWAP_MAX_POOL_PERCENT` / 二进制 SHA256）及 `summarize.py` 严格拒绝混配与重复轮次；
> - **P0-3**：校准数据集 LZ4 原始压缩比（`high` `4.74×`、`medium` `2.02×`、`incompressible` `1.00×`），全量 `zswap_*` 组均记录**同一时刻配对采样**的 `(peak_pool_total_size, stored_pages_at_peak_pool)`；
> - **P0-4**：`uzswap_fault_probe` 预触碰自身元数据并预热代码路径，驻留与缺页两组均在每次访问前复查 `mincore()`，15/15 轮实测 **`resident_probe.majflt == 0`（`5/5` 有效）** 且 **`fault_in_probe.majflt == samples`**。

---

## 一、实验平台（Testbed）与测试口径

| 维度 | 配置详情 |
| :--- | :--- |
| **宿主机** | `ub26-y7000`（物理机 x86_64） |
| **CPU** | Intel(R) Core(TM) i5-8300H @ 2.30GHz（4 核 8 线程，最高睿频 4.00 GHz） |
| **缓存层级** | L1d 128 KiB (4×32 KiB) · L2 1 MiB (4×256 KiB) · L3 8 MiB (共享) |
| **物理内存** | 22 GiB RAM（单 NUMA 节点 `node0`） |
| **Swap 后端** | 8.0 GiB `/swap.img`，位于 `sda3`（`WDC WD20SPZX-08UA7` 机械硬盘，`ROTA=1`） |
| **操作系统与内核** | Ubuntu 26.04.1 LTS · `Linux 7.0.0-48-generic #48-Ubuntu SMP PREEMPT_DYNAMIC` |
| **容器与隔离** | Docker 29.1.3（cgroup v2，`mem=true, swap=true`），每组用例独立临时容器 `--memory=320m --memory-swap=2048m` |
| **编译工具链** | `pokeymans-base/ubuntu24-cpp17:latest`（GCC 13.3.0，`-std=c++17 -O3 -Wall -Wextra -Wpedantic`） |
| **稳态口径** | 工作集 `512 MiB`（`131,072` 页）；线程与 Zipf 初始化完全移出计时；先执行 `131,072 ops`（1 轮）无计时预热，主线程通过 `StartGate` 在记录 `getrusage` 与 `t0` 后统一放行，测量 `262,144 ops`（2 轮）；每组 **`N = 5`** 次独立重复，报告**中位数（Min–Max）** |
| **数据集与池压缩比** | `high` 全量 131,072 页 LZ4 原始压缩比 **`4.74×`**（`medium` `2.02×`、`incompressible` `1.00×`）；运行期配对采样 `zswap` 有效池压缩比依负载在 **`3.48×–4.67×`** 之间（峰值池占用 `52.6–70.9 MiB`） |

> **测试范围约定**：实验机 `/swap.img` 为机械硬盘（早期探索测得随机换页 ~330–1,550 ops/s、P99 达 13–64 ms），常规矩阵默认聚焦 **`native_ram`** vs **内核 `zswap`（`lz4` / `lzo` / `zstd`）**。

---

## 二、核心结论（Key Conclusions）

1. **隔离单页驻留 vs 缺页换入延迟（`uzswap_fault_probe`，`N=5`，`5/5` 全有效）**：
   - **驻留页命中（`Res Valid = 5/5`，`Res MajFlt = 0`，`4,096` 样本）**：`P50 = 0.20 µs`、`P99 = 0.40–0.50 µs`；
   - **非驻留单页 `zswap` 换入（`Fault MajFlt == Fault Samples`，`pswpin = 0`，计时包含 `verify_page()` 校验及 cgroup 压力下可能发生的内核同步回收）**：
     - **`zswap_lz4`**：`P50 = 3.10 µs`、`P90 = 3.50 µs`、`P99 = 203.00 µs`、`P99.9 = 211.00 µs`；
     - **`zswap_lzo`**：`P50 = 3.30 µs`、`P90 = 3.60 µs`、`P99 = 198.00 µs`、`P99.9 = 207.00 µs`；
     - **`zswap_zstd`**：`P50 = 3.80 µs`、`P90 = 4.50 µs`、`P99 = 785.00 µs`、`P99.9 = 799.00 µs`。
   - **对 `uzswap` 的标尺意义**：常规单页换入在 **3.1–3.8 µs（P50）/ 3.5–4.5 µs（P90）**，而 P99 存在 **~200 µs（Zstd ~785 µs）长尾**（具体根因待后续 `perf`/tracepoint 验证）。
2. **稳态应用页访问吞吐与端到端延迟（`uzswap_bench`，`N=5` 中位数）**：
   - `rand_uniform (1T)`：`zswap_lz4` **232.8K ops/s**、`zswap_lzo` **231.3K ops/s**、`zswap_zstd` **92.7K ops/s**（对比 `native_ram` 5.22M ops/s）；
   - `rand_zipf (1T, α=0.99)`：`zswap_lz4` **838.8K ops/s**、`zswap_lzo` **797.7K ops/s**、`zswap_zstd` **401.9K ops/s**（App P99 = 3.7–4.6 µs，对比 `native_ram` 4.59M ops/s）；
   - `mt_zipf (8T, α=0.99)`：`zswap_lzo` **2.44M ops/s**、`zswap_lz4` **2.37M ops/s**、`zswap_zstd` **1.20M ops/s**（相对单线程扩展 **2.8–3.1×**，对比 `native_ram` 17.71M ops/s）；
   - `seq_read (1T)`：`zswap_lz4` **153.5K ops/s（600 MB/s）**、`zswap_lzo` **148.9K ops/s**、`zswap_zstd` **43.9K ops/s**，吞吐约为 `rand_uniform` 的 66%，App P99 达 **189 µs**（Zstd **952 µs**）——长尾根因暂标为待 `perf` 剖析验证的假设，同时是用户态多页块联合压缩与异步回收的重点观察场景。
3. **数据集原始压缩比 vs 运行期配对池压缩比**：
   - 同一份 `high` 数据集（LZ4 原始压缩比 `4.74×`），在 `seq_read` 与 `rand_zipf` 下的运行期配对池压缩比为 **`4.45×–4.67×`**（峰值池 `52.6–55.2 MiB`），在高频随机写入/换入的 `rand_uniform` 下为 **`3.48×–3.63×`**（峰值池 `67.5–70.9 MiB`）；后续评测用户态压缩池时将按同样配对口径对比。

---

## 三、性能可视化图表

### 图 1：稳态应用吞吐对比（`baseline-v3`，5 次重复中位数，Log10 Scale）
![Calibrated Kernel zswap Throughput Baseline](figures/baseline-throughput.svg)

> 高清 PNG：[baseline-throughput.png](figures/baseline-throughput.png) · 源文件：[baseline-throughput.html](figures/baseline-throughput.html)

### 图 2：隔离单页缺页换入延迟（`5/5` 有效，`Res MajFlt = 0`）与端到端应用 P99 延迟
![Isolated Single-Page Fault Latency & App P99](figures/baseline-latency-cliff.svg)

> 高清 PNG：[baseline-latency-cliff.png](figures/baseline-latency-cliff.png) · 源文件：[baseline-latency-cliff.html](figures/baseline-latency-cliff.html)

---

## 四、稳态基线实测明细（`baseline-v3`，`N=5` 独立重复，0 校验错误）

### 4.1 应用页访问吞吐、端到端延迟与运行期配对池占用（`high`，`512 MiB` / `320 MiB`）

> 延迟列为**端到端应用页访问延迟（`app_op_latency_us`）**，包含驻留命中、分片锁等待、校验、写入及缺页；单页缺页延迟见 4.2 节。

| Workload | Pattern | T | Profile | Mem | N | Ops | Elapsed (ms) | Ops/s Median (Min–Max) | App P50 (µs) | App P99 (µs) | App P99.9 (µs) | MajFlt | zswpin | pswpin | Peak Pool (MiB) | Paired Pool Ratio | Err |
| :--- | :--- | ---: | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `seq_read` | high | 1 | `native_ram` | unlimited | 5 | 262,144 | 40.3 | 6,509,552 (6,470,398–6,808,970) | 0.20 | 0.50 | 0.60 | 0 | 0 | 0 | - | - | 0 |
| `seq_read` | high | 1 | `zswap_lz4` | 320MiB | 5 | 262,144 | 1,707.6 | 153,514 (152,065–156,842) | 1.20 | 189.00 | 267.00 | 33,106 | 393,293 | 0 | 53.8 | 4.58× | 0 |
| `seq_read` | high | 1 | `zswap_lzo` | 320MiB | 5 | 262,144 | 1,760.4 | 148,908 (146,281–154,948) | 1.20 | 189.00 | 472.00 | 33,106 | 393,297 | 0 | 53.8 | 4.58× | 0 |
| `seq_read` | high | 1 | `zswap_zstd` | 320MiB | 5 | 262,144 | 5,975.4 | 43,871 (42,946–48,507) | 1.20 | 952.00 | 2,000.00 | 33,103 | 393,297 | 0 | 52.6 | 4.67× | 0 |
| `rand_uniform` | high | 1 | `native_ram` | unlimited | 5 | 262,144 | 50.2 | 5,220,389 (5,207,356–5,233,668) | 0.20 | 0.50 | 0.60 | 0 | 0 | 0 | - | - | 0 |
| `rand_uniform` | high | 1 | `zswap_lz4` | 320MiB | 5 | 262,144 | 1,126.0 | 232,813 (221,300–233,582) | 0.70 | 163.00 | 368.00 | 126,021 | 189,677 | 0 | 68.9 | 3.57× | 0 |
| `rand_uniform` | high | 1 | `zswap_lzo` | 320MiB | 5 | 262,144 | 1,133.1 | 231,348 (220,809–234,489) | 0.70 | 157.00 | 355.00 | 126,118 | 190,062 | 0 | 70.9 | 3.48× | 0 |
| `rand_uniform` | high | 1 | `zswap_zstd` | 320MiB | 5 | 262,144 | 2,829.3 | 92,654 (91,245–93,526) | 0.70 | 585.00 | 1,300.00 | 125,332 | 188,775 | 0 | 67.5 | 3.63× | 0 |
| `rand_zipf` | high | 1 | `native_ram` | unlimited | 5 | 262,144 | 57.1 | 4,593,919 (4,478,845–4,655,939) | 0.10 | 0.40 | 0.60 | 0 | 0 | 0 | - | - | 0 |
| `rand_zipf` | high | 1 | `zswap_lz4` | 320MiB | 5 | 262,144 | 312.5 | 838,768 (784,054–844,475) | 0.20 | 3.70 | 458.00 | 26,130 | 44,125 | 0 | 55.1 | 4.47× | 0 |
| `rand_zipf` | high | 1 | `zswap_lzo` | 320MiB | 5 | 262,144 | 328.6 | 797,719 (757,075–841,920) | 0.20 | 3.90 | 450.00 | 26,299 | 44,336 | 0 | 55.2 | 4.45× | 0 |
| `rand_zipf` | high | 1 | `zswap_zstd` | 320MiB | 5 | 262,144 | 652.2 | 401,945 (383,807–402,837) | 0.20 | 4.60 | 1,300.00 | 25,890 | 43,773 | 0 | 53.7 | 4.56× | 0 |
| `mt_zipf` | high | 4 | `native_ram` | unlimited | 5 | 262,144 | 18.6 | 14,062,035 (12,041,203–14,627,463) | 0.20 | 0.60 | 1.60 | 0 | 0 | 0 | - | - | 0 |
| `mt_zipf` | high | 4 | `zswap_lz4` | 320MiB | 5 | 262,144 | 156.1 | 1,679,066 (1,567,180–1,723,359) | 0.20 | 6.90 | 423.00 | 27,526 | 45,499 | 0 | 56.2 | 4.37× | 0 |
| `mt_zipf` | high | 4 | `zswap_lzo` | 320MiB | 5 | 262,144 | 160.7 | 1,631,283 (1,625,103–1,711,264) | 0.20 | 7.00 | 393.00 | 27,524 | 45,613 | 0 | 56.2 | 4.37× | 0 |
| `mt_zipf` | high | 4 | `zswap_zstd` | 320MiB | 5 | 262,144 | 293.6 | 892,808 (838,858–945,335) | 0.20 | 7.50 | 1,300.00 | 27,366 | 45,126 | 0 | 55.0 | 4.44× | 0 |
| `mt_zipf` | high | 8 | `native_ram` | unlimited | 5 | 262,144 | 14.8 | 17,709,801 (16,651,657–19,829,784) | 0.20 | 1.20 | 2.40 | 0 | 0 | 0 | - | - | 0 |
| `mt_zipf` | high | 8 | `zswap_lz4` | 320MiB | 5 | 262,144 | 110.6 | 2,370,172 (2,141,828–2,562,116) | 0.20 | 9.10 | 479.00 | 28,022 | 45,911 | 0 | 56.7 | 4.36× | 0 |
| `mt_zipf` | high | 8 | `zswap_lzo` | 320MiB | 5 | 262,144 | 107.2 | 2,444,360 (2,222,101–2,730,032) | 0.20 | 9.60 | 474.00 | 28,290 | 46,382 | 0 | 57.4 | 4.31× | 0 |
| `mt_zipf` | high | 8 | `zswap_zstd` | 320MiB | 5 | 262,144 | 218.1 | 1,201,965 (1,177,382–1,238,673) | 0.20 | 9.20 | 1,400.00 | 27,666 | 45,608 | 0 | 55.2 | 4.46× | 0 |

### 4.2 隔离单页驻留 vs 缺页换入探针（`uzswap_fault_probe`，`mincore` 逐页校验，`N=5`）

> 驻留对照在每次访问前均复查 `mincore()` 且仅在 `resident_probe.majflt == 0` 时记为有效；缺页计时包含 `verify_page()` 校验及 cgroup 限额下可能触发的内核同步回收。

| Pattern | Profile | N | Res Valid | Res Samples | Res MajFlt | Res P50 (µs) | Res P99 (µs) | Fault Samples | Fault MajFlt | Fault P50 (µs) | Fault P90 (µs) | Fault P99 (µs) | Fault P99.9 (µs) | zswpin | pswpin | Err |
| :--- | :--- | ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| high | `zswap_lz4` | 5 | **5/5** | 4,096 | **0** | 0.20 | 0.40 | 3,936 | 3,936 | **3.10** | **3.50** | **203.00** | 211.00 | 4,001 | 0 | 0 |
| high | `zswap_lzo` | 5 | **5/5** | 4,096 | **0** | 0.20 | 0.50 | 3,944 | 3,944 | **3.30** | **3.60** | **198.00** | 207.00 | 4,008 | 0 | 0 |
| high | `zswap_zstd` | 5 | **5/5** | 4,096 | **0** | 0.20 | 0.40 | 3,924 | 3,924 | **3.80** | **4.50** | **785.00** | 799.00 | 3,986 | 0 | 0 |

> **附注（早期 HDD `disk_swap` 探索记录）**：`ub26-y7000` 的 `/swap.img` 位于 `WDC WD20SPZX-08UA7` 机械盘，早期探索实测随机换页约 337–655 ops/s（App P99 13.0–13.5 ms）、顺序读约 10K ops/s，仅作历史参考，不与本轮校准基线混比。
