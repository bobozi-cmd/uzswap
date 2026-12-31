# 方向 A（`userfaultfd`）极限性能探索报告：SQLite 16KB Page Cache 压测（N-22）

> 关联节点：Inkloop `N-10` → 设计 `N-22`（[design-uffd-limit-sqlite.md](design-uffd-limit-sqlite.md)）→ 实现 `N-23`  
> 完整原始数据：[n22-sqlite-raw.md](n22-sqlite-raw.md)  
> 测试环境：`ub26-y7000` · Intel i5-8300H (4C/8T) · Linux `7.0.0-48-generic` · 锁定定频 `governor=performance, no_turbo=1`（2.3 GHz）· `THP=madvise`  
> 实验口径：真实结构化 SQLite 数据库（`465.23 MiB`、`471,040` 行、`29,775` 个 `16KB` 页、含二级索引与 ~4.9× LZ4 可压缩 JSON 负载），**所有内核组与用户态组全部置于严格 `cgroup v2 memory.max = 256 MiB`** 下运行，每组独立重复 `N = 3` 次，全部 **84 轮 `PRAGMA quick_check == ok`、0 handler 错误**。

---

## 一、核心结论（Executive Summary）

本次在真实数据库引擎 SQLite 上拉满方向 A 的 4 项用户态优化（**异步高/低水位批量换出、CLOCK 近似 LRU、`UFFDIO_COPY_MODE_WP` + `PAGEMAP_SCAN` 干净页免重压、同线程 `SIGBUS` 与 Zstd 8.14× 高压缩**），在严格相同 `256 MiB` cgroup 硬预算下测清了方向 A 的真实性能上限与瓶颈：

| 负载 | 内核 `zswap_lz4 (pc=0)` | 内核 `zswap_lz4 (pc=3)` | `uffd` 最佳配置与 QPS | 相对内核 `pc=0` / `pc=3` | 核心原因 |
| :--- | ---: | ---: | :--- | ---: | :--- |
| **W1 全表扫描 (`w1_scan`)** | 268.5 QPS (P50 3.8ms) | 270.2 QPS (P50 3.7ms) | **`uffd_sigbus_lz4`: 307.5 QPS** (P50 **1.6ms**) | **`1.15×` / `1.14×`** | 93.2% 干净页免重压 + 16KB 批量恢复 + SIGBUS；受 Amdahl 定律（SQLite 解码 CPU 占 ~50%）限制 |
| **W2 区间查询 (`w2_range`)** | **2,737.5 QPS** | 2,379.1 QPS | `uffd_sigbus_lz4`: 2,277.0 QPS | `0.83×` / `0.96×` | 用户态 shadow copy + 元数据余量使常驻缓存仅 `106M`（内核约 `190M`） |
| **W3 混合 OLTP (`w3_oltp`)** | **11,250.7 QPS** | 6,027.5 QPS | `ablate_no_clean_skip`: 5,521.9 QPS | `0.49×` / `0.92×` | 20% 写入导致 `WP_ASYNC` 首写税 + shadow copy 失效率高（仅 16% 命中） |
| **W4 随机点查 (`w4_zipf`)** | **26,123.9 QPS** | 22,248.4 QPS | **`uffd_sigbus_zstd`: 22,757.4 QPS** | **`0.87×` / `1.02×`** | Zstd `8.14×` 压缩比多腾出 `+40 MiB` 常驻缓存（`144M` vs `104M`），反超默认 `pc=3`！ |

### 四大硬核发现（消融实验直接实证）

1. **异步高/低水位批量换出是唯一的全场景纯正收益**：
   - 关闭异步换出（`ablate_no_async`）后，4 类负载 QPS 全面下跌：**W1 `-19%`、W2 `-28%`、W3 `-25%`、W4 `-23%`**。将压缩与 `madvise(MADV_DONTNEED)` 移出缺页热路径是方向 A 必选设计。
