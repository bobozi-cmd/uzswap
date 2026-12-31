# N-09 基础测试验证性能：微基准与内核基线测试设计

> 关联需求：Inkloop `N-09`（基础测试验证性能）  
> 目标分支：`remake-main`  
> 语言标准：C++17（`-std=c++17`）  
> 运行方式：在 `ub26-y7000` 的 `pokey-uzswap-run` 容器内编译，通过宿主机编排脚本（切换 `/sys/module/zswap/parameters/*` + `docker run --memory --memory-swap` cgroup v2 控内存）执行测试并采集数据。

---

## 一、设计目标

1. **建立统一标尺**：设计一套**与底层换页机制解耦**的 C++17 micro-benchmark（`uzswap_bench`），先测出 `ub26-y7000` 上 **Native RAM / 磁盘 Swap / 内核 zswap** 的真实性能基线，后续方向 A（`uffd`）、方向 B（`mprotect`）、方向 C（`ublk`）直接复用同一套 workload 与指标口径做横向对比。
2. **避免常见基准失真**：
   - **防止 `zswap` 同值页短路作弊**：Linux `zswap` 对全 0 或全同字节页有 `same_filled_pages` 捷径（不经过压缩器直接记一个值），数据生成器必须保证每页包含非全同内容与页唯一盐值，确保真正触发压缩/解压路径；
   - **隔离 cgroup 统计**：每次测试起独立临时容器（挂载编译好的二进制），通过 cgroup v2（`ub26-y7000` 已确认 `CgroupVersion=2, swap=true, mem=true`）精确限定物理内存上限，防止残留页缓存或历史统计污染结果；
   - **宿主机状态无污染**：编排脚本通过 `trap EXIT` 自动将 `/sys/module/zswap/parameters/*` 恢复到实验前初始值。

---

## 二、实验矩阵

### 2.1 对照组（内核基线）

默认工作集大小 `512 MiB`（可参数化，例如 `256M / 512M / 1G`），物理内存限制默认设为工作集的 `25%`（如 `128 MiB`，`--memory-swap=2G`），确保稳定触发换页且能清晰区分 `zswap` 命中与磁盘回写：

| 组别 | 宿主机 `zswap` 配置 | cgroup 内存上限 | 意义 |
| :--- | :--- | :--- | :--- |
| `native_ram` | 关闭（`enabled=N`） | 无限制（`> 工作集`） | 理论性能上界（全驻留物理内存） |
| `disk_swap` | 关闭（`enabled=N`） | `128 MiB`（swap `2G`） | 纯磁盘 `/swap.img` 换页下界 |
| `zswap_lzo` | `enabled=Y, compressor=lzo, max_pool_percent=20` | `128 MiB`（swap `2G`） | 宿主机默认内核 `zswap` 基线 |
| `zswap_lz4` | `enabled=Y, compressor=lz4, max_pool_percent=20` | `128 MiB`（swap `2G`） | 高速低延迟内核 `zswap` 基线 |
| `zswap_zstd` | `enabled=Y, compressor=zstd, max_pool_percent=20` | `128 MiB`（swap `2G`） | 高压缩比内核 `zswap` 基线 |

> 注：若宿主机未内置某个压缩器模块，脚本在运行前先 `modprobe` 检查并记录实际可用列表。

### 2.2 访问模式（Workload）

统一以 **4KB 页访问（单次读写 64B cacheline 或整页 checksum 校验）** 为一次操作 `op`，每次测试分为 **Phase 1（顺序初始化写满工作集，触发冷页换出）** 与 **Phase 2（稳态测量期，采集吞吐与单次操作延迟直方图）**：

1. **`seq_read` / `seq_rw`（顺序扫描）**：从头到尾多轮线性遍历工作集，测顺序吞吐、内核 swap readahead 效果，并为后续“多页块联合压缩/预取”建立对比基准。
2. **`rand_uniform`（均匀随机访问）**：全工作集均匀随机挑页读写，测最恶劣缺页抖动场景下的单次换入延迟。
3. **`rand_zipf`（Zipfian 热冷偏斜访问，`alpha=0.99`）**：模拟 Redis / KV 缓存等真实业务的 80/20 局部性分布，评估冷热分层与有效工作集压缩收益。
4. **`mt_zipf`（多线程并发 Zipfian，1 / 4 / 8 线程）**：在 `ub26-y7000`（4C/8T）上测多核并发扩展性，为后续对比 `uffd` / `mprotect` / `ublk` 的并发锁争用提供基线。

### 2.3 数据可压缩性（按 4KB 页构造）

1. **`high`（高可压缩，目标 ~4x–6x）**：重复结构化 JSON/日志文本模板 + 每页头部写入唯一 `page_id` 与校验和（规避 `same_filled_pages`）。
2. **`medium`（中等可压缩，目标 ~2x）**：前 50% 为结构化可压缩模式，后 50% 为确定性伪随机字节（模拟真实内存对象混合熵）。
3. **`incompressible`（不可压缩，~1.0x）**：全页填充确定性伪随机字节（xorshift64*），测压缩器无法压缩时的退化代价。

---

## 三、指标采集与输出格式

### 3.1 应用层指标（`uzswap_bench` 输出 JSON）
- **吞吐**：`ops_per_sec`、`bandwidth_mb_s`、`elapsed_ms`；
- **延迟分布（单位 `µs`）**：基于固定桶/对数直方图或采样数组计算 `p50`、`p90`、`p99`、`p999`、`max`、`mean`；
- **进程资源**：`getrusage` 的 `ru_majflt`、`ru_minflt`、`ru_utime`、`ru_stime`、`ru_maxrss`；
- **数据正确性校验**：所有写操作更新每页校验字段，读操作验证数据完整性，防止静默损坏。

### 3.2 内核与 cgroup 指标（宿主机编排脚本采集）
- **cgroup v2**：`memory.peak`、`memory.swap.peak`、`memory.stat` 中的 `pgmajfault`、`pswpin`、`pswpout`、`zswpin`、`zswpout`、`zswpwb`；
- **`zswap` 内部状态**（`/sys/kernel/debug/zswap/*`，需 `sudo`）：`stored_pages`、`pool_total_size`、`same_filled_pages`、`written_back_pages`、`reject_compress_poor`，换算**实际压缩比**。

### 3.3 统一输出与报告
- 每次运行输出结构化 JSON（保存到 `bench/results/<timestamp>/`）；
- 附带轻量 Python 汇总脚本生成 Markdown 对比表格，直观呈现各组吞吐、P50/P99 延迟、主缺页数与实际压缩比。

---

## 四、实施步骤（确认 `bind N-09` 后执行）

1. 在 `uzswap` 仓库 `remake-main` 分支新建功能分支（如 `feat/bench-baseline`），搭建 CMake（C++17）工程与 `uzswap_bench` 可执行程序（预留 `IMemoryRegion` 抽象接口，当前仅实现 `MmapRegion`，后续直接扩展 `UffdRegion` / `MprotectRegion`）；
2. 在 `pokey-uzswap-run` 容器内编译并通过单元测试（数据生成器可压缩性校验、Zipf 分布校验、正确性校验）；
3. 编写宿主机编排脚本 `bench/run_kernel_baseline.sh` 与结果汇总脚本 `bench/summarize.py`，在 `ub26-y7000` 上跑完完整基线矩阵；
4. 产出首份《`ub26-y7000` 内核 `swap` / `zswap` 性能基线报告》并提交 PR 合入 `remake-main`。
