# worker-task-exec Specification

## Purpose
Worker 接收客户端直接提交的任务，在本机执行白名单里的命令，把接收与完成事件上报给 Manager，并把结果返回给客户端。

## Requirements

### Requirement: 任务服务的启用与配置
Worker SHALL 只在 `task.enabled: true` 时在 `task.listen`（默认 `0.0.0.0:50052`）提供 `WorkerTask` 服务。配置项及默认值：`allowed_commands: []`、`token: ""`（环境变量 `LM_TASK_TOKEN` 非空时覆盖）、`max_concurrent: 0`（表示 2 × 核数）、`default_timeout_s: 300`、`max_timeout_s: 3600`、`output_tail_bytes: 4096`。`allowed_commands` 中的项 MUST 是绝对路径，否则 Worker 启动失败并在错误信息中给出该项。

#### Scenario: 默认关闭
- **WHEN** 配置中没有 `task` 段
- **THEN** Worker 不监听 50052 端口，其余行为与 M4 相同

#### Scenario: 非法白名单
- **WHEN** `allowed_commands` 包含 `sleep`
- **THEN** Worker 启动失败，错误信息包含 `sleep`

### Requirement: Submit 请求校验
`WorkerTask.Submit(TaskReq{task_id, command, args, timeout_s})` SHALL 依次校验，失败时不执行命令、不上报事件：
- task_id 为空或超过 128 字节：`INVALID_ARGUMENT`。
- 配置了 token 而 metadata `authorization` 不等于 `Bearer <token>`：`UNAUTHENTICATED`。
- `command` 不在 `allowed_commands` 中（完全匹配）：`PERMISSION_DENIED`。
- `timeout_s` 超过 `max_timeout_s`：`INVALID_ARGUMENT`。

#### Scenario: 不在白名单
- **WHEN** 白名单为 `[/bin/sleep]`，提交 `/bin/rm`
- **THEN** 返回 `PERMISSION_DENIED`，不执行任何命令

#### Scenario: token 错误
- **WHEN** 配置 token 为 `s3cret`，请求不带 authorization
- **THEN** 返回 `UNAUTHENTICATED`

### Requirement: 并发上限
同时执行的任务数达到 `max_concurrent` 时，新的 Submit SHALL 上报 FAILED 事件并返回 `RESOURCE_EXHAUSTED`，不执行命令。

#### Scenario: 超过并发
- **WHEN** `max_concurrent` 为 1，一个 `/bin/sleep 2` 正在执行时再提交一个任务
- **THEN** 第二个返回 `RESOURCE_EXHAUSTED`，Manager 收到它的 FAILED 事件

### Requirement: 执行与结果
通过校验的任务 SHALL：
1. 先把 RECEIVED 事件放入发送队列（不等待发送完成）。
2. 用 `posix_spawn` 执行 `command args...`：子进程自成进程组，stdin 为 `/dev/null`，stdout 与 stderr 接到同一管道，环境变量只有 `PATH=/usr/local/bin:/usr/bin:/bin` 和 `LM_TASK_ID`。
3. `timeout_s` 为 0 时使用 `default_timeout_s`；到时 SHALL 向整个进程组发送 SIGKILL。客户端取消请求时同样杀掉进程组，返回 `CANCELLED`。
4. 主进程退出后，若有后台子孙进程仍占着输出，再等 100 ms 收尾，然后杀掉整个进程组：任务以主进程为准。
5. 返回 `TaskResult`：`exit_code`（正常退出为退出码；被信号杀死为 128 + 信号；超时为 −1；无法启动为 −2；被取消为 −3，此时 gRPC 返回 `CANCELLED`）、`stdout_tail`（输出的最后 `output_tail_bytes` 字节）、`exec_ms`（从启动到回收子进程）。
6. `exit_code` 为 0 时上报 DONE，否则上报 FAILED；事件带 `exec_ms`。

#### Scenario: 正常执行
- **WHEN** 提交 `/bin/sh -c "echo hi; exit 3"`（`/bin/sh` 在白名单中）
- **THEN** 返回 OK，`exit_code` 为 3，`stdout_tail` 为 `hi\n`；Manager 先后收到 RECEIVED 和 FAILED

#### Scenario: 超时
- **WHEN** 提交 `/bin/sh -c "sleep 100 & sleep 100"`，`timeout_s` 为 1
- **THEN** 约 1 秒后返回 `exit_code` −1，两个 sleep 进程都已退出

#### Scenario: 后台进程不拖住任务
- **WHEN** 提交 `/bin/sh -c "sleep 100 & echo started"`
- **THEN** 1.5 秒内返回，`exit_code` 为 0，`stdout_tail` 为 `started\n`

#### Scenario: 输出截断
- **WHEN** 命令输出 10000 字节，`output_tail_bytes` 为 4096
- **THEN** `stdout_tail` 是最后 4096 字节

### Requirement: 子进程不继承 Worker 的能力
在 Linux 上，Worker SHALL 在启动任务服务前清空自身的 ambient capability 集合，使任务子进程的有效能力集为空。

#### Scenario: 能力隔离
- **WHEN** 以 systemd 单元（ambient 授予 CAP_NET_RAW、CAP_BPF、CAP_PERFMON）运行的 Worker 执行 `/bin/grep Cap /proc/self/status`
- **THEN** 输出中 `CapEff` 与 `CapAmb` 都为 0

