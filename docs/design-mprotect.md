# 方向 B（`mprotect + SIGSEGV`）前置开销解剖实验设计

> 关联节点：Inkloop `N-11`（方向 B：mprotect）  
> 核心目标：在与方向 A（`uffd-v5`）完全一致的硬件与定频环境（`ub26-y7000`，`governor=performance, no_turbo=1` @ 2.3 GHz）下，快速量化 `mprotect(PROT_NONE) + SIGSEGV` 的真实开销、VMA 分裂墙与多核 `mmap_write_lock` 扩展悬崖，给出明确可行性结论。

## 实验矩阵（Exp B1 – Exp B4）

1. **Exp B1（单页 `SIGSEGV + mprotect` 三段延迟拆解与 LZ4 换入）**：
   - 对比 `mprotect_raw`（`SIGSEGV → mprotect(RW) → memcpy`）与 `mprotect_lz4`（`SIGSEGV → mprotect(RW) → LZ4_decompress_safe`），直接横向对标方向 A 的 `uffd sigbus_copy`（`6.60 µs`）与 `sigbus_copy_lz4`（`6.80 µs`）。
2. **Exp B2（VMA 分裂膨胀墙与 `vm.max_map_count` 限制）**：
   - 对非连续页间隔调用 `mprotect(PROT_NONE)`，制造 `1 / 1,000 / 5,000 / 15,000 / 25,000` 个分裂 VMA（逼近 Linux 默认 `vm.max_map_count = 65,530`），测量：
     - 实际 `/proc/self/maps` VMA 数量增长；
     - `mprotect(PROT_NONE)` 换出单页延迟随 VMA 数量的恶化曲线；
     - `SIGSEGV` 缺页恢复 P50/P99 随 VMA 数量的恶化曲线。
3. **Exp B3（多线程并发缺页 `mmap_write_lock` 争用，1/2/4/8T）**：
   - 与方向 A `uffd sigbus`（per-VMA lock / `mmap_read_lock`，4T 达 `499K` / 8T `504K faults/s`）直接对比，量化 `mprotect()` 独占 `mmap_write_lock` 在多线程并发缺页下的吞吐坍塌与 P99 尾延迟。
4. **Exp B4（多页块 `4KB–64KB` + LZ4 均摊恢复）**：
   - 检验增大块大小（同时减少 VMA 分裂数与 `mprotect` 调用次数）对单线程端到端带宽的改善极限。
