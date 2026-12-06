# Design

## 审定合同（优先于下文草案）

- **M1 · 已审定：Worker 本地短租约、双向 TLS 与成员快照。** 票据模式独立启用，旧 `Allocate/MarkSent/Submit` 行为不变。认证后的 Manager 在锁内预留，锁外调用 `IssueLease`，再复核节点与实例。Worker 用本机单调钟实施 5 秒租约；票据仅携带不透明随机句柄和目标尝试身份，不传远端期限。租约绑定提交者证书身份、节点、实例、尝试键及版本化任务指纹（命令、参数、超时、ROS 域、工作目录）。鉴权失败 `UNAUTHENTICATED`/`PERMISSION_DENIED`，同键异载荷 `ALREADY_EXISTS`，首次核销过期或实例不匹配 `FAILED_PRECONDITION`，满额 `RESOURCE_EXHAUSTED`，账本写入失败 `UNAVAILABLE`。同身份同载荷重试回查既有记录，不重复启动；接受和终态均先同步落盘，无终态则冻结，账本损坏关闭准入。身份接管须由认证挑战快照确认，旧实例迟到不可切回；缺口和 Manager 重启靠成员快照恢复，预留、运行、冻结按尝试键求并集。每次快照更新本实例签发屏障 `snapshot_fence`；旧屏障的迟到请求不得再签发。仅在权威快照覆盖未决操作时释放预留；调度锁内禁止 IO。
- **M2 · 已审定：原子 fd 封闭。** Linux 使用 `posix_spawn_file_actions_addclosefrom_np(3)`，macOS 使用 `POSIX_SPAWN_CLOEXEC_DEFAULT`。首批覆盖 Ubuntu 24.04/glibc 2.39 和实测 macOS arm64；不支持或动作设置失败时拒绝启动，禁止父进程枚举回退。管道两端先移出 0–2 后再配置标准流；验收并发打开、标准流原先关闭、并发启动、取消/超时和回收。
- **M3 · ABI 验收。** 320 字节、字段偏移及两个仓的网卡名 `uint64_t ifname_words[2]` 同步锁定；本地 `char[16]` 与整型数组用 `memcpy` 转换，共享载荷仅按声明类型原子访问。CPU/内存组无窗口计数；调度及网卡各有计数。健康判断使用原采样时间，不能用发布时刻覆盖旧值。已映射热读取、路径探测/重映射、样本年龄分别测量，不承诺未测时延。可选回调探针、未核实来源的链路指标不作为交付门槛，不得补造读数。

## Context

`monitor_system` 已完成 M0–M10 全部基线模块与三节点容量上限过滤实验（见 `proposal.md`）。本设计在不改动既有 gRPC 字段号、不破坏 Redis/MySQL 存储契约与 macOS 本地可编译性的前提下，将跨进程机载只读遥测导出、`cpustat` 多租约管理、eBPF 入队表有界化以及两阶段票据原子准入收敛为确定性实现。

## Goals / Non-Goals

**Goals:**
- 为同机异构消费者（如 ROS 2 车端健康监控进程）提供固定 320 字节纯 C ABI、带配对内存栅栏与逐项单调时钟年龄的只读共享内存快照；
- 消除 `cpustat` 多文件并发改周期互相覆盖及未释放映射导致的 1 ms 定时器滞留；
- 消除 eBPF `runqlat` 入队哈希表长期运行饱和风险，并提供可选 ELF `build-id` 校验的用户态回调耗时探针；
- 建立 `Allocate` 一次性票据签发、Worker 单临界区幂等核销占槽、重启未知槽冻结、连续无缺口事件水位校准及子进程非标准继承 fd 全封闭机制。

**Non-Goals:**
- 不实现多 Manager 分布式一致性协议（维持单 Manager 内存锁无 IO 架构）；
- 不修改 Redis Hash/Stream Key 名与 MySQL 四张表结构；
- 不移除 `kmod/cpustat` 或 `MysqlWriter`（保持 CI 全量回归兼容）。

## Decisions