### Requirement: 任务事件可靠发送
任务事件 SHALL 由独立线程按入队顺序发送 `Collector.OnTaskEvent`，每次截止 500 ms，失败时重试，每个事件最多尝试 3 次（重试前分别等 200 ms、400 ms），仍失败则丢弃并计数。队列容量 1024，满时丢弃最旧的事件并计数。

#### Scenario: Manager 短暂不可用
- **WHEN** Manager 第一次调用返回 UNAVAILABLE，第二次成功
- **THEN** 事件只送达一次，丢弃计数不变

### Requirement: Probe
`WorkerTask.Probe(ProbeReq{seq})` SHALL 在任务服务开启时立即返回 `ProbeResp{seq}`，不校验 token。`WorkerTask.Rescue` 的行为见 `worker-rescue`。

#### Scenario: 探测
- **WHEN** 调用 Probe，seq 为 42
- **THEN** 返回 seq 42

### Requirement: 提交尝试幂等查重
Worker 处理 `WorkerTask.Submit` 时 SHALL 按 `(job_id, attempt_id)`（均为空或 0 时退化为 `(task_id, 0)`）在准入临界区内先查询本机已登记记录：若该尝试已处于运行态或已结束，SHALL 直接幂等返回既有状态或首次记录的 `TaskResult`，MUST NOT 重复核销槽位或再次启动子进程。

**实施范围：** 准入与回查遵循 `design.md` 审定的 mTLS 票据模式；旧路径保持原行为。

#### Scenario: 相同尝试重复提交幂等返回
- **WHEN** 同一 `(job_id, attempt_id)` 的已完成请求因客户端超时重试再次调用 `Submit`
- **THEN** Worker 直接返回首次记录的 `TaskResult`，不再次执行命令

### Requirement: 单一临界区一次性票据核销与原子占槽
当配置 `task.require_ticket: true` 或请求携带 `AdmissionTicket` 时，Worker SHALL 在同一准入互斥临界区内校验票据目标 `node_id`、本实例 `worker_incarnation`、经 mTLS 验证的提交者、任务指纹、本机单调时间期限及未核销状态，校验失败 MUST 返回 `PERMISSION_DENIED` 或 `FAILED_PRECONDITION`。通过后 SHALL 核验 `running_slots + frozen_unknown_slots + 1 <= max_concurrent`：超限时 MUST 返回 `RESOURCE_EXHAUSTED` 并上报 `FAILED`，且 MUST NOT 标记票据已核销或写入接受记录；未超限时在同一临界区内同步持久化 `ACCEPT`、标记票据已核销并递增 `running_slots` 后方可启动子进程。

#### Scenario: 两个不同尝试并发竞争最后一槽
- **WHEN** `max_concurrent` 为 1 且当前空闲，两个持有不同有效票据与不同 `attempt_id` 的请求同时到达 `Submit`
- **THEN** 恰好一个请求获准执行并占槽，另一个请求返回 `RESOURCE_EXHAUSTED` 且未在本地产生 `RUNNING` 记录

### Requirement: 崩溃未知槽冻结与 QueryAttempt 回查
当开启强制票据模式时（必须配置 `task.ledger_path`），Worker 启动任务服务前 SHALL 扫描本地持久账本：对仅有接受记录而无持久终态记录的遗留条目，SHALL 计入 `frozen_unknown_slots` 扣减可用并发配额。`WorkerTask.QueryAttempt(AttemptQueryReq{job_id, attempt_id, task_id})` SHALL 返回 `UNKNOWN`、`RUNNING`、`SUCCEEDED`、`FAILED` 或 `FROZEN` 状态及已知退出码。

#### Scenario: 重启后未决记录冻结配额
- **WHEN** `max_concurrent` 为 2，本地账本中存在 1 条未终结且进程状态未知的遗留记录，Worker 重启后收到新的 `Submit`
- **THEN** `QueryAttempt` 对该遗留记录返回 `FROZEN`，新任务最多只能同时运行 1 个，第 2 个并发新任务返回 `RESOURCE_EXHAUSTED`

### Requirement: 子进程封闭非标准继承描述符与隔离环境注入
`posix_spawn` 启动任务子进程时 SHALL 显式关闭除标准流 `0`、`1`、`2` 以外父进程中所有未带 `FD_CLOEXEC` 的打开文件描述符。当 `TaskReq.ros_domain_id` 在 `[1, 232]` 范围内时，Worker SHALL 向子进程环境变量注入 `ROS_DOMAIN_ID=<值>`。非空 `attempt_work_dir` MUST 在配置工作根目录内（拒绝符号链接导致的越界），合规则注入 `LM_ATTEMPT_DIR`，否则返回 `INVALID_ARGUMENT`。原子 fd 关闭按 `design.md` 选定的平台方案，失败不得启动任务。

#### Scenario: 父进程存在未设 CLOEXEC 的打开文件
- **WHEN** 父进程预先打开一个不带 `O_CLOEXEC` 的临时文件描述符 `fd >= 3`，再通过 `run_task` 启动子进程检查该描述符状态
- **THEN** 子进程内对该 `fd` 调用 `fcntl(fd, F_GETFD)` 返回 `-1` 且 `errno == EBADF`
