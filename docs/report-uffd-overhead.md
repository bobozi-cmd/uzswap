# 方向 A（`userfaultfd`）额外开销解剖实验报告（Exp A1 – Exp A5）

> 关联需求：Inkloop `N-10`（设计 `N-15`，实现节点 `N-16` ~ `N-20`）  
> 测试环境：`ub26-y7000` · Intel i5-8300H (4C/8T，物理核 CPU 0–3，超线程 CPU 4–7) · Linux `7.0.0-48-generic` · `pokey-uzswap-run`（GCC 13.3 `-std=c++17 -O3`）  
> 两组数据口径说明：  
> - **`uffd-v5`（主数据集，已锁定定频）**：`governor=performance`、`intel_pstate/no_turbo=1`（定频 2.3 GHz）、`THP=madvise`、`vm.page-cluster=3`（全量写入 `config_fingerprint`），独立重复 `N = 5` 次，0 校验错误；消除睿频/降频抖动，用于各模式/策略/拓扑之间的严格横向对比。  
> - **`uffd-v4` vs `baseline-v3`（同睿频口径跨核对照）**：`N-09` 内核基线 `zswap_lz4`（`3.10 µs` P50）测于 `powersave` + 睿频开启（~3.9 GHz），因此与内核 `3.10 µs` 的同口径单页对比引用同频段的 `uffd-v4` `A3 copy + LZ4 cp1`（`5.00 µs`），**不将定频 2.3 GHz 的 `uffd-v5` 绝对耗时直接除以睿频 3.9 GHz 的内核基线**。

---

## 一、核心结论与边界条件（Executive Summary）

1. **热路径零明显衰减，但 `WP_ASYNC` 上弦与首写成本不可忽略（Exp A1）**：
   - 空区域 `UFFDIO_REGISTER(512 MiB)` 仅 `3.0 µs`；全驻留页在 `MODE_MISSING` 下读写吞吐与普通 `mmap` 一致（`5.16M` vs `5.17M` ops/s；注：`LatencyHistogram` 分辨率为 `0.1 µs`，100 ns 以下差异由吞吐佐证）。
   - 已填充 512 MiB 区域的 `UFFDIO_WRITEPROTECT` 上弦耗时 **`11.11 ms`**；`WP_ASYNC` 首次写额外消耗 `~1.6 µs/页`（2.3 GHz 定频；3.9 GHz 睿频下 `~0.9 µs/页`），100% 写满时应用侧首写总税约 `118–210 ms`，远高于 `PAGEMAP_SCAN` 本身的 `2.9–5.4 ms` 扫描时间。
2. **同口径单页换入：跨线程 `COPY + LZ4` 约为内核 `zswap_lz4` 的 `1.6×`，`SIGBUS + LZ4` 快 `21%` 但不能用于透明换页（Exp A2 & A3）**：
   - **与内核 `zswap_lz4`（`3.10 µs` P50，含缺页 + LZ4 解压 + 页分配 + `verify_page`）的同口径对比**：在同等睿频口径下，跨线程 `A3 copy + LZ4 cp1` P50 = **`5.00 µs`**（约慢 **`1.90 µs / 1.6×`**）；**Exp A2 的纯机制分解（无解压、预分配源页）不可直接与内核 `3.10 µs` 对比**，且无内存压力的 uffd P99 亦**不可与 320 MiB memcg 压力下的内核 P99（`203 µs`）直接对比**（另注：实验机 `vm.page-cluster=3`，内核基线可能存在预读混杂因素，将在后续 Exp A6 统一轨迹与内存预算下隔离）。
   - **定频 2.3 GHz 同口径内部对比（`uffd-v5`）**：`sigbus_copy_lz4` P50 = **`6.80 µs`**（含 `verify_page` = `6.90 µs`，仅比无解压 `sigbus_copy` `6.60 µs` 多 `0.20 µs`），比跨线程 `A3 copy + LZ4 cp1`（`8.60 µs`）快 **`1.80 µs`（-21%）**。
   - **`hybrid_spin` 的 CPU 代价与退化阈值（Exp A2 缺页间隔扫描）**：当缺页间隔 `< 100 µs`（自旋窗口内）时，`hybrid_spin` 完全不进 `poll`（`Polls = 0`），延迟保持 `8.1–8.4 µs`（vs `blocking_poll` `13–14 µs`），但 50 µs 间隔下 handler CPU 消耗暴增至 `29.8 ms`（`blocking_poll` 的 **6.2×**）；一旦间隔 `≥ 200 µs` 超过自旋窗口，`hybrid_spin` 全部退回 `poll`（`Polls = 512`），延迟退化至 `15.0 µs`（与 `blocking_poll` `16.0 µs` 相当），却白白烧掉 **`56.8 ms`** 空转 CPU（**10.5×**）。因此 `hybrid_spin` **仅适合突发密集缺页，稀疏缺页下是双输**。
