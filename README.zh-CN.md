# linux-monitor · Linux 集群监控与任务调度

[English](README.md) · **简体中文**

[![CI](https://github.com/anwalld/monitor_system/actions/workflows/ci.yml/badge.svg)](https://github.com/anwalld/monitor_system/actions/workflows/ci.yml) · [MIT](LICENSE) · C++17 · gRPC · eBPF · Python 3.11 · Vue 3

Worker 每秒采集 CPU、调度延迟、可用内存和网卡质量。Manager 结合节点负载、在途任务和剩余并发容量，按权重抽样选择 Worker。客户端拿到地址后直连 Worker 提交任务，因此大块输入和执行结果无需经过 Manager。

[快速开始](#快速开始) · [架构](#架构) · [票据与机器人联动](#票据与机器人联动) · [实测结果](#实测结果) · [构建](#构建) · [测试](#测试) · [参考](#参考) · [目录](#目录)

## 快速开始

### 在一台机器上看采样

从仓库根目录使用 Docker 构建 Linux 版本。首次构建需要下载依赖。默认配置支持从 `/proc/stat` 读取 CPU 数据，无需先加载内核模块或启动数据库。

```bash
git clone https://github.com/anwalld/monitor_system.git
cd monitor_system
docker build -f deploy/docker/builder.Dockerfile -t lm-builder .
docker run --rm --init -v "$PWD":/src -w /src lm-builder bash -ec '
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build-linux -j 4
  ctest --test-dir build-linux --output-on-failure
'
docker run --rm -it -v "$PWD":/src:ro -w /src lm-builder \
  ./build-linux/worker/worker -c config/worker.yaml --dry-run
```

看到持续输出的 JSON 样本后，检查 `node_id`、递增的 `seq`、`cpu_busy` 和 `mem_avail_ratio`。按 Ctrl+C 退出。普通容器缺少内核探针或原始套接字权限时，部分指标可能缺失。`--dry-run` 只打印采样，不向 Manager 注册。

### 启动 Manager 和看板

在 Linux 主机上安装 Docker Compose v2。按[部署说明](deploy/README.md)复制环境文件并填写 `REDIS_PASSWORD`、`MYSQL_ROOT_PASSWORD`、`MYSQL_PASSWORD`，按需设置 `API_TOKEN`。部署用的 Redis 和 MySQL 会发布端口，请在受控网络中运行并限制外部访问。

```bash
cd deploy
cp -n .env.example .env
# 编辑 .env 后启动服务
docker compose up -d --build --wait
docker compose ps
curl -fsS http://127.0.0.1/api/health
cd ..
```

默认在浏览器打开 Manager 主机的 80 端口。自定义 `HTTP_PORT` 后，健康检查和浏览器地址都要换端口。检查响应中的 `redis` 字段确认热存储是否可用。Worker 尚未接入时，看板的节点列表为空。

### 接入 Worker

在目标机上执行 [check-worker-host.sh](deploy/check-worker-host.sh) 检查内核、BTF 和网卡。在构建机上准备与目标机架构一致的 `build-linux/worker/worker`，配置好 SSH 和免密 sudo 后执行以下命令。将示例地址和主机名替换为实际值。

```bash
deploy/install-worker.sh -m 192.0.2.10:50051 -u ubuntu worker1 worker2
```

安装脚本会在目标机编译并加载 cpustat，安装 systemd 服务并保留已有配置。用 `systemctl status lm-worker` 和 `journalctl -u lm-worker -n 50` 检查上报。需要执行任务时，再在 [worker.yaml](config/worker.yaml) 开启任务服务并设置允许执行的命令和认证方式。

## 架构

```mermaid
flowchart LR
  client[客户端] -->|Allocate| manager[Manager]
  client -->|Submit| worker[Worker]
  worker -->|Report / OnTaskEvent| manager
  manager -->|Probe / Rescue| worker
  manager --> redis[(Redis 热数据)]
  manager --> mysql[(MySQL 聚合与任务记录)]
  manager -->|REST / WebSocket| web[Vue 看板]
  redis --> ai[AI 服务]
  mysql --> ai
  ai -->|诊断与日报| mysql
  ai -->|可选预测因子| manager
  ai -->|问答与诊断| web
```

| 模块 | 关键实现 |
| --- | --- |
| 采集 | [cpustat](kmod/cpustat/) 共享页、[eBPF](bpf/) 调度延迟、[多网卡探测](worker/netprobe/) |
| 调度 | [节点表](manager/ingest/node_table.cpp) 维护状态和容量，[分配服务](manager/api/scheduler_service.cpp) 选择节点并记录在途任务 |
| 存储 | [独立写线程](manager/storage/) 处理热数据和冷数据。数据库短暂断开时，分配仍可继续，缓冲容量有限 |
| 运维 | [看板](web/) 展示节点、事件和诊断，[AI 服务](ai/) 提供问答、日报和可选负载预测，预测推送默认关闭 |

## 票据与机器人联动

**任务准入**与**同机遥测**可分别启用，样例配置默认关闭两者。配置约束和验证范围见[边缘遥测与票据验收记录](docs/edge-telemetry-validation.md)。

1. 启用票据时，在 [Manager](config/manager.yaml) 设置 `allocation.require_ticket`，在 Worker 启用 `task.enabled` 和 `task.require_ticket`，配置双向 TLS 并预建私有账本。票据模式与旧 token 互斥。
2. 客户端在 Allocate 前按[指纹规则](common/include/lm/task_fingerprint.h)绑定命令、参数、超时、ROS 域和工作目录。Submit 使用同一组字段和签发的票据。指定的绝对目录须位于 Worker 配置的 `task.work_root_dir` 下。
3. Manager 对账时，若任务从快照消失，会向 Worker 查询最终结果。等待确认期间，同一个作业和尝试编号不能再次分配，其它尝试可使用已释放的容量。
4. 如需接入 [AMR Fleet](https://github.com/anwalld/amr-fleet-ros2)，让 Worker 的 `edge_telemetry_path` 和 ROS 监控节点的 `edge_telemetry_shm_path` 指向同机同一份 [320 字节共享页](common/include/lm/lm_edge_telemetry_abi.h)。配置实际网卡名并检查调度延迟和网络样本是否有效。纯遥测不要求开启任务服务。

## 实测结果

以下为仓库中保存的历史实验。一台虚拟机和两个限 2 核的容器共同执行任务，速率为每秒 8 个任务。每组 10 轮，每轮随机选择一个节点，用 `stress` 持续施压 60 秒。

| 组 | P50 ms | P99 ms | 干扰期 P99 ms | 干扰节点占比降到一半 |
|---|---|---|---|---|
| 轮询 | 437 | 1862 | 2336 | 0/10 次 |
| 加权轮询 | 432 | 2228 | 2392 | 0/10 次 |
| **本系统（不带预测）** | 434 | **1427** | **1773** | **10/10 次，中位 5.8 秒** |
| 本系统（带预测） | 427 | 1706 | 1768 | 10/10 次，中位 6.0 秒 |

与轮询相比，未开启预测的调度策略在干扰期将 P99 从 2336 ms 降至 1773 ms。三节点下轮间波动大，统计上还不显著（p 0.15–0.64），负载预测没有带来提升，所以默认不推送。明细见 [`experiments/results/m10-3node/summary.md`](experiments/results/m10-3node/summary.md)。

这轮实验里本系统的失败数反而是轮询的约 3 倍：任务集中到少数节点时撞上了 Worker 的并发上限。之后加上**并发上限感知**（Worker 上报上限，Manager 跳过在途已满的节点），用同样的种子复跑：

| 组 | P99 ms | 干扰期 P99 ms | 失败/次 |
|---|---|---|---|
| 轮询 | 1372 | 1520 | 15.8 |
| 加权轮询 | 1179 | 1465 | 12.6 |
| **本系统** | **924** | **1010** | **10.8**（修正前 115.6） |

本系统失败数降到三组最少，P99 比轮询低 33%，轮间标准差从 602 ms 降到 124 ms；逐轮配对 8–9/10 轮优于轮询，p 0.12–0.20，仍不算显著。明细见 [`experiments/results/cap-3node/summary.md`](experiments/results/cap-3node/summary.md)。

## 构建

依赖：CMake ≥ 3.20、C++17 编译器、gRPC、Protobuf、OpenSSL、spdlog、yaml-cpp、hiredis；Manager 另需 mariadb-connector-c 和 Drogon（缺少时 MySQL 写入、看板接口编为桩）；eBPF 需 clang、libbpf、libelf、bpftool（仅 Linux）；看板需 Node.js 20 或更新版本。redis-plus-plus 和 GoogleTest 找不到时自动下载构建。

<details open>
<summary><b>Ubuntu 24.04</b>（Worker 与 Manager 的目标环境）</summary>

```bash
sudo apt install -y build-essential cmake ninja-build pkg-config \
    libgrpc++-dev protobuf-compiler-grpc libprotobuf-dev protobuf-compiler \
    libssl-dev libspdlog-dev libyaml-cpp-dev libhiredis-dev libmariadb-dev \
    libdrogon-dev libjsoncpp-dev uuid-dev zlib1g-dev libpq-dev libsqlite3-dev libbrotli-dev \
    clang llvm libbpf-dev libelf-dev linux-tools-generic
cmake -S . -B build -G Ninja      # 检查输出中的 eBPF 和数据库支持状态
cmake --build build
ctest --test-dir build --output-on-failure
```

</details>

<details>
<summary><b>macOS</b>（开发机，能编译和跑单元测试，Worker 只能在 Linux 上运行）</summary>

```bash
brew install cmake ninja grpc protobuf openssl@3 spdlog yaml-cpp hiredis
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$(brew --prefix)"
cmake --build build && ctest --test-dir build
```

</details>

<details>
<summary><b>在 macOS 上用容器跑 Linux 构建</b></summary>

```bash
docker build -f deploy/docker/builder.Dockerfile -t lm-builder .
docker run --rm -v "$PWD":/src -w /src lm-builder bash -c \
  'cmake -S . -B build-linux -G Ninja && cmake --build build-linux && ctest --test-dir build-linux'
```

</details>

| CMake 选项 | 默认 | 说明 |
|------|------|------|
| `LM_BUILD_MANAGER` | ON | 编译 Manager |
| `LM_BUILD_TESTS` | ON | 编译单元测试 |
| `LM_ENABLE_TSAN` | OFF | 开启 ThreadSanitizer（用到 gRPC 的测试在该模式下不注册） |
| `LM_ENABLE_BPF` | AUTO | AUTO：Linux 上找到 clang、bpftool、libbpf 和 BTF 时启用；ON：缺少时报错；OFF：不编译 |
| `LM_VMLINUX_BTF` | `/sys/kernel/btf/vmlinux` | 生成 `vmlinux.h` 用的 BTF 文件 |

## 测试

```bash
# AI 镜像构建期间生成 Advisor 客户端
docker build -f deploy/docker/ai.Dockerfile -t lm-ai .
docker run --rm lm-ai python -m pytest -q

# 看板连接回归和生产构建
(cd web && npm ci && node --test tests/*.test.js && npm run build)
```

C++ 的 CTest 命令见[快速开始](#快速开始)。要运行存储集成测试，使用隔离的 Redis 和 MySQL 8 测试库，按 [init.sql](deploy/mysql/init.sql) 初始化表，并把 `LM_TEST_REDIS_URI`、`LM_TEST_MYSQL_HOST`、`LM_TEST_MYSQL_USER`、`LM_TEST_MYSQL_PASSWORD` 传给测试进程。未配置服务时对应测试会跳过。内核模块测试需要 Linux 主机提供 `/dev/cpustat`。完整构建矩阵见 [CI](.github/workflows/ci.yml)。

**升级旧库**时，Manager 首次写指标前检查 `net_samples` 和 `last_batch_id`。缺列时需有 ALTER 权限，也可由管理员预先按表定义补齐。网络均值按有效网络样本数合并。单写线程会先确认上次断线的批次，再写入同桶迟到样本。内存缓冲无法在进程退出后恢复。

## 使用

### Worker 的自动降级

| 配置项 | 默认 | 行为 |
|---|---|---|
| `cpu_source` | `auto` | 有 `/dev/cpustat` 读共享页，否则回退 `/proc/stat` 并警告；容器内可用 `cgroup` |
| `runq` | `auto` | 能加载 eBPF 就上报调度延迟 P50、P99、丢弃率，否则只警告，样本不带这三个字段 |
| `nic_probe` | `auto` | 按 `net.nics` 配置探测；不配时自动选物理网卡、以默认网关为目标；缺 CAP_NET_RAW 时 `nics` 留空 |

### 查看数据

在能访问测试 Redis 的终端中设置实际的 `NODE_ID` 和连接参数。

```bash
redis-cli HGETALL "node:${NODE_ID}"                # 最新指标、分数明细与剔除状态
redis-cli ZRANGE "node:${NODE_ID}:ts" -5 -1        # 最近 5 秒样本
redis-cli XREVRANGE stream:events + - COUNT 10  # 最近 10 条事件
```

## 参考

<details>
<summary><b>普通模式的任务流程与选择权重</b></summary>

```
客户端 ──Allocate──► Manager（选节点，记账 ALLOCATED）
客户端 ──MarkSent──► Manager（SENT，确认计时重新开始）
客户端 ──Submit────► Worker（白名单、token）──OnTaskEvent RECEIVED──► Manager（RUNNING）
                     Worker 执行完 ──────────OnTaskEvent DONE/FAILED──► Manager（销账）
```

确认超时 30 秒（没 MarkSent 的作废，MarkSent 了的计“未确认”），执行超时 300 秒（超时计数 T 加一，按 10 分钟半衰期衰减）。

选择权重 = 分数 × f_inflight（在途量超过自身基线时降权）× f_timeout（exp(−0.5·T)）× f_slow（慢启动）× f_pred（AI 预测，默认 1）。Worker 的任务服务默认关闭，开启方法见 [deploy/README.md](deploy/README.md)。

</details>

<details>
<summary><b>节点状态机</b></summary>

```
新节点 ─► 慢启动 ──5 分钟──► 正常 ──选中概率 < 0.5/N 且 f_timeout 最小──► 急救 ──► 慢启动
            │                 │                                         （失联则剔除）
            └──── 剔除条件 ────┴──► 剔除 ──重新上报、连续 5 次正常、探测成功──► 慢启动
```

- **剔除条件**：3 秒没有上报、关键指标越限、低频探测（每秒一次 `Probe`）连续 3 次失败、最近 5 分钟未确认比例超过全体 3 倍。
- **慢启动**：权重从 0.2 线性升到 1，期间不叠加在途降权。
- **急救**：每 1 ms 一条 `Rescue`，最长 10 秒；健康则快速压低超时计数 T，有失败就下调目标、尽快结束。反复急救按 5、10、20 … 60 分钟退避。

</details>

<details>
<summary><b>看板接口</b></summary>

| 接口 | 内容 |
|------|------|
| `GET /api/nodes`、`/api/nodes/{id}` | 节点实时状态：状态、分数明细、选中概率、CPU、P99、内存、在途、各网卡 |
| `GET /api/nodes/{id}/series?minutes=60&step_s=5` | 最近 1 小时曲线，降采样到每 5 秒一个点（P99 取桶内最大） |
| `GET /api/events?limit=200`、`/api/nodes/{id}/events` | `stream:events` 里的事件，新的在前 |
| `GET /api/health` | 不鉴权，返回 Redis 是否可用 |
| `WS /ws?token=…&since=<事件 id>` | 先补发 since 之后的事件，再发 `snapshot`；之后每秒 `node_update`，事件实时 `event` |

token 放在 `Authorization: Bearer <token>` 或（WebSocket）`?token=`。开发看板：`VITE_MANAGER=http://127.0.0.1:8080 npm --prefix web run dev`。

</details>

<details>
<summary><b>存储</b></summary>

- **Redis（热数据）**：`node:{id}` 最新指标与分数、`node:{id}:ts` 秒级样本、`stream:metrics`、`stream:events`（MAXLEN 约 1 万）。
- **MySQL（冷数据，独立写线程，挂掉不影响调度和 Redis）**：`node` 节点登记；`node_event` 每条事件；`node_metrics_5m` 每节点每 5 分钟一行（按墙上时间对齐）；`task` 任务生命周期，按 1 秒合并写入，超时后迟到的完成会把 `timeout` 改成 `done`。
- **事件种类**：`slow_start`、`normal`、`evict`、`rescue_start`、`rescue_end`、`diagnosis`。

</details>

<details>
<summary><b>AI 服务</b></summary>

AI 服务独立运行，从 Redis 和 MySQL 读取监控数据，将诊断和日报写入 MySQL。关闭 AI 后，Manager 仍可分配任务。

- **异常检测**（每秒，纯统计）：每节点每指标 10 分钟窗口，稳健 z 分数 |z| > 4 连续 3 个点算异常，只看变坏方向；`evict`、`rescue_start` 等直接算异常。同一节点 10 分钟只诊断一次，严重度升级除外。
- **LLM 诊断**：把异常、最近 10 分钟指标、状态转移、任务超时、其他节点中位数交给 LLM，按 JSON schema 输出（severity、summary、causes、actions），pydantic 校验，不合格重试一次。只给建议，不执行操作。
- **模型接入**：OpenAI 兼容接口，厂商与模型在 `config/ai.yaml`（DeepSeek、通义千问），看板“设置”页选择并填写 API Key。缺 Key、超出每日 token 预算或调用失败时，诊断只含统计结果。
- **运维问答**：六个只读工具（`list_nodes`、`get_node_metrics`、`get_node_events`、`explain_score`、`get_task_stats`、`get_diagnoses`），看板经 SSE 用函数调用使用；同一套工具也是 MCP server。
- **负载预测**：阻尼趋势的 Holt 线性指数平滑预测 30 秒后的 CPU 忙碌度，换算为 f_pred 推给 Manager。验收时没有优于“当前值当预测”的朴素基线，默认不推送。
- **日报**：每天 09:00 汇总前一天，数字全部由代码从 MySQL 算出；LLM 只写正文，写完逐个核对数字，对不上就只发表格。

| 接口（经 Nginx `/api/ai/`） | 内容 |
|------|------|
| `GET /api/ai/health` | Redis/MySQL 状态、LLM 是否启用、当日 token |
| `GET /api/ai/diagnoses`、`/api/ai/diagnoses/{id}` | 诊断列表、单条诊断（含发给模型的上下文） |
| `GET`/`PUT /api/ai/settings` | 厂商与模型、Key 是否已配置（只返回末 4 位） |
| `POST /api/ai/chat` | 运维问答，SSE 事件 `tool_call`、`tool_result`、`delta`、`done` |
| `GET /api/ai/predictions` | 每节点最新预测与 1 小时 MAE |
| `GET /api/ai/reports`、`POST /api/ai/reports/{day}` | 日报列表、重新生成某天日报 |

MCP server（stdio）接入 Claude Code 等客户端：

```bash
claude mcp add lm-ops -- ssh "$MANAGER_HOST" \
  'sudo docker run --rm -i --network host --env-file ~/lm/deploy/.env.mcp lm-ai python -m chat.mcp_server'
```

</details>

<details>
<summary><b>对照实验</b></summary>

`Scheduler.Allocate` 的 `policy` 字段可选 `score`（默认）、`score_nopred`、`rr`（轮询）、`wrr`（按核数的平滑加权轮询）。对照策略只排除失联和探测失败的节点，其余流程相同，四组可以在同一台 Manager 上交替跑。

```bash
python3 experiments/compare_data_server.py --help
python3 experiments/compare.py --help
python3 experiments/compare_stats.py --help
```

工作负载为 CPU 密集、IO 密集、网络密集按 2:1:1 混合，同一轮四组用同一种子；指标包括 P50、P99、干扰期 P99、吞吐、失败，以及干扰节点占比降到一半的时间。

</details>

## 目录

```
proto/        gRPC 协议：monitor（上报）、task（任务/探测/急救）、advisor（AI 预测）
kmod/cpustat/ 内核模块：定时把每核空闲时间写进只读共享页 /dev/cpustat
bpf/          eBPF 程序：run queue 排队延迟直方图
common/       环形缓冲、seqlock 读端、配置、日志
worker/       collector/  reporter/  netprobe/  task/  bench/
manager/      ingest/  scoring/  inflight/  breaker/  api/  storage/  scheduler_loop
ai/           AI 服务（FastAPI）：检测、诊断、问答工具、负载预测、日报、MCP server
web/          Vue 3 + Vite + ECharts 看板（Apple HIG 风格，自适应明暗与无障碍）
experiments/  压测客户端 lm-bench、故障注入与评估脚本、对照实验
tests/        GoogleTest 单元测试与 Redis、MySQL 集成测试
deploy/       docker-compose、MySQL 表结构、策略路由与自检脚本、systemd、安装脚本
openspec/     需求规格与按里程碑划分的变更记录
```

## 里程碑

| 阶段 | 内容 | 验收 |
|------|------|------|
| M0 | 双网卡策略路由、主机自检、Redis/MySQL 编排 | ✅ 单台虚拟机 |
| M1 | proto、/proc 采集、环形缓冲、上报、Manager 写 Redis | ✅ 单台虚拟机 |
| M2 | cpustat 内核模块 + seqlock 共享页 | ✅ 读取耗时 −99.8%，1000 次加载卸载无泄漏 |
| M3 | eBPF 调度延迟直方图 | ✅ 与 bcc runqlat 分布距离 0.04 |
| M4 | 多网卡 ICMP 探测、TCP 重传率、流量 | ✅ netem 弱网只影响对应网卡 |
| M5 | 评分、剔除、概率选择、在途账、任务流程 | ✅ 打满节点占比 60% → 0，2464 任务无失败 |
| M6 | 熔断、急救、慢启动、退避、低频探测 | ✅ 2.7 秒剔除，2.2 秒急救恢复 |
| M7 | 事件流、MySQL 冷数据、REST/WebSocket、看板 | ✅ MySQL 断开 70 秒调度不受影响 |
| M8 | 异常检测、LLM 诊断 | ✅ 16 次注入全部检出 |
| M9 | 运维问答（MCP）、负载预测、日报 | ✅ 问答 20 题全对 |
| M10 | 与轮询、加权轮询对照 | ✅ 三节点完成；加并发上限感知后 P99 低 33%、失败最少；待更大规模重跑 |

每个里程碑对应一个 [OpenSpec](https://github.com/Fission-AI/OpenSpec) 变更，归档在 `openspec/changes/archive/`，当前需求规格在 `openspec/specs/`。

**后续计划**：十几台 Worker 规模下重跑对照实验与故障隔离。

## 贡献者

<table>
  <tr>
    <td align="center"><a href="https://github.com/anwalld"><img src="https://github.com/anwalld.png?size=100" width="80" alt="anwalld"/><br/><b>anwalld</b></a><br/>设计、开发、实验</td>
    <td align="center"><a href="https://claude.com/claude-code"><img src="https://github.com/anthropics.png?size=100" width="80" alt="Claude"/><br/><b>Claude</b></a><br/>结对编程（Claude Code）</td>
  </tr>
</table>

## 许可证

[MIT](LICENSE) © 2026 anwalld
