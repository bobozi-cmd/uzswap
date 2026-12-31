# uzswap 工具链与实验环境基线

## 1. 项目背景与目标

- **项目定位**：用户态 `zswap`（`uzswap`）探索项目。
- **核心目标**：
  1. 实现用户态内存压缩交换系统，在关键指标（吞吐、尾延迟、内存压缩比/节省率）上力求与内核 `zswap` / `swap` 打平，尽可能超越系统默认能力；
  2. 或找到用户态机制具备明显优势的应用场景（如应用语义感知、定制内存池/slab、异步批量压缩与预取等）。

## 2. 工作区与代码仓库

- **本地工作区**：`/Users/zwb/Codes/uzswap-ws`
  - `.inkloop/task.db`：Inkloop 项目任务库（工作区根目录）。
  - `docs/env-and-tools.md`：本文件（登记为 Inkloop 全局信息）。
  - `uzswap/`：Git 代码仓库。
- **分支规范**：
  - **`remake-main`**：重构主干分支，**后续所有 MR / PR 均合入 `remake-main`**（不直接修改历史 `main`）。
  - `main`：保留初始 `README.md`；`origin/u1` ~ `origin/u6.3`、`origin/test_compress` 为早期原型代码。
- **语言与编码约束**：
  - 核心代码使用 **C++17** 标准（`-std=c++17`，与 `ubuntu24-cpp17` 基础镜像默认工具链及 `clangd` 配置保持一致）。

## 3. 项目管理工具：Inkloop

- **本机 CLI**：`/Users/zwb/.local/bin/inkloop`（在 `/Users/zwb/Codes/uzswap-ws` 下默认读写 `.inkloop/task.db`）。
- **常用命令**：
  - 读取精简视图：`inkloop show --brief --json`
  - 查看节点详情：`inkloop show N-01 --json`
  - 更新节点：`inkloop update N-01 --body "..." --status active|done|blocked|todo`
  - 维护全局信息：`inkloop global list` / `inkloop global sync A-01 --node N-xx`

## 4. 开发与实验宿主机：`ub26-y7000`

- **连接方式**：`ssh ub26-y7000`（已配置免密登录）。
- **远端约定工作目录**：`/home/bobozi/Documents/uzswap-ws`（`~/Documents/uzswap-ws`，已创建；用于存放 `pokey.yaml`、代码同步/克隆及实验脚本与结果）。
- **硬件配置**：Intel Core i5-8300H（4C/8T）、22Gi RAM、8Gi Swap、NVIDIA GeForce GTX 1050 Ti。
- **系统与内核**：Ubuntu 26.04.1 LTS（Resolute Raccoon），`Linux 7.0.0-48-generic x86_64`。
- **关键内核与系统状态（基线快照）**：
  - Docker Daemon：`29.1.3`（正常运行）。
  - 内核 `zswap` 参数（`/sys/module/zswap/parameters/*`）：`enabled=N`、`compressor=lzo`、`max_pool_percent=20`、`accept_threshold_percent=90`、`shrinker_enabled=Y`。
  - `vm.unprivileged_userfaultfd = 0`（容器内若使用 `userfaultfd`，需依赖 `CAP_SYS_PTRACE` 或在宿主机开启该 sysctl）。
  - `perf` 权限（`pokey doctor` 检查项）：当前 `kernel.perf_event_paranoid = 4`（需调至 `1`）、`kernel.kptr_restrict = 1`（火焰图需 kernel 符号时调至 `0`）。

## 5. 实验环境维护工具：`pokeymans` (`pokey`)

- **项目地址**：https://github.com/bobozi-cmd/pokeymans
- **宿主机安装路径**：`/home/bobozi/miniconda3/bin/pokey`（当前版本 `0.1.0`；非交互式 SSH 执行需将 `/home/bobozi/miniconda3/bin` 加入 `PATH`）。
- **核心能力**：
  - 通过 `pokey.yaml` 声明容器实验环境，支持 `run`（运行时 bootstrap / 镜像构建）和 `dev`（VS Code Dev Container）两种模式；
  - 默认开启 `perf` 能力（注入 `SYS_PTRACE`、`PERFMON`、`seccomp=unconfined`），日志与 profile 持久化到 `~/.local/state/pokeymans/logs/${pod-name}` -> `/var/log/${pod-name}`；
  - `ub26-y7000` 本地已有 `pokeymans-base/ubuntu24-cpp17:latest` 基础镜像（内置 GCC 13、Clang、CMake、Ninja、GDB、LLDB、Valgrind、strace 等）。
- **实验容器配置（已就绪）**：
  - 配置文件：`uzswap/pokey.yaml`（已提交至 `remake-main` 分支，宿主机克隆路径 `/home/bobozi/Documents/uzswap-ws/uzswap`）。
  - 容器名称：`pokey-uzswap-run`（`run` + `debug: true` 模式，挂载 `./:/workspace`，日志/profile 持久化至 `~/.local/state/pokeymans/logs/uzswap` -> `/var/log/uzswap`）。
  - 容器内已验证组件：GCC 13 / Clang / CMake / Ninja、压缩库头文件（`lz4` / `zstd` / `lzo2` / `zlib`）、`gtest` / `google-benchmark`、`redis-server` / `redis-benchmark`、`stress-ng`、`numactl`、宿主机挂载的 `/usr/local/bin/perf`，以及容器内直接可用 `userfaultfd` 系统调用（由 `SYS_PTRACE` + `seccomp=unconfined` 赋予）。
- **常用命令**：`pokey doctor` / `pokey init` / `pokey up` / `pokey exec` / `pokey status` / `pokey down`。