3. **多页块恢复：`COPY + LZ4` 优于 `MOVE + LZ4` 的正确归因，以及条件性收益边界（Exp A3，固定 128 MiB）**：
   - **修正 `MOVE + LZ4` 归因**：`UFFDIO_MOVE` 移走 `decomp_buf` 物理页后，下一次 `LZ4_decompress_safe` 写入触发了 **`32,753` 次 handler minor faults**（每页一次缺页 + 分配清零），因此测得的 `44.0 µs`（`v5`）/ `26.0 µs`（`v4`）是 **“暂存页缺页 + 清零 + LZ4 解压”** 的总耗时，并非 LZ4 算法本身变慢。若要公平对比 `MOVE`，需配套后台预填充暂存页池（如批量 `MADV_POPULATE_WRITE`）并计入补池成本；而无解压 `move` 依赖计时外预分配的源页，**不适用于压缩换入路径**。
   - **首字节延迟 vs 满块均摊**：`copy + LZ4` 在定频 2.3 GHz 下首字节 P50/P99 随块大小单调上升（4KB `8.6 / 14.0 µs` → 64KB `30.0 / 68.0 µs`），仅在**块内页面全部被利用**的强局部性假设下，均摊成本才从 `8.60 µs/页` 降至 `1.88 µs/页`（2,075 MB/s；睿频下 `1.12 µs/页`、3,341 MB/s，LZ4 真实压缩比 `4.741× → 5.958×`）。**最终块大小选择暂不定论，留待 Exp A6 按真实访问轨迹的有效利用页数决定。**
4. **换出批量化、`sleeping` 对照与 `MISSING + WP_ASYNC` 叠加前提（Exp A4）**：
   - 在 4T 物理核绑核对照中（2.3 GHz），`4T sleeping`（线程休眠在 `mm_cpumask` 内但无活跃运行）的 4KB `madvise` 为 `2.467 µs/页`，几乎与 `1T active`（`2.428 µs/页`）相同；而 `4T active` 升至 **`3.742 µs/页`**（+54%），`8T active` 升至 **`5.410 µs/页`**（+123%）。批量到 `64 页 (256KB)` 后，`1T / 4T sleeping / 4T active / 8T active` 全部收敛到 `0.46–0.62 µs/页`（8T 降幅 **89%**）。（注：容器内 `/proc/interrupts` 未暴露 `TLB:` 行，因此本次通过 `sleeping` vs `active` 物理核对照分离调度/SMT 与活跃核影响。）
   - **`MISSING + WP_ASYNC` 叠加验证（跳过干净页重复压缩的前提）**：实测确认普通 `UFFDIO_COPY` 与 `UFFDIO_MOVE` 换入的页**默认不带 uffd-wp 位**，会被 `PAGEMAP_SCAN(PAGE_IS_WRITTEN)` 立刻判为脏页（`dirty=1`）；**必须使用 `UFFDIO_COPY_MODE_WP`** 换入，才能保证换入后 `PAGE_IS_WRITTEN=0`、仅在应用真实写入后才翻转为 `1`（已纳入单测 `MissingAndWpAsyncCopyModeWpBehavior`）。
