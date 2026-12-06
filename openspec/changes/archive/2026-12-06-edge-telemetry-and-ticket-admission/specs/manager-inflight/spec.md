# Spec Delta

## ADDED Requirements

### Requirement: Worker 实例纪元切换与连续事件水位校准
Manager MUST 通过认证的 `GetAdmissionSnapshot` 挑战确认节点、新实例和覆盖水位；仅已确认的当前实例可更新事件与样本，旧模式不变。连续 ACK 不等于成员状态。Manager 重启、检测到缺口或遇到未知 RPC 结果时，MUST 先获取权威快照再做对账；未完成对账的节点不参与分配。有效占用 MUST 按 `(job_id, attempt_id)` 求预留、运行和冻结的并集，快照未覆盖的预留不得释放。所有对账 IO 均在调度锁外。

#### Scenario: 不同实例的乱序上报不能释放预扣
- **WHEN** w1 尚有旧实例未决预扣，Manager 收到另一实例的样本但未确认接管与对账
- **THEN** 不因实例 ID 不同或数值更大而清除旧预扣；乱序旧实例事件也不得切回旧账本
