# 方向 A（`userfaultfd`）性能极限探索设计：SQLite 16KB/32KB Page Cache 压测

> 关联需求：Inkloop `N-10`（方向 A：userfaultfd）  
> 前置依据：Exp A1–A6 实测结论（[report-uffd-overhead.md](report-uffd-overhead.md)）  
> 核心目标：将方向 A 的所有用户态独有优化拉满，在真实开源数据库引擎 **SQLite** 上，于**严格相同的总内存预算（cgroup v2 `memory.max`）**下，测出方向 A 相对内核 `zswap_lz4` 的真实性能收益上限与退化边界。

---

## 一、为什么选择 SQLite（16KB / 32KB Page Cache）

根据 Exp A1–A6 的结论，方向 A 的真实胜出定位是 **“应用语义感知、按 16KB–64KB 块粒度对齐的压缩内存层”**，而非通用透明 4KB swap。SQLite 是检验这一方向性能极限的理想载体：

1. **天然对齐 16KB / 32KB 块粒度**：SQLite 原生支持 `PRAGMA page_size = 16384` / `32768`，B-Tree 叶子页与内部页严格按页对齐，与 Exp A6 测得的倒 U 型最优块大小区间完美匹配，块内有效页利用率天然接近 100%（零跨块读放大）。
2. **标准可扩展的 Page Cache 接管接口**：SQLite 原生提供 `sqlite3_pcache_methods2` 插件接口，无需修改 SQLite 核心或内核代码，即可将整个 Page Cache 槽位池托管到 `uzswap` 的 `uffd` 区域中。
3. **私有用户态缓存边界清晰，可合法安全地测试 `SIGBUS` 极限路径**：Exp A2/A5 与评审已明确 `UFFD_FEATURE_SIGBUS` 不能用于会传入内核态 syscall（`read/write/futex/io_uring`）的通用堆（会返回 `-EFAULT`）。通过 `sqlite3_pcache_methods2` + 独立非 uffd 的磁盘 I/O bounce buffer，可确保受 `uffd` 保护的缓存页**仅在用户态访问**，从而合法安全地对比 **通用跨线程 `UFFDIO_COPY`** 与 **同线程 `SIGBUS`** 两条极限路径。
4. **工程轻量、高度可复现**：单 C 文件（amalgamation）零外部依赖，可在 `ub26-y7000` 与 `pokey-uzswap-run` 中秒级编译，且自带 `PRAGMA integrity_check` 做端到端数据完整性校验。

---

## 二、方向 A 极限引擎设计（拉满 4 项核心优化）

Exp A6 原型为了快速验证块大小，采用了“同步换出 + FIFO + 每次全量重压”的朴素实现。本次极限引擎补齐全部 4 项核心优化：

### 1. 异步高/低水位批量换出（Async Watermark Batch Eviction）
- **热路径解耦**：缺页处理热路径仅执行 `查表 → LZ4 解压到常驻 staging buffer → UFFDIO_COPY 唤醒`，彻底移除同步压缩与 `madvise`；
- **批量释放压低多核税**：后台回收线程在 `resident + compressed_pool > high_watermark`（如 92% 预算）时触发，按 **≥64 页（256KB）** 批量聚合执行 `madvise(MADV_DONTNEED)`（Exp A4 实证可将 8T 释放成本降低 89%），回收到 `low_watermark`（如 85% 预算）停止；仅在极端突发触顶 `100%` 预算时退化为同步回收兜底。

### 2. `UFFDIO_COPY_MODE_WP` + 干净页免重压（Zero-Recompress Clean Eviction）
- 基于 Exp A4 实证的 `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN(PAGE_IS_WRITTEN)`：
  - 每次换入强制携带 **`UFFDIO_COPY_MODE_WP`**（实测验证缺此标志会被立刻判脏），确保刚换入的页保持 `PAGE_IS_WRITTEN = 0`；
  - 压缩池保留换入页的旧压缩副本（shadow copy，计入总内存预算）；
  - 后台淘汰前批量执行 `PAGEMAP_SCAN`：若候选页未被写过且 shadow copy 仍在，**直接跳过 LZ4 压缩**，仅批量 `madvise(MADV_DONTNEED)` 释放物理页！
- **预期收益**：在只读或 80% 读 / 20% 写的数据库负载下，省去 70%–100% 的换出压缩 CPU 开销。