5. **多线程并发扩展（`COPY` 模式）：`shared_random` 打破 1:1 分片亲和性，暴露跨线程队列与自旋争用（Exp A5）**：
   - **`disjoint` 负载（理想 1:1 分片上界）**：`sigbus` 1T→4T 扩展 **3.44×**（`145K → 499K`，8T 达 `504K`，P99 `22 µs`）；`sharded_fd + hybrid_spin` 达 `324K`（P99 `41 µs`）；`single_fd_1h` 触顶于 `185K–211K`；而 `single_fd_nh + hybrid_spin` 在 8T（16 总线程，2× 超配）因多线程自旋争用单 fd，吞吐反跌至 `148K`，**P99 恶化至 `1,100 µs`**！
   - **`shared_random` 负载（真实跨分片随机访问）**：`sharded_fd + hybrid_spin` 在 8T 吞吐**腰斩 49%**（`324K → 166.6K faults/s`），**P99 飙升 11.6× 至 `477 µs`**；而 `sigbus` 完全不受跨分片影响（8T **`550.2K faults/s`**，**P99 = `23 µs`**）。

### 对后续原型与 Exp A6 的审慎设计边界
- **`UFFD_FEATURE_SIGBUS` 适用边界（关键正确性限制）**：启用 `SIGBUS` 后，**内核态访问**被换出页（如 `read(2)/write(2)/send` 缓冲区、`futex`、`io_uring`、`O_DIRECT`、`process_vm_readv`）会**直接返回 `-EFAULT`** 而非触发信号处理函数；同时信号处理函数不可争抢被中断线程持有的锁（如 `malloc` arena 锁死锁）、不可嵌套缺页、且与 JVM/Go runtime 信号处理冲突。因此 **`SIGBUS` 绝对不能用于通用透明换页**，仅适用于**完全受控的私有堆 / 应用语义感知 KV 或对象缓存**（这恰恰可能是方向 A 用户态独有优势的切入点）。
- **通用透明换页路径**：必须采用跨线程 handler + `UFFDIO_COPY`（配合 `UFFDIO_COPY_MODE_WP` 实现干净页免重压），等待策略需避免超配下的无节制自旋（`blocking_poll` 或严格受限的自适应 spin），换出必须批量 `madvise`（≥64 页）；块大小与端到端收益待 **Exp A6（同轨迹、同内存预算、有效页利用率）** 实测后再定。

---

## 二、性能可视化图表（`uffd-v5` 定频 2.3 GHz 校准数据）

### 图 1：单页缺页拆解 + `hybrid_spin` 间隔扫描（Exp A2）与 `madvise` 活跃/休眠核对照（Exp A4）
![uffd Single-Page Breakdown & madvise Eviction](figures/uffd-overhead-breakdown.svg)

> 高清 PNG：[uffd-overhead-breakdown.png](figures/uffd-overhead-breakdown.png) · 源文件：[uffd-overhead-breakdown.html](figures/uffd-overhead-breakdown.html)

### 图 2：多页块 `COPY` vs `MOVE` 归因（Exp A3）与 `COPY` 多线程 `disjoint` vs `shared_random` 扩展（Exp A5）
![uffd Chunk Amortization & Multi-Thread Scaling](figures/uffd-chunk-and-scaling.svg)

> 高清 PNG：[uffd-chunk-and-scaling.png](figures/uffd-chunk-and-scaling.png) · 源文件：[uffd-chunk-and-scaling.html](figures/uffd-chunk-and-scaling.html)

---

## 三、完整实测数据明细（`uffd-v5`，`governor=performance, no_turbo=1`，`N=5` 中位数，0 错误）

### 3.1 Exp A1：注册、`WRITEPROTECT` 上弦与驻留热路径（`512 MiB`）
- 空区域 `UFFDIO_REGISTER` (`1×512 MiB`)：**`3.0 µs`** · `UNREGISTER`：**`2.0 µs`**；`128×4 MiB`：`205.8 µs` / `198.9 µs`
- 已填充 `512 MiB` `MODE_WP REGISTER`：**`5.5 µs`** · `UFFDIO_WRITEPROTECT`：**`11.11 ms`**

| Variant | Read Ops/s | Read P50/P99 (µs) | First-Write Ops/s | First-Write P50/P99 (µs) | Steady-Write Ops/s | Steady-Write P50/P99 (µs) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `mmap_plain` | 5,168,676 | 0.20 / 0.50 | 5,038,494 | 0.20 / 0.60 | 5,015,649 | 0.20 / 0.50 |
| `uffd_missing` | 5,156,858 | 0.20 / 0.50 | 5,029,886 | 0.20 / 0.60 | 4,978,955 | 0.20 / 0.50 |
| `uffd_wp_async` | 5,160,022 | 0.20 / 0.50 | 557,401 | 1.80 / 2.10 | 5,022,852 | 0.20 / 0.50 |

