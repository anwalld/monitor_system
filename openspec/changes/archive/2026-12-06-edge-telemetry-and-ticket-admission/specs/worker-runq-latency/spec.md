# Spec Delta

## ADDED Requirements

### Requirement: 有界 LRU 入队表与进程退出清理
内核 eBPF 程序的任务入队时间表 SHALL 使用 `BPF_MAP_TYPE_LRU_HASH`（容量上限 `10240`），并 SHALL 挂载 `tp_btf/sched_process_exit` 在线程退出时主动删除其遗留入队记录，避免长生命周期休眠或异常退出线程占满哈希表；同时内核程序 SHALL 通过可映射全局数据段（`BPF_F_MMAPABLE`）维护最新调度事件单调时钟时间戳供用户态无系统调用读取。

#### Scenario: 短命线程风暴下哈希表不饱和死锁
- **WHEN** 主机连续创建并销毁超过 20000 个短生命周期线程后继续运行常规负载
- **THEN** 后续新建线程的排队延迟仍能正常写入直方图，不会因历史退出线程残留键占满表容量而持续全量丢弃

### Requirement: 可选绑定 build-id 的回调耗时观测
Worker SHALL 支持默认关闭的可选 `rclcpp_uprobe` 配置（包含目标共享库绝对路径、符号名与可选 `expected_build_id`）。未配置时 Worker MUST NOT 加载或挂载任何 `uprobe`；配置非空 `expected_build_id` 时，Worker MUST 在挂载前解析目标 ELF 文件的 `.note.gnu.build-id` 并与预期值比对，不匹配时记录警告并跳过挂载，匹配成功时采集回调耗时 P99 并填入 `Sample.rclcpp_cb_p99_us`。

#### Scenario: 默认不启用零开销
- **WHEN** `worker.yaml` 未配置 `rclcpp_uprobe`
- **THEN** Worker 不挂载任何用户态探针，`Sample.has_rclcpp_cb_p99_us()` 为 false

#### Scenario: build-id 不匹配安全跳过
- **WHEN** 配置了存在共享库路径但 `expected_build_id` 与文件实际 ELF build-id 不一致
- **THEN** Worker 记录包含 build-id 不匹配的警告日志，跳过 uprobe 挂载且其余指标正常采集
