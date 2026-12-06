// worker：采集节点指标并每秒上报给 Manager。
// 用法：worker [-c config/worker.yaml] [--dry-run]
//   --dry-run  不连接 Manager，把每条样本以 JSON 打印到标准输出

#include <unistd.h>
#include <sys/random.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>
#include <spdlog/spdlog.h>

#include "collector/collector.h"
#include "collector/proc_readers.h"
#include "collector/runq_probe.h"
#include "collector/rclcpp_probe.h"
#include "collector/shm_cpu_source.h"
#include "netprobe/nic_monitor.h"
#include "lm/admission_tls.h"
#include "lm/clock.h"
#include "lm/config.h"
#include "lm/log.h"
#include "reporter/reporter.h"
#include "task/task_service.h"

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true); }

std::string default_node_id() {
  char host[256] = {};
  if (::gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0') return "worker";
  return host;
}

// 按 cpu_source 配置创建 CPU 来源：auto 优先共享页、失败回退 /proc；shm 失败返回空；proc 直接用 /proc；
// cgroup（M10）用 cgroup v2 的使用量与配额，给按配额限核的容器节点用，失败返回空。
std::unique_ptr<lm::worker::CpuSource> make_cpu_source(const std::string& mode) {
  if (mode == "proc") {
    spdlog::info("CPU 来源：/proc/stat（配置 cpu_source=proc）");
    return std::make_unique<lm::worker::ProcCpuSource>();
  }
  if (mode == "cgroup") {
    try {
      auto cg = std::make_unique<lm::worker::CgroupCpuSource>();
      spdlog::info("CPU 来源：cgroup v2（可用 {:.2f} 核，上报 {} 核）", cg->quota_cores(), cg->cores());
      return cg;
    } catch (const std::exception& e) {
      spdlog::critical("cpu_source=cgroup 但无法使用：{}", e.what());
      return nullptr;
    }
  }
  try {
    auto shm = std::make_unique<lm::worker::ShmCpuSource>();
    spdlog::info("CPU 来源：cpustat 共享页 {}（刷新周期 {}us）", shm->path(), shm->interval_us());
    return shm;
  } catch (const std::exception& e) {
    if (mode == "shm") {
      spdlog::critical("cpu_source=shm 但无法使用 cpustat 共享页：{}", e.what());
      return nullptr;
    }
    spdlog::warn("无法使用 cpustat 共享页（{}），回退到 /proc/stat", e.what());
    return std::make_unique<lm::worker::ProcCpuSource>();
  }
}

void usage() {
  std::cerr << "用法: worker [-c <config.yaml>] [--dry-run]\n"
               "  -c, --config  配置文件，默认 config/worker.yaml\n"
               "  --dry-run     不上报，把样本以 JSON 打印到标准输出\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path = "config/worker.yaml";
  bool dry_run = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if ((a == "-c" || a == "--config") && i + 1 < argc) {
      config_path = argv[++i];
    } else if (a == "--dry-run") {
      dry_run = true;
    } else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else {
      usage();
      return 2;
    }
  }

  lm::Config cfg;
  try {
    cfg = lm::Config::load_file(config_path);
  } catch (const lm::ConfigError& e) {
    std::cerr << e.what() << "\n";
    return 2;
  }

  lm::init_logging("worker", cfg.get<std::string>("log_level", "info"));

  const std::string cpu_mode = cfg.get<std::string>("cpu_source", "auto");
  if (cpu_mode != "auto" && cpu_mode != "shm" && cpu_mode != "proc" && cpu_mode != "cgroup") {
    spdlog::critical("配置项 cpu_source 取值无效：{}（可选 auto、shm、proc、cgroup）", cpu_mode);
    return 2;
  }

  const std::string runq_mode = cfg.get<std::string>("runq", "auto");
  if (runq_mode != "auto" && runq_mode != "on" && runq_mode != "off") {
    spdlog::critical("配置项 runq 取值无效：{}（可选 auto、on、off）", runq_mode);
    return 2;
  }

  const std::string nic_mode = cfg.get<std::string>("nic_probe", "auto");
  if (nic_mode != "auto" && nic_mode != "on" && nic_mode != "off") {
    spdlog::critical("配置项 nic_probe 取值无效：{}（可选 auto、on、off）", nic_mode);
    return 2;
  }
  lm::worker::NetProbeConfig net_cfg;
  if (nic_mode != "off") {
    try {
      net_cfg = lm::worker::parse_net_config(cfg);
    } catch (const lm::ConfigError& e) {
      spdlog::critical("{}", e.what());
      return 2;
    }
  }

  lm::worker::TaskConfig task_cfg;
  try {
    task_cfg = lm::worker::TaskConfig::parse(cfg, std::thread::hardware_concurrency(),
                                             std::getenv("LM_TASK_TOKEN"));
  } catch (const lm::ConfigError& e) {
    spdlog::critical("{}", e.what());
    return 2;
  }

  if (::access("/proc/stat", R_OK) != 0) {
    spdlog::critical("需要 Linux /proc（找不到 /proc/stat），worker 只能在 Linux 上运行");
    return 1;
  }

  std::string node_id = cfg.get<std::string>("node_id", "");
  if (node_id.empty()) node_id = default_node_id();
  task_cfg.node_id = node_id;
  std::optional<lm::AdmissionTls> tls;
  if (task_cfg.require_ticket && !dry_run) {
    if (!task_cfg.enabled || ::getentropy(&task_cfg.incarnation, sizeof(task_cfg.incarnation)) != 0 ||
        task_cfg.incarnation == 0) {
      spdlog::critical("Ticket mode requires an enabled task server and a random incarnation");
      return 1;
    }
    try {
      tls = lm::AdmissionTls::load(cfg);
    } catch (const std::exception& e) {
      spdlog::critical("{}", e.what());
      return 1;
    }
  }
  const auto collect_interval =
      std::chrono::milliseconds(cfg.get<int>("collect_interval_ms", 1000));
  lm::worker::Reporter::Options ropt;
  ropt.interval = std::chrono::milliseconds(cfg.get<int>("report_interval_ms", 1000));
  ropt.deadline = std::chrono::milliseconds(cfg.get<int>("report_deadline_ms", 500));
  if (task_cfg.enabled) ropt.max_concurrent = static_cast<uint32_t>(task_cfg.max_concurrent);
  const std::string manager = cfg.get<std::string>("manager_addr", "127.0.0.1:50051");

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  auto cpu_source = make_cpu_source(cpu_mode);
  if (!cpu_source) return 1;
  lm::worker::CpuSource* cpu_source_raw = cpu_source.get();  // 只用于判断类型（急救用同类来源）

  // 调度延迟（eBPF runqlat）：auto 失败只警告不填字段；on 失败退出；off 不加载
  std::shared_ptr<lm::worker::RunqProbe> runq;
  if (runq_mode == "off") {
    spdlog::info("调度延迟采集：未启用（配置 runq=off）");
  } else {
    try {
      runq = std::make_shared<lm::worker::RunqProbe>();
      spdlog::info("调度延迟采集：已启用（eBPF runqlat）");
    } catch (const std::exception& e) {
      if (runq_mode == "on") {
        spdlog::critical("runq=on 但无法启用调度延迟采集：{}", e.what());
        return 1;
      }
      spdlog::warn("调度延迟采集：未启用（{}），样本不含调度延迟字段", e.what());
    }
  }

  // 网卡链路质量（ICMP 探测 + TCP 重传 + 流量）：auto 失败只警告、nics 留空；on 失败退出；off 不探测
  std::shared_ptr<lm::worker::NicMonitor> nic_monitor;
  if (nic_mode == "off") {
    spdlog::info("网卡探测：未启用（配置 nic_probe=off）");
  } else {
    std::vector<lm::worker::NicSpec> nics = net_cfg.nics;
    if (nics.empty()) {
      std::vector<std::string> skipped;
      nics = lm::worker::discover_nics(&skipped);
      for (const auto& s : skipped) spdlog::warn("网卡 {} 不参与探测", s);
    }
    try {
      nic_monitor = lm::worker::NicMonitor::create(net_cfg, nics);
      std::string desc;
      for (const auto& n : nics) {
        if (!desc.empty()) desc += "；";
        desc += n.name + " → ";
        for (std::size_t i = 0; i < n.target_strs.size(); ++i) {
          desc += (i ? ", " : "") + n.target_strs[i];
        }
      }
      spdlog::info("网卡探测：{}（每 {}ms 一次，超时 {}ms）", desc, net_cfg.interval_ms,
                   net_cfg.timeout_ms);
    } catch (const std::exception& e) {
      if (nic_mode == "on") {
        spdlog::critical("nic_probe=on 但无法启用网卡探测：{}", e.what());
        return 1;
      }
      spdlog::warn("网卡探测：未启用（{}），样本不含 nics", e.what());
    }
  }

  lm::worker::SampleRing ring;
  auto mem = std::make_shared<lm::worker::MemReader>();
  auto disk = std::make_shared<lm::worker::DiskReader>();
  lm::worker::MetricReaders readers{
      [mem] { return mem->read_avail_ratio(); },
      [disk](int64_t now) { return disk->read_util(now); },
      nullptr,
  };
  if (nic_monitor) {
    readers.nics = [nic_monitor](std::vector<lm::worker::ProbePeriod>* periods) {
      return nic_monitor->collect(periods);
    };
  }
  if (runq) {
    auto window = std::make_shared<lm::worker::RunqWindow>();
    readers.runq = [runq, window] {
      lm::worker::RunqResult r;
      lm::worker::RunqCumulative cum;
      // 先取事件时钟，避免直方图读取后发生的新事件把上一窗口标得过新。
      const auto sample_mono_ns = runq->last_event_mono_ns();
      if (!runq->read(cum)) {
        r.status = lm::worker::RunqResult::kFailed;
        return r;
      }
      if (auto st = window->update(cum)) {
        r.status = lm::worker::RunqResult::kOk;
        r.stats = *st;
        r.sample_mono_ns = sample_mono_ns;
      } else {
        r.status = lm::worker::RunqResult::kBaseline;
      }
      return r;
    };
  }
  std::unique_ptr<lm::worker::RclcppProbe> rclcpp;
  const auto rclcpp_path = cfg.get<std::string>("rclcpp_uprobe.path", "");
  if (!rclcpp_path.empty()) {
    try {
      rclcpp = std::make_unique<lm::worker::RclcppProbe>(
          rclcpp_path, cfg.get<std::string>("rclcpp_uprobe.symbol", ""),
          cfg.get<std::string>("rclcpp_uprobe.expected_build_id", ""));
      readers.rclcpp_p99 = [&rclcpp] { return rclcpp->read(); };
    } catch (const std::exception& e) {
      spdlog::warn("rclcpp_uprobe skipped: {}", e.what());
    }
  }
  lm::worker::Collector collector(node_id, std::move(cpu_source), std::move(readers), ring,
                                  collect_interval,
                                  cfg.get<std::string>("edge_telemetry_path", ""));

  std::unique_ptr<lm::worker::Reporter> reporter;
  std::unique_ptr<lm::worker::EventSender> events;
  std::unique_ptr<lm::worker::RescueSampler> rescue_sampler;
  std::unique_ptr<lm::worker::TaskService> task_service;
  std::unique_ptr<grpc::Server> task_server;
  if (dry_run) {
    reporter = std::make_unique<lm::worker::Reporter>(
        ring,
        [](const lm::Sample& s) {
          std::string json;
          google::protobuf::util::JsonPrintOptions opt;
          opt.preserve_proto_field_names = true;
          (void)google::protobuf::util::MessageToJsonString(s, &json, opt);
          std::cout << json << std::endl;
        },
        ropt);
    spdlog::info("dry-run 模式，node_id={}，样本打印到标准输出", node_id);
  } else {
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, 10000);
    // gRPC 默认重连退避会增长到数十秒（实测 Manager 重启后 26 秒才恢复上报），
    // 会让健康节点在 Manager 侧超过 3 秒失联阈值。上报每秒一次，把重连间隔压到 1 秒以内。
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 500);
    args.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 500);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 1000);
    auto channel = grpc::CreateCustomChannel(
        manager, tls ? tls->channel() : grpc::InsecureChannelCredentials(), args);
    spdlog::info("worker 启动，node_id={}，manager={}", node_id, manager);

    if (task_cfg.enabled) {
      // 任务子进程不继承 Worker 的能力（原始 socket、eBPF 在此之前已经打开）
      std::string err;
      if (!lm::worker::clear_ambient_caps(&err)) {
        spdlog::critical("清空 ambient capability 失败：{}，为安全起见不启动任务服务", err);
        return 1;
      }
      lm::worker::EventSender::Options event_options;
      event_options.worker_incarnation = task_cfg.incarnation;
      events = std::make_unique<lm::worker::EventSender>(channel, event_options);
      // 急救：独立的 CPU 来源（与采集线程同类型），其余字段取采集线程的最新样本
      const bool use_shm = dynamic_cast<lm::worker::ShmCpuSource*>(cpu_source_raw) != nullptr;
      rescue_sampler = std::make_unique<lm::worker::RescueSampler>(
          [use_shm]() -> std::unique_ptr<lm::worker::CpuSource> {
            if (use_shm) return std::make_unique<lm::worker::ShmCpuSource>();
            return std::make_unique<lm::worker::ProcCpuSource>();
          },
          [&collector] { return collector.latest(); });
      try {
        task_service = std::make_unique<lm::worker::TaskService>(task_cfg, *events, rescue_sampler.get());
      } catch (const std::exception& e) {
        spdlog::critical("{}", e.what());
        return 1;
      }
      if (tls) ropt.decorate = [&task_service](lm::Sample& sample) { task_service->decorate(sample); };
      grpc::ServerBuilder builder;
      int bound = 0;
      builder.AddListeningPort(task_cfg.listen, tls ? tls->server() : grpc::InsecureServerCredentials(), &bound);
      builder.RegisterService(task_service.get());
      grpc::ResourceQuota quota("lm-task");
      quota.SetMaxThreads(task_cfg.max_concurrent + 4);
      builder.SetResourceQuota(quota);
      task_server = builder.BuildAndStart();
      if (!task_server || bound == 0) {
        spdlog::critical("任务服务无法监听 {}", task_cfg.listen);
        return 1;
      }
      events->start();
      std::string cmds;
      for (const auto& c : task_cfg.allowed_commands) cmds += (cmds.empty() ? "" : ", ") + c;
      spdlog::info("任务服务监听 {}，并发上限 {}，token {}，白名单：{}", task_cfg.listen,
                   task_cfg.max_concurrent, task_cfg.token.empty() ? "未设置" : "已设置",
                   cmds.empty() ? "（空，拒绝所有任务）" : cmds);
    } else {
      spdlog::info("任务服务未开启（task.enabled: false）");
    }
    reporter = std::make_unique<lm::worker::Reporter>(ring, channel, ropt);
  }

  collector.start();
  reporter->start();
  while (!g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(200));

  spdlog::info("收到退出信号，正在停止");
  if (task_server) task_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  if (events) events->stop();
  reporter->stop();
  collector.stop();
  spdlog::info("已停止：采集 {} 条，上报成功 {} 次、失败 {} 次", collector.samples_published(),
               reporter->sent_ok(), reporter->sent_failed());
  return 0;
}