### 3.2 Exp A2：单页机制分解、`sigbus_copy_lz4` 与 `hybrid_spin` 间隔扫描

| Mode | Wait Policy | Total P50 (Min–Max) | With-Verify P50 | Total P99 | T_notify | T_resolve | T_resume | H-CPU (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sigbus_move` | `sigbus_inline` | 6.20 (6.20–6.20) | 6.30 | 6.70 | 2.80 | 2.00 | 1.50 | 0.0 |
| `sigbus_copy` | `sigbus_inline` | 6.60 (6.60–6.60) | 6.60 | 11.00 | 2.80 | 2.40 | 1.50 | 0.0 |
| **`sigbus_copy_lz4`** | `sigbus_inline` | **6.80** (6.70–6.80) | **6.90** | 12.00 | 2.80 | 2.60 | 1.50 | 0.0 |
| `copy` | `busy_poll_pinned` | 8.30 (8.20–8.30) | 8.50 | 13.00 | 2.50 | 2.80 | 3.00 | 35.9 |
| `copy` | `hybrid_spin` | 8.50 (8.40–8.50) | 8.80 | 14.00 | 2.60 | 2.90 | 3.10 | 36.6 |
| `copy` | `blocking_poll` | 14.00 (13.00–14.00) | 14.00 | 19.00 | 6.40 | 3.10 | 3.60 | 35.1 |

**`hybrid_spin` vs `blocking_poll` 缺页间隔扫描（512 样本，`copy`）**：

| Gap (µs) | `blocking_poll` P50 (µs) | `blocking_poll` H-CPU (ms) / Polls | `hybrid_spin` P50 (µs) | `hybrid_spin` H-CPU (ms) / Polls |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 13.00 | 4.5 / 513 | **8.40** | 4.1 / 0 |
| 10 | 14.00 | 4.7 / 513 | **8.10** | 9.5 / 0 |
| 50 | 14.00 | 4.8 / 513 | **8.10** | **29.8** / 0 |
| 200 | 16.00 | 5.4 / 513 | 15.00 | **56.8** / **512** |
| 1000 | 80.00 | 10.8 / 513 | 80.00 | **62.2** / **512** |

### 3.3 Exp A3：固定工作集（`128 MiB`）多页块恢复与暂存页缺页归因（`busy_poll_pinned`）

| Mode | LZ4 | Chunk | LZ4 Ratio | First-Byte P50/P99 (µs) | Amortized Full-Chunk P50 (µs) | End-to-End BW (MB/s) | Handler Stage P50 (µs)* | Handler Ioctl P50 (µs) | Handler MinFlt |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `copy` | **yes** | 1 (4KB) | 4.741× | **8.60 / 14.00** | 8.60 | 425.1 | 0.50 | 2.50 | **1** |
| `copy` | **yes** | 2 (8KB) | 5.311× | 11.00 / 15.00 | 5.50 | 720.4 | 0.70 | 3.40 | **1** |
| `copy` | **yes** | 4 (16KB) | 5.663× | 13.00 / 18.00 | 3.25 | 1,113.2 | 1.30 | 5.10 | **1** |
| `copy` | **yes** | 8 (32KB) | 5.856× | 17.00 / 25.00 | 2.12 | 1,635.2 | 2.00 | 8.70 | **1** |
| `copy` | **yes** | 16 (64KB) | **5.958×** | 30.00 / 68.00 | **1.88** | **2,074.6** | **3.70** | 20.00 | **1** |
| `move` | **yes** | 1 (4KB) | 4.741× | 13.00 / 20.00 | 13.00 | 288.9 | 2.80 | 3.50 | **32,768** |
| `move` | **yes** | 4 (16KB) | 5.663× | 22.00 / 44.00 | 5.50 | 673.8 | 11.00 | 4.10 | **32,765** |
| `move` | **yes** | 16 (64KB) | 5.958× | 58.00 / 84.00 | 3.62 | 1,066.1 | **44.00** | 8.00 | **32,753** |

*\* 注：`Handler Stage P50` 在 `copy` 路径下为纯 LZ4 解压（`minflt=1`）；在 `move` 路径下实为“暂存页缺页 + 分配清零 + LZ4 解压”（`minflt≈32.8K`）。完整无 LZ4 对照行见 [uffd-overhead-raw.md](uffd-overhead-raw.md)。*

### 3.4 Exp A4：`madvise` 活跃/休眠核对照、`PAGEMAP_SCAN` 与 `MISSING + WP_ASYNC`

| Threads / Mode | 4KB (µs/页) | 16KB (µs/页) | 64KB (µs/页) | 256KB (µs/页) | 1MB (µs/页) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 1T `active` | 2.428 | 1.137 | 0.834 | 0.463 | 0.424 |
| 4T `sleeping` | **2.467** | - | - | **0.461** | - |
| 4T `active` | 3.742 | 1.445 | 0.913 | 0.472 | 0.421 |
| 8T `active` | **5.410** | 1.964 | 1.167 | **0.618** | **0.537** |

- `PAGEMAP_SCAN`（512 MiB）：10% 脏 `0.92 ms` · 50% 脏 `2.87 ms` · 100% 脏 `5.37 ms`，全量 **`5/5` 逐页精确匹配且重置后 rescan = 0**。
- **`MISSING + WP_ASYNC` 交互**：plain `UFFDIO_COPY` → `dirty=1`；`UFFDIO_COPY_MODE_WP` → `before_write=0 → after_write=1`；`UFFDIO_MOVE` → `before_write=1`。

### 3.5 Exp A5：多线程并发扩展（`COPY` 模式，8,192 faults/线程，`N=5`）

| Topology | Wait | Pattern | 1T faults/s (P99) | 4T faults/s (P99) | 8T faults/s (P99) | 8T Faults/CPU-s | 8T Total T |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `sigbus` | `sigbus_inline` | `disjoint` | **145,102** (12) | **499,071** (13) | **504,042** (**22**) | **74,457** | 8 |
| `sigbus` | `sigbus_inline` | `shared_random` | - | **475,789** (14) | **550,186** (**23**) | **71,306** | 8 |
| `sharded_fd` | `blocking_poll` | `disjoint` | 73,904 (18) | 201,425 (28) | 350,157 (52) | 49,046 | 16 |
| `sharded_fd` | `hybrid_spin` | `disjoint` | 112,443 (13) | 285,376 (22) | 324,212 (41) | 49,488 | 16 |
| `sharded_fd` | `hybrid_spin` | `shared_random` | - | 241,577 (31) | **166,565** (**477**) | 22,850 | 16 |
| `single_fd_nh` | `blocking_poll` | `disjoint` | 74,319 (18) | 235,956 (27) | 215,205 (159) | 28,027 | 16 |
| `single_fd_nh` | `hybrid_spin` | `disjoint` | 110,983 (13) | 277,609 (22) | 147,714 (**1,100**) | 19,283 | 16 |
| `single_fd_1h` | `hybrid_spin` | `disjoint` | 112,958 (13) | 211,241 (26) | 185,016 (54) | 88,067 | 9 |

---

## 四、Exp A6：同轨迹、同总内存预算（160 MiB）块大小与内核 `zswap_lz4` 直接对照

> 关联节点：Inkloop `N-21` · 完整原始汇总：[a6-raw.md](a6-raw.md)  
> 实验口径：同一工作集 **`256 MiB`**（65,536 页）、同一总内存预算 **`160 MiB`**（内核经 cgroup v2 `memory.max=160M` 限制常驻+zswap 池总 RAM；用户态 `uffd` 严格强制 `resident_bytes + compressed_pool_bytes <= 160 MiB` 并在换入前同步压缩+`madvise` 换出）、同一访问轨迹（warmup `65,536` ops + 计时 `131,072` ops，20% 写比例，全量 `verify_page` 0 校验错误）、锁定定频 `governor=performance, no_turbo=1`（2.3 GHz），`N = 3` 中位数。

### 图 3：Exp A6 三种空间局部性下内核 `zswap_lz4` (`pc=0/3`) vs 用户态 `uffd` (`4KB–64KB`)
![Exp A6 Same-Trace Same-Budget Kernel vs uffd](figures/uffd-a6-chunk-vs-kernel.svg)

> 高清 PNG：[uffd-a6-chunk-vs-kernel.png](figures/uffd-a6-chunk-vs-kernel.png) · 源文件：[uffd-a6-chunk-vs-kernel.html](figures/uffd-a6-chunk-vs-kernel.html)

### 4.1 关键实测结论（最终块大小决策与内核预读影响）

1. **`seq_scan`（100% 块内空间局部性）**：
   - 内核 `zswap_lz4`：`pc=0` = `87.5K ops/s`（P99 `365 µs`）；默认 `pc=3` = `86.9K ops/s`（P99 `403 µs`，虽有 `172K` 次预读命中，但逐页 4KB 解压与同步回收抵消了预读收益）。
   - 用户态 `uffd` 即使在零空转 CPU 税的 `blocking_poll` 下，**`16KB` 即以 `122.0K`（1.40×）反超内核**，`64KB` 达 **`208.5K`（2.38× 内核，`busy_poll_pinned` 达 `228.2K` = 2.61×）**，P99 仅 **`69–75 µs`**（比内核低 **5×**），有效页利用率 **100.0%**，且高压缩比（`5.93×` vs `4.72×`）在同一 160 MiB 预算内多腾出 `6.3 MiB` 常驻内存。
2. **`block_16k`（16KB 对齐对象块局部性，模拟数据库页/数组块）**：
   - 内核 `zswap_lz4 (pc=0)` = `163.1K ops/s`（P99 `234 µs`），而默认 **`pc=3`（32KB 预读）因跨块过度预读反而暴跌 42% 至 `94.6K ops/s`**（`zswpin` 从 `95K` 暴增至 `164K`）！
   - 用户态 `uffd` 呈现典型**倒 U 型曲线**：`4KB`（`98.8K`）→ `8KB`（`165.3K` 打平内核）→ **`16KB` 精准匹配对象粒度达到峰值 `248.9K`（`blocking_poll` = 1.53× 内核 `pc=0` / 2.63× 默认 `pc=3`；`busy_poll_pinned` = `302.0K` = 1.85× / 3.19×；利用率 96.7%，P99 `37–44 µs`）** → `32KB` 利用率跌至 `72.6%`（`182.3K`）→ `64KB` 利用率腰斩至 **`44.6%`**（`117.1K`，反慢于内核 `pc=0`）。
3. **`rand_zipf`（Zipf `α=0.99` 纯随机热点，几乎无空间局部性）**：
   - 内核 `zswap_lz4` 全面胜出（`pc=0` **`512.1K`**，`pc=3` **`601.1K`**，P99 仅 **`5.5–5.6 µs`**）。
   - 用户态 `uffd` 在 `4KB` 时最优（`blocking_poll` `331.6K` = **0.65×** 内核 `pc=0`；`busy_poll_pinned` `438.8K` = **0.86×**）；**增大块大小单调劣化至雪崩**（`64KB` 跌至 `67.1K`，-80%），原因在于有效页利用率跌至 **`11.9%`** 且大块驱逐产生严重读放大与热页误驱逐（`faults_in` 从 `13.6K` 翻倍至 `26.1K`）。

### 4.2 方向 A（`userfaultfd`）最终架构定论

| 负载特征 | 内核 `zswap_lz4` 表现 | `uffd` 最优块大小与表现 | 胜出方与设计建议 |
| :--- | :--- | :--- | :--- |
| **高空间局部性扫描（`seq_scan`）** | `87K ops/s` (P99 365–403µs) | `64KB`：`208–228K` (**2.38–2.61×**，P99 69–75µs) | **`uffd` 大幅胜出**（批量联合压缩+低尾延迟） |
| **定长对象/块访问（`block_16k`）** | `pc=0`: `163K` / `pc=3`: `95K` | `16KB`：`249–302K` (**1.53–3.19×**，P99 37–44µs) | **`uffd` 胜出**（必须按对象/块粒度精确对齐，不可盲目放大） |
| **纯随机热点（`rand_zipf`）** | **`512–601K`** (P99 5.5µs) | `4KB`：`332–439K` (0.65–0.86×)；`64KB` 雪崩至 `67K` | **内核 `zswap` 胜出**（`uffd` 必须退回 4KB，大块有害） |

**最终结论**：方向 A（`userfaultfd`）**不应做成固定大块的通用透明 swap**；它能稳定超越内核 `zswap` 的核心条件是**应用语义感知（按对象/块粒度对齐 16KB–64KB 联合压缩）**，并在随机访问区域自动退回 4KB（或交由内核处理）。
