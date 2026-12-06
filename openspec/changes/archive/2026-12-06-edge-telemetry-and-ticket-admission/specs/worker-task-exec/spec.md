# Spec Delta

## ADDED Requirements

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
