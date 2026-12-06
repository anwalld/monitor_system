# Proposal

## 交付范围与施工门槛

M1–M2 已审定，按 `design.md` 的认证、回查和平台策略实施。新票据模式配置双向 TLS 与本地持久账本，并增加 Manager 到 Worker 的本地租约和对账快照 RPC；旧路径保持原样。

## Why

本次变更为 **M10 之后的协同加固演进**，影响模块包括 `proto`、`kmod`、`bpf`、`common`、`worker`、`manager` 与 `tests`。当前系统在与同机 ROS 2 车端安全控制节点及多车无头仿真回归分片联动时存在四处收敛缺口：（1）缺乏供同机跨语言/跨进程消费者读取已映射快照且带逐项指标年龄校验的统一只读遥测共享页，同时 `cpustat` 内核模块在多打开文件并发请求高频周期或映射延迟释放时缺乏独立租约保护；（2）eBPF `runqlat` 哈希入队表在长寿命未切回线程积累下可能饱和，缺乏 `LRU_HASH` 与进程退出清理；（3）`Allocate → Submit` 之间缺少绑定 Worker 实例纪元的一次性票据、本机单临界区幂等占槽、崩溃未知槽配额冻结与连续事件水位对账；（4）`posix_spawn` 尚未显式封闭父进程可能残留的非 `FD_CLOEXEC` 文件描述符。

## What Changes

- **`proto`（追加兼容扩展，不修改任何已发布字段号）**：
  - `proto/monitor.proto`：`Sample` 追加 `worker_incarnation (13)`、`contiguous_event_seq (14)`、`running_slots (15)`、`optional rclcpp_cb_p99_us (16)`；`TaskEvent` 追加 `worker_incarnation (5)`、`event_seq (6)`、`attempt_id (7)`。
  - `proto/task.proto`：新增 `AdmissionTicket`、`AttemptQueryReq`、`AttemptQueryResp`；`AllocateReq` 追加 `job_id (5)`、`attempt_id (6)`；`AllocateResp` 追加 `ticket (3)`；`TaskReq` 追加 `job_id (5)`、`attempt_id (6)`、`ticket (7)`、`ros_domain_id (8)`、`attempt_work_dir (9)`；`WorkerTask` 服务新增 `QueryAttempt` 一元 RPC。
- **`common` 与 `worker/collector`（跨进程只读遥测页）**：
  - 新增 `common/include/lm/lm_edge_telemetry_abi.h`（固定 320 字节纯 C 标量 ABI）与 `common/include/lm/edge_telemetry_shm.h`、`common/src/edge_telemetry_shm.cpp`（写端置奇后 `__ATOMIC_RELEASE` 栅栏配对读端读载荷后 `__ATOMIC_ACQUIRE` 栅栏、100 次有界重试读、`rename` 原子实例切换）；`Collector` 支持可选配置 `edge_telemetry_path` 同步发布本机遥测。
- **`kmod/cpustat`（逐文件独立 TTL 高频租约）**：
  - 将 `kmod/cpustat/cpustat.c` 的周期控制升级为按打开 `struct file` 维护带 `10000 ms` 到期上限的独立租约链表，每次续租、到期或关闭时重算存活最短刷新周期。
- **`bpf` 与 `worker/collector`（有界 LRU、退出清理与可选回调剖析）**：
  - `bpf/runqlat.bpf.c` 入队表改为 `BPF_MAP_TYPE_LRU_HASH`，新增 `tp_btf/sched_process_exit` 清理退出任务，暴露 `BPF_F_MMAPABLE` 全局最新事件时间戳，并新增默认关闭、先核验 ELF `build-id` 的可选 `librclcpp.so` `uprobe` 探针。
- **`worker/task` 与 `manager`（两阶段票据原子准入、未知槽冻结与 fd 封闭）**：
  - Worker 新增 `AdmissionController` 在单一互斥临界区内完成 `(job_id, attempt_id)` 幂等查重、一次性票据核销、`running_slots + frozen_unknown_slots + 1 <= max_concurrent` 校验与强制票据模式的本地 WAL 落盘，提供 `QueryAttempt` 回查；`task_runner.cpp` 的非标准 fd 封闭须通过 M2；
  - Worker `EventSender` 维护单调 `event_seq` 与连续无缺口确认水位 `contiguous_event_seq`；Manager `Scheduler.Allocate` 签发 `AdmissionTicket`，`NodeTable` 与 `InflightLedger` 按 `worker_incarnation` 与连续水位对齐有效并发占用。

## Capabilities

### New Capabilities
- `worker-edge-telemetry`: Worker 将本机调度延迟、CPU/内存余量与各网卡链路质量通过 320 字节平坦 C ABI 只读共享内存页（附逐项单调时钟采样年龄与配对内存栅栏）导出给同机外部进程消费。

### Modified Capabilities
- `kmod-cpustat`: 将单全局标志周期恢复修改为按每个打开文件描述维护带 10 秒 TTL 的独立高频租约并取存活最短刷新周期。
- `worker-runq-latency`: 入队表升级为有界 `LRU_HASH` 并增加进程退出清理、内核可映射全局活跃时间戳及可选绑定 `build-id` 的 `librclcpp.so` 回调耗时观测。
- `metric-protocol`: 在上报样本与任务事件协议中追加实例纪元、连续无缺口事件水位、运行槽数、尝试序号与可选回调分位数。
- `worker-task-exec`: 支持两阶段一次性票据核销、同一临界区幂等占槽、重启未知槽冻结、`QueryAttempt` 状态回查、封闭全部非标准继承 fd 及受控注入 `ROS_DOMAIN_ID`。
- `manager-allocation`: `Scheduler.Allocate` 支持接收逻辑作业与尝试标识并签发一次性 `AdmissionTicket`，同时计入节点上报的运行与冻结槽占用。
- `manager-inflight`: 支持识别 Worker 实例纪元切换清理旧预扣，并结合同一实例连续无缺口事件水位校准在途槽数。

## Impact

- **兼容性**：
  - **Proto / gRPC**：全部新增字段均采用全新字段号（`Sample 13..16`、`TaskEvent 5..7`、`AllocateReq 5..6`、`AllocateResp 3`、`TaskReq 5..9`），保留原有字段号与默认零值语义；`task.require_ticket` 默认 `false`、`edge_telemetry_path` 默认 `""`、`rclcpp_uprobe` 默认关闭，新旧版本 Manager、Worker 与 `lm-bench` 混跑及既有全部 M0–M10 单测均 100% 兼容。
  - **Redis Key 与 MySQL 表结构**：本次不改动任何既有 Redis Key 结构或 MySQL 表 Schema，无需数据库迁移。
- **不在本次范围**：
  - 不实现 Manager 多副本高可用选举；
  - 不在 `monitor_system` 仓库内引入任何 ROS 2 编译依赖；
  - 不修改 AI 服务（`ai/`）与前端看板（`web/`）页面组件。