2. **Shadow Copy 干净页免重压是“双刃剑”——必须按读写比例动态启用**：
   - 在只读扫描 **W1** 下，保留 shadow copy 跳过 **93.2%** 换出压缩，使 `uffd_cross_lz4`（`239.4 QPS`）比 `ablate_no_clean_skip`（`185.3 QPS`）提升 **`+29%`**（叠加 SIGBUS 提升 **`+66%`**）；
   - 但在读写混合 **W3 OLTP** 下，关闭干净页追踪的 `ablate_no_clean_skip`（**`5,522 QPS`**）反而比 `uffd_cross_lz4`（`3,978 QPS`）快 **`+39%`**！原因是全量 shadow copy 占用了 **`91 MiB`** 压缩池，把常驻未压缩缓存压到仅 `101–110 MiB`（`no_clean_skip` 为 `127–158 MiB`），同时 20% 写入既触发 `WP_ASYNC` 首写税又让 `clean_skip` 命中率跌至 `15.8%`。
3. **Zstd 高压缩比（`8.14×` vs LZ4 `4.92×`）在随机热点负载上跑赢 LZ4 并反超内核默认 `pc=3`**：
   - 在 **W4 Zipf 点查** 中，`uffd_sigbus_zstd` 凭借 `8.14×` 压缩比把常驻未压缩缓存从 `104 MiB` 扩大至 **`144 MiB`（+38%）**，将缺页次数压低 14%，以 **`22,757 QPS`** 反超内核默认 `kernel_pc3`（`22,248 QPS`）并逼近最优 `kernel_pc0`（`0.87×`）；但在高吞吐全表扫描 W1 下，Zstd 解压 CPU 成为瓶颈（`226.2` vs LZ4 `307.5 QPS`）。
4. **为什么真实 SQLite 收益远低于微基准（Exp A6 的 `1.53×–2.61×`）？**
   - **Amdahl 定律**：真实数据库查询包含大量 B-Tree 遍历、行解码与 SQL 聚合 CPU，缺页时间只占总耗时的一部分；
   - **Cgroup 硬预算下的“用户态双层内存税”**：内核 `zswap` 直接使用 `zsmalloc` 池（零 glibc 堆碎片、零额外安全余量），在 `256 MiB` cgroup 内可将 ~190 MiB 用于常驻页；而用户态 `uffd` 必须为进程栈、SQLite 结构、glibc 碎片与 shadow copy 预留空间，导致有效常驻缓存仅 `104–144 MiB`，先天承受更高的缺页率。

---

## 二、性能与消融可视化图表

![N-22 SQLite 16KB uffd Extreme Performance & Ablation](figures/uffd-n22-sqlite-limit.svg)

> 高清 PNG：[uffd-n22-sqlite-limit.png](figures/uffd-n22-sqlite-limit.png) · 源文件：[uffd-n22-sqlite-limit.html](figures/uffd-n22-sqlite-limit.html)

---

## 三、方向 A（`userfaultfd`）总收口结论与后续方向建议

结合 **Exp A1–A6** 与 **N-22 SQLite 极限压测**，方向 A（`userfaultfd`）的探索至此得出明确、可复现的工程结论：

1. **方向 A 的真实能力边界**：
   - 在**纯内存块对齐访存**（Exp A6：`seq_scan / block_16k`）上，`uffd` 凭借 16KB–64KB 联合压缩与批量恢复可达内核 `zswap_lz4` 的 **`1.53×–2.61×`**；
   - 在**真实数据库端到端压测**（N-22 SQLite 16KB，严格 256 MiB cgroup）上，即使拉满异步批量换出、CLOCK、干净页免重压、SIGBUS 与 Zstd，也仅在**只读全表扫描（`1.15×`）**与**高压缩比 Zipf 点查 vs 默认 `pc=3`（`1.02×`）**小幅反超内核，而在**写入密集 OLTP（`0.49×`）**与**一般区间查询（`0.83×`）**仍受限于用户态双层内存税与缺页切换税，且 `SIGBUS` 受内核态 `-EFAULT` 约束无法做通用透明 swap。
2. **下一步架构决策建议**：
   - **方向 A（`userfaultfd`）不适合作为“全面打平/超越内核 `zswap` 的通用透明压缩内存层”**，仅适合极窄的专用场景（只读/冷数据大块扫描缓存、或需要 Zstd/语义字典压缩以换取更高容量密度的私有对象缓存）。
   - 建议将后续主力转向 **方向 C（`ublk` 用户态块设备）** 或 **方向 B（`mprotect`）**：特别是 `ublk` 允许内核原生 MM/MGLRU 负责热路径、页表与淘汰（彻底消除 `uffd` 缺页陷入与用户态双层内存税），仅在换入/换出 I/O 路径交由用户态做批量压缩与异构存储！
