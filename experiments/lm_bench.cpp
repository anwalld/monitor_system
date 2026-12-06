// lm-bench：压测与调试客户端。
//   lm-bench allocate [-m 127.0.0.1:50051] [-n 1] [-c bench]
//     调 n 次 Scheduler.Allocate，n=1 时打印 task_id 与地址，否则打印每个地址被选中的次数。
//   lm-bench submit [-m 127.0.0.1:50051] [-r 5] [-d 60] [-s 1] [-c bench] [--cmd /bin/sleep]
//                   [--args "0.2"] [--bytes 1024] [--token T] [--timeout 30] [--csv out.csv] [--print]
//                   [--policy rr] [--workload file] [--host-map addr=value ...]
//     按泊松到达（速率 r，固定种子）执行 Allocate → MarkSent → 直连 Worker Submit，
//     每秒打印各 Worker 的分配占比，结束时打印完成时间分位数与失败分类。
//     --policy 填入 AllocateReq.policy（M10 对照策略：score、score_nopred、rr、wrr）。
//     --workload 每行 "名称|比例|命令|参数1|参数2…"，按独立随机流（种子 seed+1000003）抽类型；
//     参数里的 {host} 按 --host-map 替换（没有对应项时用 Worker 地址里的 IP）。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "task.grpc.pb.h"
#include "lm/admission_tls.h"
#include "lm/task_fingerprint.h"

namespace {

using Clock = std::chrono::steady_clock;

void usage() {
  std::cerr << "用法:\n"
               "  lm-bench allocate [-m manager] [-n 次数] [-c client_id] [--policy P]\n"
               "  lm-bench submit [-m manager] [-r 每秒任务数] [-d 秒数] [-s 种子] [-c client_id]\n"
               "                  [--cmd 命令] [--args \"参数\"] [--bytes 输入字节] [--token T]\n"
               "                  [--timeout 秒] [--csv 文件] [--print] [--policy P] [--admission-tls YAML]\n"
               "                  [--workload 文件] [--host-map worker_addr=值 ...]\n";
}

int cmd_allocate(int argc, char** argv) {
  std::string mgr = "127.0.0.1:50051";
  std::string client = "bench";
  std::string policy;
  long n = 1;
  for (int i = 0; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-m" && i + 1 < argc) {
      mgr = argv[++i];
    } else if (a == "-n" && i + 1 < argc) {
      n = std::strtol(argv[++i], nullptr, 10);
    } else if (a == "-c" && i + 1 < argc) {
      client = argv[++i];
    } else if (a == "--policy" && i + 1 < argc) {
      policy = argv[++i];
    } else {
      usage();
      return 2;
    }
  }
  auto stub = lm::Scheduler::NewStub(grpc::CreateChannel(mgr, grpc::InsecureChannelCredentials()));
  std::map<std::string, long> hits;
  std::map<std::string, long> errors;
  for (long i = 0; i < n; ++i) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    lm::AllocateReq req;
    req.set_client_id(client);
    req.set_policy(policy);
    lm::AllocateResp resp;
    const grpc::Status st = stub->Allocate(&ctx, req, &resp);
    if (n == 1) {
      if (!st.ok()) {
        std::cout << "错误 " << st.error_code() << ": " << st.error_message() << "\n";
        return 1;
      }
      std::cout << resp.task_id() << " " << resp.worker_addr() << "\n";
      return 0;
    }
    if (st.ok()) {
      ++hits[resp.worker_addr()];
    } else {
      ++errors[std::to_string(st.error_code()) + " " + st.error_message()];
    }
  }
  for (const auto& [addr, c] : hits) std::printf("%-24s %8ld  %.4f\n", addr.c_str(), c, double(c) / n);
  for (const auto& [e, c] : errors) std::printf("错误 %s  ×%ld\n", e.c_str(), c);
  return errors.empty() ? 0 : 1;
}

// 一类任务（--workload 的一行）。
struct TaskType {
  std::string name;
  double weight = 1;
  std::string cmd;
  std::vector<std::string> args;
};

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == sep) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  out.push_back(cur);
  return out;
}

