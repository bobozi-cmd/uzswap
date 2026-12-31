# 方向 A（`userfaultfd`）探索最终结论

> 关联节点：Inkloop `N-10`（设计 `N-15` / `N-22`，实现 `N-16` ~ `N-21`、`N-23`）  
> 证据链：[report-uffd-overhead.md](report-uffd-overhead.md)（Exp A1–A6，`uffd-v4/v5` & `a6-v1`） · [report-uffd-limit-sqlite.md](report-uffd-limit-sqlite.md)（N-22 SQLite 16KB 极限压测，`n22-sqlite-v2`）

---

## 一、总判定

**方向 A（`userfaultfd`）已完整测清物理下界、适用边界与工程上限：它不适合作为“全面打平或超越内核 `zswap` 的通用透明压缩交换层”，但在“应用语义感知、16KB–64KB 块对齐、以只读大块扫描或高压缩比容量密度为主的私有用户态缓存”场景下具备可复现的局部优势。**

---

## 二、核心定量依据（全链路闭环）

1. **单页纯机制税无法靠调度完全消除（Exp A1–A2）**：
   - 驻留热路径零衰减（`MODE_MISSING` 读写与普通 `mmap` 一致）；
   - 但单页缺页换入（同睿频口径含 LZ4 解压 + 页分配）跨线程 `UFFDIO_COPY + LZ4` P50 为 **`5.00 µs`**，约为内核 `zswap_lz4`（`3.10 µs`）的 **`1.6×`**；
   - `UFFD_FEATURE_SIGBUS` 虽可将同频单页换入再压低 `21%`（2.3 GHz 下 `6.80 µs` vs 跨线程 `8.60 µs`），但**内核态访问被换出页（`read/write/send/futex/io_uring/O_DIRECT`）直接返回 `-EFAULT`**，且受信号处理死锁/嵌套缺页约束，**绝对不能用于通用透明 swap**。
2. **`UFFDIO_COPY` 优于 `UFFDIO_MOVE` 于压缩换入路径（Exp A3）**：
   - `UFFDIO_MOVE` 会移走常驻 staging buffer 的物理页，导致下次解压每页触发 minor fault + 清零（`32,753` 次 minflt，耗时放大至 `44.0 µs`）；复用常驻 staging buffer + `UFFDIO_COPY`（`minflt = 1`）快近 2×。
3. **块大小不存在全局最优固定值（Exp A6，同轨迹同 160 MiB 预算）**：
   - 强空间局部性（`seq_scan` / `block_16k`）：块粒度精确对齐后，即使零空转 CPU 的 `blocking_poll` 也达内核 `zswap_lz4 (pc=0)` 的 **`1.53×–2.38×`**（默认 `pc=3` 的 **`2.63×`**），P99 尾延迟低 **5–9×**；
   - 纯随机热点（`rand_zipf`）：内核 `zswap` 完胜（`512–601K` vs `uffd 4KB` `332–439K`），任何 >4KB 的块都会因有效页利用率暴跌（`11.9%`）与热页误驱逐导致吞吐雪崩 `-80%`。
4. **真实数据库极限压测揭示两大天花板（N-22 SQLite 16KB，严格 256 MiB cgroup）**：
   - 拉满**异步水位批量换出（全场景 `+23% ~ +39%`）**、**CLOCK**、**`UFFDIO_COPY_MODE_WP` + `PAGEMAP_SCAN` 干净页免重压**、**`SIGBUS`** 与 **Zstd（`8.14×`）** 后：
     - **W1 只读全表扫描**：`uffd_sigbus_lz4` 达 **`307.5 QPS`**（P50 `1.6 ms`），反超内核 `pc=0` **`1.15×`**（P50 降 `58%`）；
     - **W4 Zipf 点查**：`uffd_sigbus_zstd` 凭借 `8.14×` 压缩比多腾出 `+40 MiB` 常驻缓存，以 **`22.8K QPS`** 反超内核默认 `pc=3`（`22.2K`），逼近 `pc=0`（`0.87×`）；
     - **W2 区间查 / W3 混合 OLTP**：受 **Amdahl 定律**（SQL 解码 CPU）与 **用户态双层内存税**（shadow copy 91 MiB + malloc 碎片 + 安全余量使常驻缓存仅 `104–144 MiB` vs 内核 `~190 MiB`）限制，仍落后内核最优 `pc=0`（`0.49×–0.83×`），且 20% 写入下 `WP_ASYNC` shadow copy 反而倒亏 `-28%`。

---

## 三、工程收口与后续路线

- 方向 A 保留为**面向专用私有缓存（只读大块扫描 / Zstd 高密度对象缓存）的备选组件**，不再继续投入通用透明 swap 优化；
- 并行推进 **方向 B（`mprotect + SIGSEGV`）** 与 **方向 C（`ublk` 用户态压缩块设备）**，重点验证 `ublk` 复用内核 MGLRU 消除用户态双层内存税与缺页陷入税的潜力。
