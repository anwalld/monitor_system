# 边缘遥测验收与施工门槛交接

适用变更：`edge-telemetry-and-ticket-admission`。M1、M2 的审定合同见 `design.md`；本记录区分 Monitor 实测与对端待验收事项。

## ABI 交接

- 基准头：[`common/include/lm/lm_edge_telemetry_abi.h`](../common/include/lm/lm_edge_telemetry_abi.h)。当前 SHA-256 `c4deb9932356fac71285d0d147ea884911abbd405515a3924a1a5599e68c1d88`，纯 C11、原生字节序、320 字节、64 字节对齐，头部和各 NIC 子结构的偏移均在头文件中断言。
- `robot` 的 6.1 应原样同步该头；不要手写镜像结构或更新 Robot 健康门控。本仓已校验 C11 与 C++17；已经创建 Monitor 头，但尚未在对侧仓库同步/验收。对端同步后可用 `cmp` 做逐字节对照；路径检查 `refresh` 与已映射 `read` 应独立计时。
- 读取者应按 `CLOCK_MONOTONIC` 独立校验有效位、`now >= sample` 和最大年龄。重复快照不等于新窗口；过期/无数据不得当成零负载或零丢包。NIC 目前只发布具有共同采样时间的 ICMP RTT/抖动/超时率；TCP 重传和吞吐有效位不置位，旧上报不变。

## 可复跑的验证

```sh
cmake --build build --target test_edge_telemetry_shm test_worker test_netprobe lm-edge-telemetry-bench
ctest --test-dir build --output-on-failure -R 'EdgeTelemetry|ProbeState|NicMonitor'
ctest --test-dir build/edge-telemetry-check-tsan --output-on-failure -R '^EdgeTelemetry'
./build/experiments/lm-edge-telemetry-bench
./build/experiments/lm-edge-telemetry-bench --read /dev/shm/lm_edge_telemetry
```

- 本地常规与 `-DLM_ENABLE_TSAN=ON` 各通过 4 项共享页测试。Mac 合成基准的 p50：发布 12 ns、已映射读 14 ns（均为批次均值的分位数），路径检查 8 μs、换 inode 重映射 18 μs；不是线上延迟或竞争场景结论。
- Ubuntu 24.04.5 ARM64 / `6.8.0-151-generic`：`cpustat_test` 全过，1 ms 档 1 秒内 `seq +1998`；交错关闭、打开映射不释放时到期、同一 fd 再续租均通过。1000 次装卸 `VmallocUsed +32 KiB`（阈值 64 KiB），脚本未发现模块 vmalloc 残留；stock 内核未启用 `kmemleak`，未做该项额外检查。
- 同一虚拟机启用 `LM_ENABLE_BPF=ON` 构建，短命线程测试完成 7,492,578 次线程创建与回收、无线程创建错误，BPF 丢弃计数 0；与 BCC `runqlat` 的 TVD 为 0.005（阈值 0.1）。原始串口输出在本地 `build-linux/ubuntu68/final/guest-serial.log`，不提交生成物。
- 追加真实设备验证：两项 `IntervalGuardLive` 均通过。Worker 按 1 秒周期采集，独立读者以 250 ms 间隔轮询 24 次；观察到 CPU/内存和调度延迟都有效的 20 次读数。CPU/内存组年龄 948.50–1938.02 ms，调度组 9.24–993.96 ms；NIC 在这次实验关闭。这是该采样窗口的年龄范围，不是性能承诺。日志为 `build-linux/ubuntu68/final/guest-extra-r2-serial.log`。
- 遥测专项复跑（早于后续票据与回调探针接线）：在同一 Linux 6.8 虚拟机清空构建目录，校验 `worker/main.cpp` 的 SHA-256（`ff5fc1af13a3d4277de8f933e92b8d2faf7e99039903b2dc6836fee9e2799918`）后，从该轮源码启用 BPF 重新构建。两项真实设备守卫测试通过；9,606,666 次短线程创建与回收、0 创建错误、BPF 0 丢弃，BCC TVD `0.0046`。共享页读取 24 次，有 6 次两类时间戳均推进、0 非法观测。串口日志为 `build-linux/ubuntu68/final/guest-current-r3-serial.log`；本轮未重复 1000 次装卸或 ICMP 专项。
- 独立的访客回环 ICMP 验证也通过：有应答时 RTT/超时率均有效；访客注入全超时后，只保留超时率有效位并报告 `1000000 ppm`，不把 RTT 的零占位值当成实测。日志为 `build-linux/ubuntu68/final/guest-nic-serial.log`。未测物理网卡。
- 最终全量 CTest：macOS 263 项（跳过 12）、Linux 容器 263 项（跳过 13）、macOS TSan 227 项（跳过 12），均无失败。日志分别为 `build/edge-verified-mac.log`、`build-linux/edge-verified-linux.log`、`build/edge-verified-tsan.log`。TSan 按项目配置不登记依赖未插桩 gRPC 的 RPC 测试。Redis/MySQL 在隔离服务中补跑，三个环境均 10/10（`build/edge-final-db-{mac,tsan}.log`、`build-linux/edge-final-db.log`）。两项 `/dev/cpustat` 守卫测试以目标 Linux 6.8 实跑为准，Linux 的非 Linux 探针用例在 macOS 执行。