### 3. 近似 LRU（CLOCK / S3-FIFO）+ 压缩算法对照
- 用低开销 **CLOCK（二次机会）或 S3-FIFO** 替代 Exp A6 的朴素 FIFO，保护 SQLite B-Tree 根节点与高频索引页，压低随机/混合负载下的真实缺页率；
- 块大小严格与 SQLite `page_size` 1:1 对齐（`16KB` / `32KB`）；同时对比 **LZ4** 与 **Zstd（level 1 / 字典）**，量化高压缩率在相同 RAM 预算下腾出更多常驻页的端到端收益。

### 4. 双解析路径对照（通用跨线程 vs 私有缓存 `SIGBUS`）
- **路径 A（通用安全）**：跨线程 `UFFDIO_COPY`（`blocking_poll` / 受限自适应 spin），每 handler 复用常驻 staging buffer（保证 `handler_minflt ≈ 0`）；
- **路径 B（私有堆极限）**：同线程 `UFFD_FEATURE_SIGBUS` + 无锁静态槽位表 + 线程本地预分配常驻 staging buffer（handler 内零 `malloc`、零应用锁、保存/恢复 `errno`、异常快速失败），SQLite 刷脏盘前先拷贝到独立非 uffd bounce buffer，彻底规避内核态 `-EFAULT`。

---

## 三、Benchmark 实验矩阵与公平性红线

### 1. 数据集与严格同总内存预算
- **数据库规模**：`512 MiB`（约 32,768 个 16KB 页），包含结构化主键表、二级索引及真实文本/JSON 字段（非全零数据，单页 LZ4 压缩比 ~3.5×–5×）；
- **统一总内存预算（`256 MiB`）**：所有对照组和实验组**全部放入 `cgroup v2 memory.max = 256 MiB`** 运行，直接以内核记录的 `memory.peak <= 256 MiB` 保证不存在任何隐形内存超用（`uzswap` 内部同步执行 `resident + compressed_pool <= 240 MiB`，为进程元数据与栈留出 16 MiB 余量）；
- **环境锁定**：`ub26-y7000` 锁定 `governor=performance` + `intel_pstate/no_turbo=1`，全量环境参数写入 `config_fingerprint`，独立重复 `N = 5` 次。

### 2. 对照组设置
1. **Baseline-K0（内核 `zswap_lz4`, `vm.page-cluster=0`）**：原生 SQLite（大 `cache_size` 将 512 MiB 装入用户态 Page Cache，`PRAGMA mmap_size=0` 避免 OS page cache 双重缓存），受 `cgroup memory.max = 256 MiB` 限制；
2. **Baseline-K3（内核 `zswap_lz4`, `vm.page-cluster=3` 默认值）**：同上，检验默认预读在 16KB 数据库页上的影响；
3. **Exp-Uffd-Cross**：SQLite + `uzswap` 自定义 `pcache`（跨线程 `UFFDIO_COPY` + 异步批量换出 + `COPY_MODE_WP` 干净页免重压 + CLOCK）；
4. **Exp-Uffd-Sigbus**：同上，换入路径切换为同线程 `UFFD_FEATURE_SIGBUS` 极速模式；
5. **消融对照（Ablation）**：分别关闭“异步换出”和“干净页免重压”，量化每项优化对端到端 QPS 与 P99 的独立贡献。

### 3. 4 类真实 SQL 负载
- **W1 大范围全表/聚合扫描（`SELECT SUM/COUNT WHERE id BETWEEN ...`）**：检验 16KB/32KB 顺序局部性 + 干净页免重压的理论天花板（目标检验 `3×–5×` vs 内核 `zswap_lz4`）；
- **W2 B-Tree 区间查询（每次扫描 4–16 个连续叶子页）**：检验真实数据库范围查询的吞吐与 P99 尾延迟优势；
- **W3 混合 OLTP（80% 点查/小范围查 + 20% `UPDATE`）**：检验 `UFFDIO_COPY_MODE_WP` 干净页追踪与异步回收在读写混合下的综合收益；
- **W4 纯随机 Zipf 点查（`α=0.99`）**：诚实检验随机访问退化边界，验证 CLOCK 淘汰 + 干净页免重压 + `SIGBUS` 能否缩小或抹平 Exp A6 中 `0.65×–0.86×` 的差距。

---

## 四、验收标准
1. **正确性零妥协**：每轮压测结束后执行 `PRAGMA integrity_check;` 必须返回 `ok`，0 校验错误；
2. **预算硬约束**：所有组 cgroup `memory.peak <= 256 MiB`，且 `pswpin / pswpout`（落盘 swap）为 0（确保对比的是纯内存压缩层）；
3. **核心输出指标**：端到端 QPS、查询延迟 `P50 / P90 / P99`、换入/换出次数、干净页跳过压缩比例、压缩池有效压缩比、CPU user/sys 时间与上下文切换数，并绘制干净的 `graphally` 对比与消融图。
