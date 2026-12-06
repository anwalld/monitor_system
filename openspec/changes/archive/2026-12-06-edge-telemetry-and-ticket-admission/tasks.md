# Tasks

## 执行前必读

先逐项核对 `design.md` 的 M1–M2。阻塞项及依赖项保持未勾选；混合任务只允许做未阻塞的独立部分，整个任务不得提前勾选。验收须保留故障注入证据；不得用结构校验代替工程测试。

## 1. Proto 协议扩展与兼容校验

- [x] 1.1 在 `proto/monitor.proto` 的 `Sample` 追加 `worker_incarnation (13)`、`contiguous_event_seq (14)`、`running_slots (15)`、`optional rclcpp_cb_p99_us (16)`，在 `TaskEvent` 追加 `worker_incarnation (5)`、`event_seq (6)`、`attempt_id (7)`，保持全部既有字段号不变。
- [x] 1.2 在 `proto/task.proto` 新增 `AdmissionTicket`、`AttemptQueryReq`、`AttemptQueryResp`，在 `AllocateReq` 追加 `job_id (5)`、`attempt_id (6)`，在 `AllocateResp` 追加 `ticket (3)`，在 `TaskReq` 追加 `job_id (5)`、`attempt_id (6)`、`ticket (7)`、`ros_domain_id (8)`、`attempt_work_dir (9)`，并在 `service WorkerTask` 新增 `QueryAttempt`、`IssueLease`、`GetAdmissionSnapshot` RPC；为 `AllocateReq` 追加任务指纹字段 7。
- [x] 1.3 本地执行 `cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build --output-on-failure`，验证新生成的 Proto 代码编译通过且全部既有 M0–M10 单测零回归。

## 2. 跨进程只读遥测共享页（`common`）

- [x] 2.1 新增 `common/include/lm/lm_edge_telemetry_abi.h`（定义 320 字节、64 字节对齐的纯 C 标量结构体 `lm_edge_telemetry_shm` 及编译期 `static_assert` 偏移/大小断言）。
- [x] 2.2 新增 `common/include/lm/edge_telemetry_shm.h` 与 `common/src/edge_telemetry_shm.cpp` 并注册到 `common/CMakeLists.txt`，实现临时文件初始化加 `rename` 发布的 `EdgeTelemetryWriter`（置奇后 `__ATOMIC_RELEASE` 栅栏、逐标量原子写、置偶 `RELEASE`）与支持 `fstat` 验长、`(st_dev, st_ino)` 重映射及读载荷后 `__ATOMIC_ACQUIRE` 栅栏 100 次有界重试的 `EdgeTelemetryReader`。
- [x] 2.3 新增 `tests/test_edge_telemetry_shm.cpp`（覆盖双关联字段并发写读零撕裂、奇数代有界失败、`rename` 实例切换），在 macOS 本地同时通过常规构建与 `-DLM_ENABLE_TSAN=ON` ThreadSanitizer 测试。

## 3. 内核模块多租约与 eBPF 有界化升级（`kmod` / `bpf`）

- [x] 3.1 修改 `kmod/cpustat/cpustat_uapi.h`（新增 `CPUSTAT_LEASE_TTL_MS = 10000u`）与 `kmod/cpustat/cpustat.c`，按每个打开 `struct file` 维护带单调时钟到期时间的租约链表并在续租、到期与关闭时重算存活最短刷新周期；在 `kmod/cpustat/test/cpustat_test.c` 补充多 fd 交错关闭与 10 秒到期回落用例。
- [x] 3.2 修改 `bpf/runqlat.bpf.c` 与 `bpf/runqlat.h`，将 `start` Map 改为 `BPF_MAP_TYPE_LRU_HASH`，新增 `tp_btf/sched_process_exit` 清理退出线程，暴露 `.bss` `last_event_mono_ns` 可映射全局变量；新增默认关闭、先校验 ELF `.note.gnu.build-id` 的可选 `bpf/rclcpp_cb.bpf.c` 与 `worker/collector/rclcpp_probe.{h,cpp}`。
- [x] 3.3 【Linux】在 Ubuntu 24.04（内核 6.8）环境编译加载 `cpustat.ko` 运行 `cpustat_test` 与 `load_loop.sh`（1000 次装卸无泄漏），构建启用 `LM_ENABLE_BPF=ON` 的 `worker` 并运行短命线程风暴压测与 `compare_runqlat.py`（TVD `<= 0.1`）。

## 4. Worker 共享页接线、单临界区原子准入与 fd 封闭（`worker`）

- [x] 4.1 在 `worker/collector/collector.{h,cpp}` 与配置解析中接入可选 `edge_telemetry_path`（默认空字符串关闭）与可选 `rclcpp_uprobe`，每次 `collect_once` 同步更新逐项 `sample_mono_ns` 并发布共享页。
- [x] 4.2 新增 `worker/task/admission_controller.{h,cpp}` 并接入 `worker/CMakeLists.txt` 与 `worker/task/task_service.{h,cpp}`：生成非零 `worker_incarnation`，在单一互斥锁内实现 `(job_id, attempt_id)` 幂等查重、一次性票据核销、`running_slots + frozen_unknown_slots + 1 <= max_concurrent` 校验、票据模式要求本地 WAL 账本与恢复冻结及 `QueryAttempt` RPC。
- [x] 4.3 修改 `worker/task/event_sender.{h,cpp}` 与 `worker/reporter/reporter.{h,cpp}`，为 `TaskEvent` 赋予严格递增 `event_seq` 并跟踪连续无缺口确认水位 `contiguous_event_seq`，随 `Sample` 上报 `worker_incarnation`、`contiguous_event_seq` 与 `running_slots`。
- [x] 4.4 修改 `worker/task/task_runner.{h,cpp}`，按 M2 审定方案封闭非标准继承描述符（禁止枚举后声称全量封闭），并在 `ros_domain_id` 位于 `[1, 232]` 时注入 `ROS_DOMAIN_ID`、在 `attempt_work_dir` 位于 `work_root_dir` 之下时注入 `LM_ATTEMPT_DIR`（越出根目录返回 `INVALID_ARGUMENT`），不新增其他环境变量。
- [x] 4.5 新增 `tests/test_admission_controller.cpp` 与 `tests/test_fd_isolation.cpp`，在 macOS 本地通过常规与 TSan 构建下的 `ctest` 全量测试。

## 5. Manager 票据签发与连续水位对账（`manager`）

- [x] 5.1 修改 `manager/inflight/inflight_ledger.{h,cpp}` 与 `manager/ingest/node_table.{h,cpp}`，支持识别节点 `worker_incarnation` 重启切换结转旧未确认预扣，结合同一实例 `contiguous_event_seq` 与 `running_slots` 合并计算候选节点有效并发占用（计入冻结槽位），并以认证的成员级快照完成有序接管、缺口恢复与尝试键并集计数；严格保持 `NodeTable::mu_` 持锁零 IO。
- [x] 5.2 修改 `manager/api/scheduler_service.{h,cpp}`，在 `Allocate` 中读取 `job_id / attempt_id` 并在 `AllocateResp.ticket` 签发 `AdmissionTicket`（通过双向 TLS 调用 Worker 发放本地短租约，禁止在调度锁内执行 RPC）。
- [x] 5.3 新增 `tests/test_inflight_watermark.cpp`，更新 `experiments/lm_bench.cpp` 透传返回票据，在本地与【Linux】容器构建下运行全套 `ctest --output-on-failure` 验证全部通过。