std::vector<TaskType> load_workload(const std::string& path) {
  std::ifstream f(path);
  if (!f) {
    std::cerr << "无法读取任务类型文件 " << path << "\n";
    std::exit(2);
  }
  std::vector<TaskType> out;
  for (std::string line; std::getline(f, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    auto parts = split(line, '|');
    if (parts.size() < 3 || parts[0].empty() || parts[2].empty()) {
      std::cerr << "任务类型行格式错误（名称|比例|命令|参数…）：" << line << "\n";
      std::exit(2);
    }
    TaskType t;
    t.name = parts[0];
    t.weight = std::strtod(parts[1].c_str(), nullptr);
    if (!(t.weight > 0)) {
      std::cerr << "任务类型比例必须大于 0：" << line << "\n";
      std::exit(2);
    }
    t.cmd = parts[2];
    t.args.assign(parts.begin() + 3, parts.end());
    out.push_back(std::move(t));
  }
  if (out.empty()) {
    std::cerr << "任务类型文件为空：" << path << "\n";
    std::exit(2);
  }
  return out;
}

// 把 s 中所有 {host} 替换为 v。
std::string subst_host(std::string s, const std::string& v) {
  const std::string key = "{host}";
  for (std::size_t p = s.find(key); p != std::string::npos; p = s.find(key, p + v.size())) {
    s.replace(p, key.size(), v);
  }
  return s;
}

// "ip:port" / "[v6]:port" 取 IP。
std::string addr_ip(const std::string& addr) {
  if (!addr.empty() && addr[0] == '[') {
    const auto e = addr.find(']');
    return e == std::string::npos ? addr : addr.substr(1, e - 1);
  }
  const auto c = addr.rfind(':');
  return c == std::string::npos ? addr : addr.substr(0, c);
}

struct SubmitOpts {
  std::string mgr = "127.0.0.1:50051";
  double rate = 5;
  double duration_s = 60;
  uint64_t seed = 1;
  std::string client = "bench";
  std::string cmd = "/bin/sleep";
  std::vector<std::string> args = {"0.2"};
  uint64_t bytes = 1024;
  std::string token;
  std::shared_ptr<grpc::ChannelCredentials> tls;
  uint32_t timeout_s = 30;
  std::string csv;
  bool print = false;  // 打印每个任务的输出末尾（调试用）
  std::string policy;
  std::vector<TaskType> workload;  // 为空时用 cmd/args
  std::map<std::string, std::string> host_map;
};

struct TaskRecord {
  int64_t start_ms = 0;  // 相对开始
  std::string task_id;
  std::string addr;
  std::string stage = "allocate";  // 出错的阶段；成功为 done
  int code = 0;                    // gRPC 状态码
  int exit_code = 0;
  int64_t latency_ms = 0;
  std::string kind;
};

class Bench {
 public:
  explicit Bench(SubmitOpts o)
      : o_(std::move(o)),
        sched_(lm::Scheduler::NewStub(grpc::CreateChannel(o_.mgr, o_.tls ? o_.tls : grpc::InsecureChannelCredentials()))) {}

  int run();

 private:
  lm::WorkerTask::Stub* worker(const std::string& addr, const std::string& node) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& s = workers_[addr + "|" + node];
    if (!s) {
      grpc::ChannelArguments args;
      if (o_.tls) args.SetSslTargetNameOverride(node);
      s = lm::WorkerTask::NewStub(grpc::CreateCustomChannel(
          addr, o_.tls ? o_.tls : grpc::InsecureChannelCredentials(), args));
    }
    return s.get();
  }
  void one(int64_t start_ms, int type);
  void print_second(int sec);

  SubmitOpts o_;
  std::unique_ptr<lm::Scheduler::Stub> sched_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::map<std::string, std::unique_ptr<lm::WorkerTask::Stub>> workers_;
  std::vector<TaskRecord> records_;
  std::map<std::string, long> sec_hits_;  // 本秒各地址的分配数
  std::map<std::string, long> total_hits_;
  long done_ = 0;
  long failed_ = 0;
  int active_ = 0;
  Clock::time_point t0_;
};