1. **跨进程共享页采用平坦定宽 C 标量 + `__atomic_*` 显式栅栏，而非 `std::atomic<T>` 成员或 `memcpy`**：
   - **原因**：在 C++17 标准下 `std::atomic<T>` 并非隐式生命周期类型，直接跨进程 `mmap` 后强转指针调用成员函数存在标准灰区且不兼容纯 C 读取端；而普通非原子 `memcpy` 在并发读写下构成 C++ 数据竞争 UB。
   - **数据流与线程归属**：仅由 `Worker` 的单 `Collector` 采集线程（1 Hz 常态）担任 `/dev/shm/lm_edge_telemetry` 唯一写者。写者置奇 `seq` 后执行 `__atomic_thread_fence(__ATOMIC_RELEASE)`，再逐标量 `__atomic_store_n(..., __ATOMIC_RELAXED)` 更新载荷与各组 `sample_mono_ns`，最后以 `__ATOMIC_RELEASE` 置偶；同机任意只读消费者线程先以 `__ATOMIC_ACQUIRE` 读偶 `seq`，以 `__ATOMIC_RELAXED` 读载荷，执行 `__atomic_thread_fence(__ATOMIC_ACQUIRE)` 后复查 `seq`（上限 100 次）。若读者读到新代任意字段，两道栅栏通过该原子字段建立同步，保证末次 `seq` 必观察到新奇数从而拒绝跨代撕裂快照。写者启动重建时先写 `<path>.tmp.<pid>` 再 `rename` 切换，读者比对 `(st_dev, st_ino)` 无缝重映射。

2. **`kmod/cpustat` 维护逐 `struct file` 带 10 s TTL 的自旋锁链表**：
   - **原因**：原实现用 `file->private_data = 1` 布尔标记并在任意改过周期的 fd `release` 时直接重置全局周期为 1 s，既不支持双消费者交错急救采样，也无法防御映射未解除导致的定时器常驻 1 ms。
   - **实现**：`ioctl` 与软中断回调在同一 IRQ 安全锁保护下重算未过期周期；回调不得睡眠，关闭时同步移除实例。持锁时间与租约规模待 Linux 实测。

3. **Worker `AdmissionController` 单一互斥临界区与未知槽保守冻结**：
   - **线程归属**：`WorkerTask` gRPC 线程池各线程在 `Submit` 与 `QueryAttempt` 入口竞争同一把本机 `admission_mu_`（不与 1 Hz `Collector` 线程共享锁）。在同一临界区内顺序执行 `(job_id, attempt_id)` 幂等查表 → 一次性票据核验 → `running_slots + frozen_unknown_slots + 1 <= max_concurrent` 判断 → 同步本地 `ACCEPT` 持久记录后登记占槽，释放锁后再阻塞执行 `posix_spawn` 子进程。
   - **重启对账**：若 Worker 在落盘 `ACCEPT` 后崩溃重启，启动扫描对没有持久终态的遗留条目计入 `frozen_unknown_slots`，宁可保守少接单也绝不超卖物理槽位。

4. **对采集开销、上报频率、存储写入量与 Manager 调度锁持有时间的影响评估**：
   - **采集开销**：分别测定发布耗时、已映射快照读取、重映射和样本年龄；不复用历史 `/dev/cpustat` 基准。
   - **上报频率与存储写入量**：`Collector.Report` 维持 1 Hz 不变，仅在 `Sample` 增加 3~4 个整型/浮点标量（约 24 字节），Redis/MySQL 写入批次数与表行数零增长；
   - **Manager 持锁约束**：`NodeTable::mu_` 持有期间禁止 IO；临界区耗时待测。

## Risks / Trade-offs

- **[Risk] 并发打开与 spawn 竞态**：见 M2，未证实的闭合方案不纳入交付。
- **[Trade-off] 未知残留槽位默认保守冻结而非盲目强杀** → **Mitigation**：默认冻结配额防止误杀重用 PID，通过 `QueryAttempt` 返回 `FROZEN`。
