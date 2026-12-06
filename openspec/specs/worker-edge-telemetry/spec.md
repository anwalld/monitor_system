# worker-edge-telemetry Specification

## Purpose
定义 Worker 通过固定布局只读共享内存页向同机外部安全控制进程低开销导出本机调度延迟、CPU/内存余量与各网卡链路质量及逐项采样年龄的行为契约，保障并发读取一致性与实例切换连续性。

## Requirements

### Requirement: 跨进程只读遥测共享页布局与生命周期
当 `worker.yaml` 配置 `edge_telemetry_path` 非空（Linux 默认建议 `/dev/shm/lm_edge_telemetry`）时，Worker SHALL 创建并周期刷新一块至少 4096 字节（结构体有效载荷固定为 320 字节、64 字节缓存行对齐）的共享内存文件，文件权限 SHALL 允许同机非特权消费者只读映射（`0644`），头部包含魔数 `0x4C4D544C`、ABI 版本 `1`、结构体字节长度 `320`、32 位序列计数 `seq` 与 64 位非零 `writer_instance_id`。初始化或重建共享页时，Worker MUST 先写入同目录临时文件完成头部初始化后再通过 `rename` 原子替换目标路径。`edge_telemetry_path` 为空字符串（默认）时，Worker MUST NOT 创建该共享文件。

#### Scenario: 原子创建与只读映射校验
- **WHEN** Worker 配置 `edge_telemetry_path` 启动并完成首次采集，外部读者以 `O_RDONLY` 打开并对该 `fd` 执行 `fstat` 与 `PROT_READ` 映射
- **THEN** `st_size` 不小于 320，魔数为 `0x4C4D544C`，ABI 版本为 `1`，`writer_instance_id` 非 0

#### Scenario: 写者重启实例切换
- **WHEN** 读者已映射旧共享页，Worker 重启并以 `rename` 替换同名路径为新的共享页实例
- **THEN** 读者检测到路径 `(st_dev, st_ino)` 变化后自动重新映射，读到新的 `writer_instance_id` 与递增偶数 `seq`

### Requirement: 配对内存栅栏与有界重试快照读取
Worker SHALL 作为单个共享页实例的唯一写者：每次发布 MUST 先将 `seq` 置为奇数，紧接着在修改任何载荷字段前执行 `RELEASE` 线程内存栅栏，再以原子写更新各定宽标量载荷与单调时钟采样时戳 `sample_mono_ns`，最后以 `RELEASE` 语义将 `seq` 置为偶数。读者每次读取 MUST 先以 `ACQUIRE` 语义读取 `seq` 确认偶数，再以原子读读取全部标量载荷，随后在复查 `seq` 前执行 `ACQUIRE` 线程内存栅栏，仅当前后两次 `seq` 相等时采纳快照；单次读取重试上限 SHALL 为 100 次，超过上限仍未取得一致偶数快照时 MUST 返回失败而不阻塞。

#### Scenario: 并发读写无跨代混合快照
- **WHEN** 写线程高频循环更新两个满足固定代数不变量的关联标量字段，读线程并发循环读取 100000 次
- **THEN** 所有返回成功的读取结果均满足同代不变量，无跨代撕裂数据，且在 ThreadSanitizer 下零数据竞争告警

#### Scenario: 写者停留在奇数代时有界退出
- **WHEN** 共享页中的 `seq` 处于奇数（模拟写者写入中途崩溃）
- **THEN** 读者在最多 100 次重试后立即返回读取失败，不会死循环

### Requirement: 逐项单调时钟样本年龄标记
共享页中的调度延迟组、CPU/内存组以及最多 4 块网卡组 SHALL 各自携带独立的 `CLOCK_MONOTONIC` 纳秒级采样时间戳 `sample_mono_ns` 与有效位标志；仅调度组和网卡组携带窗口计数，使外部消费者能够独立判定每类指标的新鲜度并识别发布线程受压停更导致的陈旧快照。

#### Scenario: 区分有效新鲜指标与未启用指标
- **WHEN** Worker 启用了 CPU/内存采集但关闭了 `runq` 采集并刷新共享页
- **THEN** CPU/内存组的有效位被置位且 `cpu_sample_mono_ns` 随每次采集单调递增，调度延迟组的 `LM_TELEMETRY_VALID_RUNQLAT` 位为 0