void Bench::one(int64_t start_ms, int type) {
  TaskRecord rec;
  rec.start_ms = start_ms;
  const TaskType* tt = type >= 0 ? &o_.workload[static_cast<std::size_t>(type)] : nullptr;
  if (tt != nullptr) rec.kind = tt->name;
  const auto begin = Clock::now();
  auto finish = [&](const std::string& stage, const grpc::Status& st) {
    rec.stage = stage;
    rec.code = st.error_code();
    rec.latency_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
  };
  do {
    lm::TaskReq treq;
    auto build_task = [&](const std::string& addr) {
      treq.clear_args();
      if (tt != nullptr) {
        const auto hm = o_.host_map.find(addr);
        const std::string host = hm != o_.host_map.end() ? hm->second : addr_ip(addr);
        treq.set_command(tt->cmd);
        for (const auto& a : tt->args) treq.add_args(subst_host(a, host));
      } else {
        treq.set_command(o_.cmd);
        for (const auto& a : o_.args) treq.add_args(a);
      }
      treq.set_timeout_s(o_.timeout_s);
    };
    lm::AllocateReq areq;
    if (o_.tls) {
      build_task("");
      areq.set_task_fingerprint(lm::task_fingerprint(treq));
    }
    areq.set_client_id(o_.client);
    areq.set_input_bytes(o_.bytes);
    areq.set_kind(rec.kind);
    areq.set_policy(o_.policy);
    lm::AllocateResp aresp;
    grpc::ClientContext actx;
    actx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    grpc::Status st = sched_->Allocate(&actx, areq, &aresp);
    if (!st.ok()) {
      finish("allocate", st);
      break;
    }
    rec.task_id = aresp.task_id();
    rec.addr = aresp.worker_addr();
    {
      std::lock_guard<std::mutex> lk(mu_);
      ++sec_hits_[rec.addr];
      ++total_hits_[rec.addr];
    }
    if (!aresp.has_ticket()) {
      if (o_.tls) { finish("allocate", {grpc::StatusCode::FAILED_PRECONDITION, "missing ticket"}); break; }
      lm::TaskRef ref;
      ref.set_task_id(rec.task_id);
      lm::Ack ack;
      grpc::ClientContext mctx;
      mctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
      st = sched_->MarkSent(&mctx, ref, &ack);
      if (!st.ok()) { finish("marksent", st); break; }
      build_task(rec.addr);
    } else {
      if (!o_.tls) { finish("allocate", {grpc::StatusCode::FAILED_PRECONDITION, "unexpected ticket"}); break; }
      *treq.mutable_ticket() = aresp.ticket();
      treq.set_job_id(aresp.ticket().job_id());
      treq.set_attempt_id(aresp.ticket().attempt_id());
    }
    treq.set_task_id(rec.task_id);
    lm::TaskResult tres;
    grpc::ClientContext tctx;
    tctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(o_.timeout_s + 5));
    if (!o_.token.empty()) tctx.AddMetadata("authorization", "Bearer " + o_.token);
    st = worker(rec.addr, aresp.ticket().node_id())->Submit(&tctx, treq, &tres);
    if (!st.ok()) {
      finish("submit", st);
      break;
    }
    rec.exit_code = tres.exit_code();
    if (o_.print) {
      std::lock_guard<std::mutex> lk(mu_);
      std::printf("[%s @ %s] exit=%d exec=%ums\n%s", rec.task_id.c_str(), rec.addr.c_str(),
                  tres.exit_code(), tres.exec_ms(), tres.stdout_tail().c_str());
    }
    finish(tres.exit_code() == 0 ? "done" : "exit", st);
  } while (false);

  std::lock_guard<std::mutex> lk(mu_);
  (rec.stage == "done" ? done_ : failed_) += 1;
  records_.push_back(std::move(rec));
  --active_;
  cv_.notify_all();
}

