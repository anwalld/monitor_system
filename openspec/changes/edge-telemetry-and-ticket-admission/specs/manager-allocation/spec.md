# Spec Delta

## ADDED Requirements

### Requirement: 签发绑定实例纪元的一次性准入票据
票据模式下 `Allocate` SHALL 接收 `job_id (5)`、`attempt_id (6)`、`task_fingerprint (7)`，在锁外通过 mTLS 向认证 Worker 请求其本地 5 秒租约，复核节点与实例后通过 `AllocateResp.ticket (3)` 返回租约。票据 MUST 绑定尝试和 Worker 实例，不使用跨机时钟或 `ticket_secret`。旧路径不变。

#### Scenario: 分配返回绑定纪元的票据
- **WHEN** 节点 w1 已上报 `worker_incarnation = 99`、`max_concurrent = 4`，客户端携带 `job_id = "sim-shard-3"`、`attempt_id = 2` 调用 `Allocate`
- **THEN** 返回的 `AllocateResp.ticket` 中 `node_id` 为 `"w1"`、`worker_incarnation` 为 `99`、`job_id` 为 `"sim-shard-3"`、`attempt_id` 为 `2`

#### Scenario: 计入节点冻结槽位跳过满载候选
- **WHEN** 节点 w1 上报 `max_concurrent = 2`、`running_slots = 2`（含重启冻结槽），即使 Manager 当前新分在途账为 0，且 w2 已对账、空闲正常
- **THEN** `Allocate` 判定 w1 已满并返回 w2