## M1：票据、账本与对账（已实现，默认关闭）

- Manager 在锁内预留，锁外通过 mTLS 请求 Worker 签发 5 秒本地单调时钟租约，再复核实例与预留。票据绑定证书身份、尝试键和任务指纹。超时签发不立即释放预留；确认快照推进 `snapshot_fence`，迟到的旧屏障请求不能再签发。
- Worker 先同步持久化 `ACCEPT` 再启动任务；终态先落盘再释放槽位。重启时未决记录冻结，同身份同指纹重试不会再次执行。准入测试覆盖账本损坏、租约过期、同键重放、不同尝试争抢最后一槽，以及 `ACCEPT` 后不走析构即退出的进程恢复；后者不是断电或启动后杀死整个 Worker 的实验。`InflightWatermark` 覆盖重复、缺口、旧实例迟到与预留去重；`EventSender` 验证 ACK 不跨缺口。
- 本地隔离 CA 签发 Manager、Worker 和客户端三张证书，Linux 容器真实运行 `lm-bench --admission-tls`：6 个任务全部完成、0 失败，明文 `Allocate` 被拒绝。见 `build/admission-e2e/{bench-final.log,results-final.csv,manager-final.log,worker-final.log,plain-final.log}`。
- 启用前参考 `config/{worker,manager}.yaml`：配置专用 CA 和单 SAN 证书，Worker SAN 与 `node_id` 一致，并预创建 Worker 所有的私有 WAL。没有验证生产 CA 部署；WAL 暂无轮转。旧模式默认不变。

## M2：原子描述符隔离（已接入启动路径）

Linux/glibc 使用 `posix_spawn_file_actions_addclosefrom_np(3)`，macOS 使用 `POSIX_SPAWN_CLOEXEC_DEFAULT`；不支持或动作配置失败就拒绝启动，不退回父进程枚举。实测范围为 Ubuntu 24.04/glibc 2.39 和 macOS arm64。`FdIsolation` 通过真实 `run_task` 验证并发打开的普通 fd、高位 fd 和父进程标准流原先关闭；常规回归覆盖取消、超时和输出回收。

## 可选回调探针

Ubuntu 24.04.5 / Linux 6.8 上，用合成 ELF 实际加载探针：关闭和 build-id 不匹配均不报告，匹配时采到两次 P99（7680、2816 μs）。证据：`build-linux/ubuntu68/final/guest-probe-r3-serial.log`。该实验不代表生产 ROS 库的功能或性能验收；回调 P99 只走 `Sample`，不写共享页。
