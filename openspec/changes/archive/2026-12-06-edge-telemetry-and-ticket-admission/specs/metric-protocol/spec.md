# Spec Delta

## ADDED Requirements

### Requirement: 实例纪元与连续事件水位字段
`Sample` 消息 SHALL 追加携带 `worker_incarnation`（字段号 13，Worker 进程启动生成的非零 64 位实例标识）、`contiguous_event_seq`（字段号 14，本实例下已反映到运行槽计数且连续无缺口确认送达的最大任务事件序号）、`running_slots`（字段号 15，本机当前运行槽与冻结未知槽之和）及可选 `rclcpp_cb_p99_us`（字段号 16）。`TaskEvent` 消息 SHALL 追加携带 `worker_incarnation`（字段号 5）、`event_seq`（字段号 6，同一 Worker 实例内从 1 严格单调递增）与 `attempt_id`（字段号 7）。未携带上述新增字段的旧版消息 MUST 按零值或未设置兼容处理。

**实施范围：** 票据模式要求经 mTLS 认证；旧路径不变。快照中的覆盖水位独立于连续事件 ACK，不将被丢弃的事件伪造为已确认。

#### Scenario: 连续事件水位无缺口推进
- **WHEN** 同一 Worker 实例依次产生事件序号 1、2、3 且均收到 Manager `OnTaskEvent` 确认
- **THEN** 下一条 `Sample` 中的 `contiguous_event_seq` 为 3 且 `worker_incarnation` 与事件一致

#### Scenario: 事件发送出现缺口时水位停驻
- **WHEN** 事件 1 确认成功、事件 2 重试耗尽被丢弃、事件 3 确认成功
- **THEN** `Sample.contiguous_event_seq` 保持为 1，不跨过缺失的事件 2