void Bench::print_second(int sec) {
  std::lock_guard<std::mutex> lk(mu_);
  long n = 0;
  for (const auto& [a, c] : sec_hits_) n += c;
  std::printf("t=%3ds  分配 %3ld", sec, n);
  for (const auto& [a, c] : total_hits_) {
    const long v = sec_hits_.count(a) ? sec_hits_[a] : 0;
    std::printf("  %s %3ld(%3.0f%%)", a.c_str(), v, n > 0 ? 100.0 * v / n : 0.0);
  }
  std::printf("  | 完成 %ld 失败 %ld 进行中 %d\n", done_, failed_, active_);
  std::fflush(stdout);
  sec_hits_.clear();
}

int Bench::run() {
  std::mt19937_64 rng(o_.seed);
  std::exponential_distribution<double> gap(o_.rate);
  // 先按种子生成全部到达时刻，保证同一种子的到达序列完全相同
  std::vector<double> arrivals;
  for (double t = gap(rng); t < o_.duration_s; t += gap(rng)) arrivals.push_back(t);
  // 任务类型用独立随机流，不影响到达序列
  std::vector<int> types(arrivals.size(), -1);
  if (!o_.workload.empty()) {
    std::vector<double> w;
    for (const auto& t : o_.workload) w.push_back(t.weight);
    std::mt19937_64 trng(o_.seed + 1000003);
    std::discrete_distribution<int> pick(w.begin(), w.end());
    for (auto& t : types) t = pick(trng);
  }
  std::printf("计划提交 %zu 个任务（种子 %llu，速率 %.1f/s，%.0f 秒）\n", arrivals.size(),
              static_cast<unsigned long long>(o_.seed), o_.rate, o_.duration_s);

  t0_ = Clock::now();
  std::vector<std::thread> threads;
  int next_print = 1;
  constexpr int kMaxActive = 256;
  for (std::size_t k = 0; k < arrivals.size(); ++k) {
    const double at = arrivals[k];
    const int type = types[k];
    const auto when = t0_ + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(at));
    while (Clock::now() < when) {
      const auto tick = t0_ + std::chrono::seconds(next_print);
      if (tick <= when && Clock::now() >= tick) {
        print_second(next_print++);
        continue;
      }
      std::this_thread::sleep_until(std::min(when, tick));
    }
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [&] { return active_ < kMaxActive; });
      ++active_;
    }
    const int64_t start_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0_).count();
    threads.emplace_back([this, start_ms, type] { one(start_ms, type); });
  }
  while (Clock::now() < t0_ + std::chrono::duration<double>(o_.duration_s)) {
    std::this_thread::sleep_until(t0_ + std::chrono::seconds(next_print));
    print_second(next_print++);
  }
  for (auto& t : threads) t.join();
  print_second(next_print);

  // 汇总
  std::vector<int64_t> lat;
  std::map<std::string, long> fails;
  for (const auto& r : records_) {
    if (r.stage == "done") {
      lat.push_back(r.latency_ms);
    } else {
      fails[r.stage + " code=" + std::to_string(r.code) +
            (r.stage == "exit" ? " exit=" + std::to_string(r.exit_code) : "")]++;
    }
  }
  std::sort(lat.begin(), lat.end());
  auto pct = [&](double p) -> int64_t {
    if (lat.empty()) return 0;
    const std::size_t i = std::min(lat.size() - 1, static_cast<std::size_t>(p * (lat.size() - 1) + 0.5));
    return lat[i];
  };
  std::printf("\n== 汇总 ==\n任务 %zu，完成 %zu，失败 %zu\n", records_.size(), lat.size(),
              records_.size() - lat.size());
  std::printf("完成时间 ms：P50 %lld  P99 %lld  最大 %lld\n", static_cast<long long>(pct(0.5)),
              static_cast<long long>(pct(0.99)), static_cast<long long>(lat.empty() ? 0 : lat.back()));
  long hits = 0;
  for (const auto& [a, c] : total_hits_) hits += c;
  for (const auto& [a, c] : total_hits_) {
    std::printf("  %-24s %6ld  %.4f\n", a.c_str(), c, hits > 0 ? double(c) / hits : 0.0);
  }
  for (const auto& [k, c] : fails) std::printf("失败 %s ×%ld\n", k.c_str(), c);
  if (!o_.workload.empty()) {
    for (const auto& t : o_.workload) {
      std::vector<int64_t> kl;
      long kf = 0;
      for (const auto& r : records_) {
        if (r.kind != t.name) continue;
        if (r.stage == "done") {
          kl.push_back(r.latency_ms);
        } else {
          ++kf;
        }
      }
      std::sort(kl.begin(), kl.end());
      auto kp = [&](double p) -> long long {
        if (kl.empty()) return 0;
        return kl[std::min(kl.size() - 1, static_cast<std::size_t>(p * (kl.size() - 1) + 0.5))];
      };
      std::printf("  类型 %-8s 完成 %5zu 失败 %4ld  P50 %lld  P99 %lld\n", t.name.c_str(), kl.size(), kf,
                  kp(0.5), kp(0.99));
    }
  }

  if (!o_.csv.empty()) {
    std::ofstream f(o_.csv);
    f << "start_ms,task_id,worker_addr,stage,code,exit_code,latency_ms,kind\n";
    std::vector<TaskRecord> sorted = records_;
    std::sort(sorted.begin(), sorted.end(),
              [](const TaskRecord& a, const TaskRecord& b) { return a.start_ms < b.start_ms; });
    for (const auto& r : sorted) {
      f << r.start_ms << ',' << r.task_id << ',' << r.addr << ',' << r.stage << ',' << r.code << ','
        << r.exit_code << ',' << r.latency_ms << ',' << r.kind << '\n';
    }
    std::printf("明细已写入 %s\n", o_.csv.c_str());
  }
  return records_.size() == lat.size() ? 0 : 1;
}

