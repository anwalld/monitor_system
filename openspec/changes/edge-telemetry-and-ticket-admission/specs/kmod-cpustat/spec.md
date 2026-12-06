# Spec Delta

## MODIFIED Requirements

### Requirement: 刷新周期与 ioctl
默认刷新周期 SHALL 为 1 秒，加载时可用模块参数 `interval_us` 修改（不小于 1000）。刷新 SHALL 在软中断上下文执行，不占用硬中断时间。模块 SHALL 为每个打开的设备文件描述（`struct file`）维护独立的高频周期请求与 `10000 ms` 单调时钟租约到期时间（`CPUSTAT_LEASE_TTL_MS = 10000`）：ioctl `CPUSTAT_SET_INTERVAL`（参数为微秒）SHALL 更新当前打开文件描述的请求周期并将租约续期至当前时刻加 10 秒，参数小于 1000 时 MUST 返回 EINVAL 且周期不变；每次续租、定时器回调发现租约到期或打开文件被最后释放时，模块 SHALL 在所有未到期的活跃打开文件请求周期中取最小值作为生效刷新周期（无活跃未到期请求时恢复为加载时的默认周期），下一次刷新起生效并同步更新共享页的 `interval_us`。

#### Scenario: 改为 1 毫秒
- **WHEN** 进程对 `/dev/cpustat` 调用 `CPUSTAT_SET_INTERVAL(1000)`
- **THEN** 共享页 `interval_us` 变为 1000，偶数 `seq` 每秒增加约 2000（误差 10% 以内）

#### Scenario: 参数过小
- **WHEN** 调用 `CPUSTAT_SET_INTERVAL(500)`
- **THEN** 返回 EINVAL，`interval_us` 保持原值

#### Scenario: 改周期的进程崩溃
- **WHEN** 单个进程把周期改为 1000 微秒后被 `kill -9`
- **THEN** 文件描述释放后共享页 `interval_us` 恢复为 1000000

#### Scenario: 多文件描述交错关闭取最短存活周期
- **WHEN** 打开文件 A 设周期为 1000 微秒、打开文件 B 设周期为 2000 微秒，随后关闭文件 A 而保持文件 B 打开且未到期
- **THEN** 关闭 A 前 `interval_us` 为 1000，关闭 A 后 `interval_us` 变为 2000，再关闭 B 后恢复为 1000000

#### Scenario: 租约到期自动回落默认周期
- **WHEN** 进程调用一次 `CPUSTAT_SET_INTERVAL(1000)` 后保持 fd 与映射不关闭但超过 10 秒不再续期
- **THEN** 租约到期后 `interval_us` 自动恢复为默认周期 1000000
