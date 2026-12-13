# linux-monitor · Linux cluster monitoring and task scheduling

**English** · [简体中文](README.zh-CN.md)

[![CI](https://github.com/anwalld/monitor_system/actions/workflows/ci.yml/badge.svg)](https://github.com/anwalld/monitor_system/actions/workflows/ci.yml) · [MIT](LICENSE) · C++17 · gRPC · eBPF · Python 3.11 · Vue 3

Each Worker samples CPU usage, scheduling latency, available memory and network interface quality once per second. The Manager uses weighted sampling to select a Worker based on load, in-flight tasks and remaining capacity. Clients submit tasks directly to the selected Worker, keeping large inputs and results off the Manager.

[Quick start](#quick-start) · [Architecture](#architecture) · [Tickets and robotics](#tickets-and-robotics) · [Benchmarks](#benchmarks) · [Build](#build) · [Tests](#tests) · [Reference](#reference) · [Repository layout](#repository-layout)

## Quick start

### Sample a single host

Build the Linux binaries with Docker from the repository root. The first build downloads dependencies. The default configuration can read CPU data from `/proc/stat` without a kernel module or database.

```bash
git clone https://github.com/anwalld/monitor_system.git
cd monitor_system
docker build -f deploy/docker/builder.Dockerfile -t lm-builder .
docker run --rm --init -v "$PWD":/src -w /src lm-builder bash -ec '
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build-linux -j 4
  ctest --test-dir build-linux --output-on-failure
'
docker run --rm -it -v "$PWD":/src:ro -w /src lm-builder \
  ./build-linux/worker/worker -c config/worker.yaml --dry-run
```

Check the JSON stream for `node_id`, an increasing `seq`, `cpu_busy` and `mem_avail_ratio`. Press Ctrl+C to exit. Containers without permission to load kernel probes or open raw sockets may omit some metrics. With `--dry-run`, the Worker prints samples without registering with the Manager.

### Start the Manager and dashboard

Install Docker Compose v2 on a Linux host. Follow the [deployment guide](deploy/README.md) to copy the environment file and set `REDIS_PASSWORD`, `MYSQL_ROOT_PASSWORD`, `MYSQL_PASSWORD` and optionally `API_TOKEN`. The deployment exposes Redis and MySQL ports. Use a controlled network and restrict external access.

```bash
cd deploy
cp -n .env.example .env
# Edit .env before starting the services
docker compose up -d --build --wait
docker compose ps
curl -fsS http://127.0.0.1/api/health
cd ..
```

Open the Manager host on port 80 in a browser. If you change `HTTP_PORT`, update both the health check and browser URL. The `redis` field in the response indicates whether hot storage is available. The dashboard lists no nodes until a Worker connects.

### Connect a Worker

Run [check-worker-host.sh](deploy/check-worker-host.sh) on the target to check the kernel, BTF and network interfaces. On the build host, prepare `build-linux/worker/worker` for the target architecture and configure SSH and passwordless sudo. Replace the example address and hostname below.

```bash
deploy/install-worker.sh -m 192.0.2.10:50051 -u ubuntu worker1 worker2
```

The installer builds and loads cpustat on the target, installs a systemd service and preserves existing configuration. Check reporting with `systemctl status lm-worker` and `journalctl -u lm-worker -n 50`. To run tasks, enable the task service in [worker.yaml](config/worker.yaml) and configure allowed commands and authentication.

## Architecture

```mermaid
flowchart LR
  client[Client] -->|Allocate| manager[Manager]
  client -->|Submit| worker[Worker]
  worker -->|Report / OnTaskEvent| manager
  manager -->|Probe / Rescue| worker
  manager --> redis[(Redis hot data)]
  manager --> mysql[(MySQL aggregates and task records)]
  manager -->|REST / WebSocket| web[Vue dashboard]
  redis --> ai[AI service]
  mysql --> ai
  ai -->|Diagnostics and daily reports| mysql
  ai -->|Optional forecast factor| manager
  ai -->|Q&A and diagnostics| web
```

| Component | Implementation |
| --- | --- |
| Collection | [cpustat](kmod/cpustat/) shared page, [eBPF](bpf/) scheduling latency and [per-interface probes](worker/netprobe/) |
| Scheduling | The [node table](manager/ingest/node_table.cpp) tracks state and capacity. The [allocation service](manager/api/scheduler_service.cpp) selects nodes and tracks in-flight tasks. |
| Storage | [Dedicated writer threads](manager/storage/) handle hot and cold data. Allocation continues during brief database outages with limited buffering. |
| Operations | The [dashboard](web/) shows nodes, events and diagnostics. The [AI service](ai/) provides Q&A, daily reports and optional load forecasts. Forecast updates are off by default. |

## Tickets and robotics

**Task admission** and **local telemetry** work independently. Both are disabled in the sample configuration. See [validation notes](docs/edge-telemetry-validation.md) for configuration constraints and test coverage.

1. For tickets, set `allocation.require_ticket` on the [Manager](config/manager.yaml) and enable `task.enabled` and `task.require_ticket` on the Worker. Configure mutual TLS and provision a private ledger in advance. Ticket mode and legacy tokens are mutually exclusive.
2. Before Allocate, the client binds the command, arguments, timeout, ROS domain and working directory using the [fingerprint rules](common/include/lm/task_fingerprint.h). Submit uses those same fields and the issued ticket. The absolute directory must be under the Worker's `task.work_root_dir`.
3. During reconciliation, the Manager queries the Worker for the final result of any task missing from a snapshot. Until confirmation, the same job and attempt ID cannot be reallocated. Other attempts can reuse released capacity.
4. For [AMR Fleet](https://github.com/anwalld/amr-fleet-ros2), point the Worker's `edge_telemetry_path` and the ROS monitor's `edge_telemetry_shm_path` at the same local [320-byte shared page](common/include/lm/lm_edge_telemetry_abi.h). Set the actual interface name and verify scheduler latency and network samples. Telemetry works with the task service disabled.

## Benchmarks

These historical runs used one VM and two containers capped at two cores each. The client submitted eight tasks per second. In each of ten runs per policy, `stress` loaded a randomly selected node for 60 seconds.

| Policy | P50 ms | P99 ms | P99 under stress (ms) | Runs in which the stressed node's share halved |
|---|---|---|---|---|
| Round robin | 437 | 1862 | 2336 | 0/10 |
| Weighted round robin | 432 | 2228 | 2392 | 0/10 |
| **Score without forecasting** | 434 | **1427** | **1773** | **10/10, median 5.8 s** |
| Score with forecasting | 427 | 1706 | 1768 | 10/10, median 6.0 s |

Under stress, P99 fell from 2336 ms with round robin to 1773 ms with scoring alone. Results varied widely across runs on three nodes and did not reach statistical significance (p = 0.15–0.64). Forecasting showed no overall benefit, so forecast updates are disabled by default. See the [first experiment](experiments/results/m10-3node/summary.md).

The scheduler also recorded roughly three times as many failures as round robin. Concentrating tasks on a few Workers hit their concurrency limits. We repeated the experiment with the same seeds and **capacity checks**. Workers now report their limits and the Manager skips nodes with no free slots.

| Policy | P99 ms | P99 under stress (ms) | Failures per run |
|---|---|---|---|
| Round robin | 1372 | 1520 | 15.8 |
| Weighted round robin | 1179 | 1465 | 12.6 |
| **Capacity-aware scoring** | **924** | **1010** | **10.8** (previously 115.6) |

Capacity-aware scoring had the fewest failures. P99 was 33% lower than round robin and its standard deviation across runs fell from 602 ms to 124 ms. Scoring beat round robin in 8–9 of 10 paired runs, still below statistical significance (p = 0.12–0.20). See the [follow-up experiment](experiments/results/cap-3node/summary.md).

## Build

Install CMake ≥ 3.20, a C++17 compiler, gRPC, Protobuf, OpenSSL, spdlog, yaml-cpp and hiredis. The Manager also uses mariadb-connector-c and Drogon. Missing dependencies produce stubs for MySQL writes or dashboard endpoints. Linux eBPF builds require clang, libbpf, libelf and bpftool. The dashboard requires Node.js 20 or newer. The build downloads redis-plus-plus and GoogleTest if missing.

<details open>
<summary><b>Ubuntu 24.04</b> (target for Worker and Manager)</summary>

```bash
sudo apt install -y build-essential cmake ninja-build pkg-config \
    libgrpc++-dev protobuf-compiler-grpc libprotobuf-dev protobuf-compiler \
    libssl-dev libspdlog-dev libyaml-cpp-dev libhiredis-dev libmariadb-dev \
    libdrogon-dev libjsoncpp-dev uuid-dev zlib1g-dev libpq-dev libsqlite3-dev libbrotli-dev \
    clang llvm libbpf-dev libelf-dev linux-tools-generic
cmake -S . -B build -G Ninja      # Check the reported eBPF and database support
cmake --build build
ctest --test-dir build --output-on-failure
```

</details>

<details>
<summary><b>macOS</b> (development builds and unit tests only, Worker requires Linux)</summary>

```bash
brew install cmake ninja grpc protobuf openssl@3 spdlog yaml-cpp hiredis
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$(brew --prefix)"
cmake --build build && ctest --test-dir build
```

</details>

<details>
<summary><b>Build for Linux in a container on macOS</b></summary>

```bash
docker build -f deploy/docker/builder.Dockerfile -t lm-builder .
docker run --rm -v "$PWD":/src -w /src lm-builder bash -c \
  'cmake -S . -B build-linux -G Ninja && cmake --build build-linux && ctest --test-dir build-linux'
```

</details>

| CMake option | Default | Description |
|------|------|------|
| `LM_BUILD_MANAGER` | ON | Build the Manager |
| `LM_BUILD_TESTS` | ON | Build unit tests |
| `LM_ENABLE_TSAN` | OFF | Enable ThreadSanitizer. Tests using gRPC are excluded in this mode. |
| `LM_ENABLE_BPF` | AUTO | AUTO enables eBPF on Linux when clang, bpftool, libbpf and BTF are available. ON requires them. OFF skips eBPF. |
| `LM_VMLINUX_BTF` | `/sys/kernel/btf/vmlinux` | BTF file used to generate `vmlinux.h` |

## Tests

```bash
# Generate the Advisor client during the AI image build
docker build -f deploy/docker/ai.Dockerfile -t lm-ai .
docker run --rm lm-ai python -m pytest -q

# Run dashboard connection regression tests and a production build
(cd web && npm ci && node --test tests/*.test.js && npm run build)
```

See [Quick start](#quick-start) for C++ tests with CTest. For storage integration tests, use isolated Redis and MySQL 8 instances, initialize tables with [init.sql](deploy/mysql/init.sql) and pass `LM_TEST_REDIS_URI`, `LM_TEST_MYSQL_HOST`, `LM_TEST_MYSQL_USER` and `LM_TEST_MYSQL_PASSWORD` to the test process. Tests skip unconfigured services. Kernel module tests require `/dev/cpustat` on a Linux host. See the [CI matrix](.github/workflows/ci.yml).

**Upgrading an existing database** — Before writing metrics, the Manager checks for `net_samples` and `last_batch_id`. Grant ALTER privileges for missing columns or have an administrator add them using the schema. Network averages are weighted by valid sample counts. After a disconnect, the single writer confirms the previous batch before writing late samples to the same bucket. In-memory buffers do not survive process exit.

## Usage

### Worker fallbacks

| Setting | Default | Behavior |
|---|---|---|
| `cpu_source` | `auto` | Read the shared page at `/dev/cpustat` if available. Otherwise warn and use `/proc/stat`. Containers can use `cgroup`. |
| `runq` | `auto` | Report scheduling latency P50, P99 and drop rate when eBPF loads. Otherwise warn and omit these three fields. |
| `nic_probe` | `auto` | Probe interfaces in `net.nics` or automatically select physical interfaces and target the default gateway. Without CAP_NET_RAW, `nics` stays empty. |

### Inspect data

Set `NODE_ID` and connection parameters in a terminal with access to the test Redis instance.

```bash
redis-cli HGETALL "node:${NODE_ID}"                # Latest metrics, score breakdown and eviction status
redis-cli ZRANGE "node:${NODE_ID}:ts" -5 -1        # Last five seconds of samples
redis-cli XREVRANGE stream:events + - COUNT 10  # Ten most recent events
```

## Reference

<details>
<summary><b>Standard task lifecycle and selection weights</b></summary>

```
Client ──Allocate──► Manager (select node, record ALLOCATED)
Client ──MarkSent──► Manager (SENT, restart acknowledgment timer)
Client ──Submit────► Worker (allowlist, token) ──OnTaskEvent RECEIVED──► Manager (RUNNING)
                     Worker finishes ───────────OnTaskEvent DONE/FAILED──► Manager (clear entry)
```

Acknowledgments time out after 30 seconds. Unsent allocations expire, while those marked sent count as unconfirmed. Execution times out after 300 seconds and increments counter T, which decays with a 10-minute half-life.

Selection weight = score × f_inflight (penalty above the node's baseline) × f_timeout (exp(−0.5·T)) × f_slow (slow start) × f_pred (AI forecast, default 1). Enable the optional Worker task service using the [deployment guide](deploy/README.md).

</details>

<details>
<summary><b>Node state machine</b></summary>

```
New → Slow start → Normal after 5 minutes
Normal → Rescue if selection probability < 0.5/N and f_timeout is minimal → Slow start (evict on disconnect)
Slow start or Normal → Evicted → Slow start after reporting resumes, 5 healthy reports in a row and a successful probe
```

- **Eviction** occurs after 3 seconds without reports, a critical threshold breach, 3 consecutive failed probes (one `Probe` per second), or an unconfirmed rate over the last 5 minutes exceeding 3 times the fleet-wide rate.
- **Slow start** raises the weight linearly from 0.2 to 1 without applying the in-flight penalty.
- **Rescue** sends one `Rescue` per millisecond for up to 10 seconds. Healthy responses reduce T quickly. Failures lower the target and end rescue early. Repeated rescues back off for 5, 10, 20, …, 60 minutes.

</details>

<details>
<summary><b>Dashboard API</b></summary>

| Endpoint | Response |
|------|------|
| `GET /api/nodes`, `/api/nodes/{id}` | Live state, score breakdown, selection probability, CPU, P99, memory, in-flight count and interface metrics |
| `GET /api/nodes/{id}/series?minutes=60&step_s=5` | One hour of data in five-second buckets, using the maximum P99 per bucket |
| `GET /api/events?limit=200`, `/api/nodes/{id}/events` | Events from `stream:events`, newest first |
| `GET /api/health` | Redis availability, no authentication required |
| `WS /ws?token=…&since=<event_id>` | Replay events after since, send a `snapshot`, then stream `node_update` every second and `event` in real time |

Send the token in `Authorization: Bearer <token>` or use `?token=` for WebSocket connections. Start the development dashboard with `VITE_MANAGER=http://127.0.0.1:8080 npm --prefix web run dev`.

</details>

<details>
<summary><b>Storage</b></summary>

- **Redis (hot)** stores current metrics and scores in `node:{id}`, per-second samples in `node:{id}:ts` and streams in `stream:metrics` and `stream:events` (MAXLEN around 10,000).
- **MySQL (cold)** uses an independent writer so outages leave scheduling and Redis operational. `node` tracks registrations, `node_event` stores individual events and `node_metrics_5m` stores one row per node per wall-clock five-minute interval. The writer batches `task` lifecycle updates every second. Late completions change `timeout` to `done`.
- **Events** include `slow_start`, `normal`, `evict`, `rescue_start`, `rescue_end` and `diagnosis`.

</details>

<details>
<summary><b>AI service</b></summary>

The standalone service reads monitoring data from Redis and MySQL and writes diagnoses and daily reports to MySQL. The Manager can allocate tasks with AI disabled.

- **Anomaly detection** runs statistical checks every second over a 10-minute window per node and metric. Three consecutive robust z-scores with |z| > 4 in the adverse direction trigger an anomaly. Events such as `evict` and `rescue_start` trigger immediately. Each node gets at most one diagnosis per 10 minutes unless severity increases.
- **LLM diagnostics** use anomalies, the last 10 minutes of metrics, state transitions, task timeouts and medians from other nodes. Pydantic validates the JSON response (severity, summary, causes, actions) with one retry. Recommendations are advisory only.
- **Models** use an OpenAI-compatible API. Configure providers and models (DeepSeek, Qwen) in `config/ai.yaml`, then select one and enter its API key in dashboard settings. Missing keys, exhausted daily token budgets and API failures fall back to statistics alone.
- **Operations Q&A** exposes six read-only tools (`list_nodes`, `get_node_metrics`, `get_node_events`, `explain_score`, `get_task_stats`, `get_diagnoses`) through dashboard function calls over SSE and an MCP server.
- **Load forecasting** uses Holt's linear exponential smoothing with a damped trend to predict CPU utilization 30 seconds ahead. The service converts this to f_pred for the Manager. Forecast updates default to off because tests showed no improvement over carrying forward the latest value.
- **Daily reports** summarize the previous day at 09:00. Code computes all figures from MySQL and checks each number in the LLM-generated prose. If any number differs, the report contains only tables.

| Endpoint via Nginx `/api/ai/` | Response |
|------|------|
| `GET /api/ai/health` | Redis/MySQL status, LLM availability and daily token usage |
| `GET /api/ai/diagnoses`, `/api/ai/diagnoses/{id}` | Diagnosis list or individual diagnosis including model context |
| `GET`/`PUT /api/ai/settings` | Provider, model and key status (last four characters only) |
| `POST /api/ai/chat` | Operations Q&A with SSE events `tool_call`, `tool_result`, `delta`, `done` |
| `GET /api/ai/predictions` | Latest prediction and one-hour MAE per node |
| `GET /api/ai/reports`, `POST /api/ai/reports/{day}` | List daily reports or regenerate a given day |

Connect the stdio MCP server to a client such as Claude Code.

```bash
claude mcp add lm-ops -- ssh "$MANAGER_HOST" \
  'sudo docker run --rm -i --network host --env-file ~/lm/deploy/.env.mcp lm-ai python -m chat.mcp_server'
```

</details>

<details>
<summary><b>Controlled experiments</b></summary>

Set `policy` in `Scheduler.Allocate` to `score` (default), `score_nopred`, `rr` (round robin) or `wrr` (smooth weighted round robin by core count). Baselines exclude only disconnected nodes and failed probes. All other steps are identical, so the four policies can alternate on one Manager.

```bash
python3 experiments/compare_data_server.py --help
python3 experiments/compare.py --help
python3 experiments/compare_stats.py --help
```

Each round uses the same seed across all four policies and mixes CPU-, I/O- and network-intensive tasks in a 2:1:1 ratio. Measurements include P50, P99, P99 under stress, throughput, failures and time for the stressed node's share to halve.

</details>

## Repository layout

```
proto/        gRPC definitions for monitoring, tasks, probes, rescue and AI forecasts
kmod/cpustat/ Kernel module publishing per-core idle time to a read-only shared page at /dev/cpustat
bpf/          eBPF run queue latency histogram
common/       Ring buffer, seqlock reader, configuration and logging
worker/       collector/  reporter/  netprobe/  task/  bench/
manager/      ingest/  scoring/  inflight/  breaker/  api/  storage/  scheduler_loop
ai/           FastAPI detection, diagnostics, Q&A, forecasts, daily reports and MCP server
web/          Vue 3, Vite and ECharts dashboard with Apple HIG styling, adaptive themes and accessibility
experiments/  lm-bench client, fault injection, evaluation scripts and controlled experiments
tests/        GoogleTest unit tests and Redis/MySQL integration tests
deploy/       Docker Compose, MySQL schema, policy routing, host checks, systemd and installers
openspec/     Requirements and milestone changes
```

## Milestones

| Stage | Scope | Validation |
|------|------|------|
| M0 | Dual-NIC policy routing, host checks, Redis/MySQL deployment | ✅ Single VM |
| M1 | Protocols, /proc collection, ring buffer, reporting, Manager writes to Redis | ✅ Single VM |
| M2 | cpustat kernel module and seqlock shared page | ✅ Read time down 99.8%, no leaks in 1,000 load/unload cycles |
| M3 | eBPF scheduling latency histogram | ✅ Distribution distance of 0.04 from BCC runqlat |
| M4 | Per-interface ICMP, TCP retransmissions and traffic | ✅ netem degradation isolated to the target interface |
| M5 | Scoring, eviction, probabilistic selection, in-flight accounting and task lifecycle | ✅ Saturated node's share fell from 60% to 0, no failures in 2,464 tasks |
| M6 | Circuit breaker, rescue, slow start, backoff and low-frequency probes | ✅ Eviction in 2.7 s, recovery via rescue in 2.2 s |
| M7 | Event stream, MySQL storage, REST/WebSocket and dashboard | ✅ Scheduling continued through a 70-second MySQL outage |
| M8 | Anomaly detection and LLM diagnostics | ✅ Detected all 16 injected faults |
| M9 | Operations Q&A via MCP, load forecasts and daily reports | ✅ Answered all 20 test questions correctly |
| M10 | Round robin and weighted round robin comparisons | ✅ Three nodes tested. Capacity checks yielded 33% lower P99 than round robin and the fewest failures. Larger runs pending. |

Each milestone maps to an [OpenSpec](https://github.com/Fission-AI/OpenSpec) change in `openspec/changes/archive/`. Current requirements live in `openspec/specs/`.

**Next step** — Repeat the comparisons and fault isolation tests with a dozen or more Workers.

## Contributors

<table>
  <tr>
    <td align="center"><a href="https://github.com/anwalld"><img src="https://github.com/anwalld.png?size=100" width="80" alt="anwalld"/><br/><b>anwalld</b></a><br/>Design, development and experiments</td>
    <td align="center"><a href="https://claude.com/claude-code"><img src="https://github.com/anthropics.png?size=100" width="80" alt="Claude"/><br/><b>Claude</b></a><br/>Pair programming (Claude Code)</td>
  </tr>
</table>

## License

[MIT](LICENSE) © 2026 anwalld