int cmd_submit(int argc, char** argv) {
  SubmitOpts o;
  for (int i = 0; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-m") {
      o.mgr = next();
    } else if (a == "-r") {
      o.rate = std::stod(next());
    } else if (a == "-d") {
      o.duration_s = std::stod(next());
    } else if (a == "-s") {
      o.seed = std::stoull(next());
    } else if (a == "-c") {
      o.client = next();
    } else if (a == "--cmd") {
      o.cmd = next();
    } else if (a == "--args") {
      o.args.clear();
      std::istringstream ss(next());
      for (std::string w; ss >> w;) o.args.push_back(w);
    } else if (a == "--bytes") {
      o.bytes = std::stoull(next());
    } else if (a == "--admission-tls") {
      try {
        o.tls = lm::AdmissionTls::load(lm::Config::load_file(next())).channel();
      } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
      }
    } else if (a == "--token") {
      o.token = next();
    } else if (a == "--timeout") {
      o.timeout_s = static_cast<uint32_t>(std::stoul(next()));
    } else if (a == "--csv") {
      o.csv = next();
    } else if (a == "--print") {
      o.print = true;
    } else if (a == "--policy") {
      o.policy = next();
    } else if (a == "--workload") {
      o.workload = load_workload(next());
    } else if (a == "--host-map") {
      const std::string kv = next();
      const auto eq = kv.find('=');
      if (eq == std::string::npos || eq == 0) {
        usage();
        return 2;
      }
      o.host_map[kv.substr(0, eq)] = kv.substr(eq + 1);
    } else {
      usage();
      return 2;
    }
  }
  if (o.tls && (!o.workload.empty() || !o.host_map.empty() || !o.token.empty())) {
    std::cerr << "Ticket mode requires fixed commands and arguments, without a legacy token\n";
    return 2;
  }
  if (!(o.rate > 0) || !(o.duration_s > 0)) {
    usage();
    return 2;
  }
  return Bench(o).run();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  const std::string cmd = argv[1];
  if (cmd == "allocate") return cmd_allocate(argc - 2, argv + 2);
  if (cmd == "submit") return cmd_submit(argc - 2, argv + 2);
  usage();
  return 2;
}
