// EventSender 与 TaskService（进程内 gRPC，假 Collector 收事件）。

#include <gtest/gtest.h>

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "event_sender.h"
#include "lm/task_fingerprint.h"
#include "task_service.h"
#include "test_tls_helper.h"
#include "collector/cpu_source.h"

using namespace lm::worker;

namespace {

// ---------- EventSender（不经过 gRPC） ----------

lm::TaskEvent ev(const std::string& id, lm::TaskEvent::Kind k) {
  lm::TaskEvent e;
  e.set_task_id(id);
  e.set_kind(k);
  return e;
}

EventSender::Options fast() {
  EventSender::Options o;
  o.backoff = std::chrono::milliseconds(5);
  return o;
}

bool wait_for(const std::function<bool()>& f, int ms = 2000) {
  for (int i = 0; i < ms / 5; ++i) {
    if (f()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return f();
}

TEST(EventSender, DeliversInOrder) {
  std::mutex mu;
  std::vector<std::string> got;
  EventSender s(
      [&](const lm::TaskEvent& e, std::chrono::milliseconds) {
        std::lock_guard<std::mutex> lk(mu);
        got.push_back(e.task_id() + ":" + lm::TaskEvent::Kind_Name(e.kind()));
        return grpc::Status::OK;
      },
      fast());
  s.start();
  s.enqueue(ev("a", lm::TaskEvent::RECEIVED));
  s.enqueue(ev("a", lm::TaskEvent::DONE));
  ASSERT_TRUE(wait_for([&] { return s.sent() == 2; }));
  s.stop();
  EXPECT_EQ(got, (std::vector<std::string>{"a:RECEIVED", "a:DONE"}));
}

TEST(EventSender, RetriesAfterUnavailable) {
  std::atomic<int> calls{0};
  EventSender s(
      [&](const lm::TaskEvent&, std::chrono::milliseconds) {
        return calls.fetch_add(1) == 0 ? grpc::Status(grpc::StatusCode::UNAVAILABLE, "down")
                                       : grpc::Status::OK;
      },
      fast());
  s.start();
  s.enqueue(ev("a", lm::TaskEvent::DONE));
  ASSERT_TRUE(wait_for([&] { return s.sent() == 1; }));
  s.stop();
  EXPECT_EQ(calls.load(), 2);
  EXPECT_EQ(s.dropped_failed(), 0U);
}

TEST(EventSender, GivesUpAfterThreeAttempts) {
  std::atomic<int> calls{0};
  EventSender s(
      [&](const lm::TaskEvent&, std::chrono::milliseconds) {
        calls.fetch_add(1);
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "down");
      },
      fast());
  s.start();
  s.enqueue(ev("a", lm::TaskEvent::DONE));
  ASSERT_TRUE(wait_for([&] { return s.dropped_failed() == 1; }));
  s.stop();
  EXPECT_EQ(calls.load(), 3);
}

TEST(EventSender, AckDoesNotCrossMissingEvent) {
  auto options = fast();
  options.worker_incarnation = 99;
  options.max_attempts = 1;
  EventSender s([](const lm::TaskEvent& e, std::chrono::milliseconds) {
    EXPECT_EQ(e.worker_incarnation(), 99u);
    if (e.event_seq() == 2) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "lost");
    return grpc::Status::OK;
  }, options);
  for (int i = 0; i < 3; ++i) s.enqueue(ev("a", lm::TaskEvent::DONE));
  s.start();
  EXPECT_TRUE(wait_for([&] { return s.sent() == 2; }));
  s.stop();
  EXPECT_EQ(s.contiguous_event_seq(), 1u);
  EXPECT_EQ(s.last_enqueued_seq(), 3u);
}

TEST(EventSender, FullQueueDropsOldest) {
  EventSender::Options o = fast();
  o.capacity = 2;
  std::vector<std::string> got;
  EventSender s(
      [&](const lm::TaskEvent& e, std::chrono::milliseconds) {
        got.push_back(e.task_id());
        return grpc::Status::OK;
      },
      o);
  s.enqueue(ev("a", lm::TaskEvent::DONE));
  s.enqueue(ev("b", lm::TaskEvent::DONE));
  s.enqueue(ev("c", lm::TaskEvent::DONE));
  EXPECT_EQ(s.dropped_full(), 1U);
  s.start();
  ASSERT_TRUE(wait_for([&] { return s.sent() == 2; }));
  s.stop();
  EXPECT_EQ(got, (std::vector<std::string>{"b", "c"}));
}

// ---------- TaskConfig ----------

TEST(TaskConfig, DefaultsAndValidation) {
  auto c = TaskConfig::parse(lm::Config::load_string("{}"), 4, nullptr);
  EXPECT_FALSE(c.enabled);
  EXPECT_EQ(c.listen, "0.0.0.0:50052");
  EXPECT_EQ(c.max_concurrent, 8);
  EXPECT_EQ(c.default_timeout_s, 300U);
  EXPECT_TRUE(c.allowed_commands.empty());
  c = TaskConfig::parse(lm::Config::load_string("task: {token: a}"), 4, "b");
  EXPECT_EQ(c.token, "b");
  try {
    TaskConfig::parse(lm::Config::load_string("task: {allowed_commands: [/bin/sh, sleep]}"), 4,
                      nullptr);
    ADD_FAILURE();
  } catch (const lm::ConfigError& e) {
    EXPECT_NE(std::string(e.what()).find("sleep"), std::string::npos);
  }
  EXPECT_THROW(TaskConfig::parse(lm::Config::load_string("task: {max_timeout_s: 10}"), 4, nullptr),
               lm::ConfigError);
}

TEST(TaskConfig, WorkerYamlParses) {
  const auto c = TaskConfig::parse(lm::Config::load_file(LM_CONFIG_DIR "/worker.yaml"), 2, nullptr);
  EXPECT_FALSE(c.enabled);
}

// ---------- TaskService（进程内 gRPC） ----------

struct FakeCollector final : public lm::Collector::Service {
  std::mutex mu;
  std::vector<std::string> events;
  grpc::Status Report(grpc::ServerContext*, const lm::Sample*, lm::Ack*) override {
    return grpc::Status::OK;
  }
  grpc::Status OnTaskEvent(grpc::ServerContext*, const lm::TaskEvent* e, lm::Ack*) override {
    std::lock_guard<std::mutex> lk(mu);
    events.push_back(e->task_id() + ":" + lm::TaskEvent::Kind_Name(e->kind()));
    return grpc::Status::OK;
  }
  std::vector<std::string> snapshot() {
    std::lock_guard<std::mutex> lk(mu);
    return events;
  }
};

struct Harness {
  FakeCollector collector;
  std::unique_ptr<grpc::Server> mgr;
  std::unique_ptr<EventSender> events;
  std::unique_ptr<TaskService> svc;
  std::unique_ptr<grpc::Server> worker;
  std::unique_ptr<lm::WorkerTask::Stub> stub;

  explicit Harness(TaskConfig cfg) {
    int mport = 0;
    grpc::ServerBuilder mb;
    mb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &mport);
    mb.RegisterService(&collector);
    mgr = mb.BuildAndStart();
    events = std::make_unique<EventSender>(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(mport), grpc::InsecureChannelCredentials()),
        EventSender::Options{});
    events->start();
    svc = std::make_unique<TaskService>(cfg, *events);
    int wport = 0;
    grpc::ServerBuilder wb;
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &wport);
    wb.RegisterService(svc.get());
    worker = wb.BuildAndStart();
    stub = lm::WorkerTask::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(wport), grpc::InsecureChannelCredentials()));
  }
  ~Harness() {
    worker->Shutdown();
    events->stop();
    mgr->Shutdown();
  }
  grpc::Status submit(const std::string& id, const std::string& cmd,
                      const std::vector<std::string>& args, lm::TaskResult* out,
                      uint32_t timeout_s = 0, const std::string& token = "") {
    grpc::ClientContext ctx;
    if (!token.empty()) ctx.AddMetadata("authorization", "Bearer " + token);
    lm::TaskReq req;
    req.set_task_id(id);
    req.set_command(cmd);
    for (const auto& a : args) req.add_args(a);
    req.set_timeout_s(timeout_s);
    return stub->Submit(&ctx, req, out);
  }
};

TaskConfig enabled_cfg() {
  TaskConfig c;
  c.enabled = true;
  c.allowed_commands = {"/bin/sh", "/bin/sleep"};
  c.max_concurrent = 4;
  return c;
}

TEST(TaskService, RunsAndReportsReceivedThenFailed) {
  Harness h(enabled_cfg());
  lm::TaskResult r;
  ASSERT_TRUE(h.submit("t1", "/bin/sh", {"-c", "echo hi; exit 3"}, &r).ok());
  EXPECT_EQ(r.task_id(), "t1");
  EXPECT_EQ(r.exit_code(), 3);
  EXPECT_EQ(r.stdout_tail(), "hi\n");
  ASSERT_TRUE(wait_for([&] { return h.collector.snapshot().size() == 2; }));
  EXPECT_EQ(h.collector.snapshot(), (std::vector<std::string>{"t1:RECEIVED", "t1:FAILED"}));
  ASSERT_TRUE(h.submit("t2", "/bin/sh", {"-c", "true"}, &r).ok());
  ASSERT_TRUE(wait_for([&] { return h.collector.snapshot().size() == 4; }));
  EXPECT_EQ(h.collector.snapshot()[3], "t2:DONE");
}

TEST(TaskService, Validation) {
  TaskConfig c = enabled_cfg();
  c.token = "s3cret";
  c.max_timeout_s = 600;
  Harness h(c);
  lm::TaskResult r;
  EXPECT_EQ(h.submit("t1", "/bin/sh", {"-c", "true"}, &r).error_code(),
            grpc::StatusCode::UNAUTHENTICATED);
  EXPECT_EQ(h.submit("t1", "/bin/sh", {"-c", "true"}, &r, 0, "wrong").error_code(),
            grpc::StatusCode::UNAUTHENTICATED);
  EXPECT_EQ(h.submit("t1", "/bin/rm", {"-rf", "/tmp/x"}, &r, 0, "s3cret").error_code(),
            grpc::StatusCode::PERMISSION_DENIED);
  EXPECT_EQ(h.submit("", "/bin/sh", {}, &r, 0, "s3cret").error_code(),
            grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(h.submit(std::string(129, 'x'), "/bin/sh", {}, &r, 0, "s3cret").error_code(),
            grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(h.submit("t1", "/bin/sh", {"-c", "true"}, &r, 601, "s3cret").error_code(),
            grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_TRUE(h.submit("t1", "/bin/sh", {"-c", "true"}, &r, 0, "s3cret").ok());
  ASSERT_TRUE(wait_for([&] { return h.collector.snapshot().size() == 2; }));
  EXPECT_EQ(h.collector.snapshot()[0], "t1:RECEIVED");  // 被拒的请求不上报事件
  EXPECT_EQ(h.svc->rejected(), 6U);
}

TEST(TaskService, ConcurrencyLimitReportsFailed) {
  TaskConfig c = enabled_cfg();
  c.max_concurrent = 1;
  Harness h(c);
  std::thread slow([&] {
    lm::TaskResult r;
    EXPECT_TRUE(h.submit("slow", "/bin/sleep", {"1"}, &r).ok());
  });
  ASSERT_TRUE(wait_for([&] { return h.svc->running() == 1; }));
  lm::TaskResult r;
  EXPECT_EQ(h.submit("extra", "/bin/sleep", {"0"}, &r).error_code(),
            grpc::StatusCode::RESOURCE_EXHAUSTED);
  slow.join();
  ASSERT_TRUE(wait_for([&] { return h.collector.snapshot().size() == 3; }));
  const auto ev = h.collector.snapshot();
  EXPECT_NE(std::find(ev.begin(), ev.end(), "extra:FAILED"), ev.end());
  EXPECT_EQ(std::count(ev.begin(), ev.end(), "extra:RECEIVED"), 0);
}

TEST(TaskService, TimeoutReturnsMinusOne) {
  Harness h(enabled_cfg());
  lm::TaskResult r;
  ASSERT_TRUE(h.submit("t1", "/bin/sh", {"-c", "sleep 100 & sleep 100"}, &r, 1).ok());
  EXPECT_EQ(r.exit_code(), -1);
  EXPECT_GE(r.exec_ms(), 900U);
}

TEST(TaskService, ChecksWorkRootAndInjectsOnlyApprovedEnvironment) {
  auto c = enabled_cfg();
  c.work_root_dir = LM_CONFIG_DIR;
  Harness h(c);
  lm::TaskReq req;
  req.set_task_id("environment");
  req.set_command("/bin/sh");
  req.add_args("-c");
  req.add_args("printf '%s:%s' \"$ROS_DOMAIN_ID\" \"$LM_ATTEMPT_DIR\"");
  req.set_ros_domain_id(232);
  req.set_attempt_work_dir(std::string(LM_CONFIG_DIR) + "/new-attempt");
  lm::TaskResult result;
  grpc::ClientContext valid;
  ASSERT_TRUE(h.stub->Submit(&valid, req, &result).ok());
  EXPECT_EQ(result.stdout_tail(), "232:" + std::filesystem::canonical(LM_CONFIG_DIR).string() +
                                      "/new-attempt");
  req.set_ros_domain_id(233);
  req.clear_attempt_work_dir();
  grpc::ClientContext out_of_range;
  ASSERT_TRUE(h.stub->Submit(&out_of_range, req, &result).ok());
  EXPECT_EQ(result.stdout_tail(), ":");
  req.set_attempt_work_dir(std::string(LM_CONFIG_DIR) + "/../outside");
  grpc::ClientContext escaped;
  EXPECT_EQ(h.stub->Submit(&escaped, req, &result).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

TEST(TaskService, Probe) {
  Harness h(enabled_cfg());
  grpc::ClientContext ctx;
  lm::ProbeReq req;
  req.set_seq(42);
  lm::ProbeResp resp;
  ASSERT_TRUE(h.stub->Probe(&ctx, req, &resp).ok());
  EXPECT_EQ(resp.seq(), 42U);
}

TEST(TaskConfig, TicketModeRejectsLegacyTokenFromYamlAndEnv) {
  const char* ticket_yaml = R"(
task:
  enabled: true
  require_ticket: true
  ledger_path: /tmp/test-ledger
admission_tls:
  manager_identity: test-manager
)";
  const char* both_yaml = R"(
task:
  enabled: true
  require_ticket: true
  token: yaml-secret-value
  ledger_path: /tmp/test-ledger
admission_tls:
  manager_identity: test-manager
)";
  const char* legacy_yaml = R"(
task:
  enabled: true
  token: yaml-secret-value
)";

  // 1. 票据模式无 env token -> 通过
  {
    auto c = TaskConfig::parse(lm::Config::load_string(ticket_yaml), 2, nullptr);
    EXPECT_TRUE(c.require_ticket);
    EXPECT_TRUE(c.token.empty());
  }
  // 2. 票据模式空 env token -> 通过
  {
    auto c = TaskConfig::parse(lm::Config::load_string(ticket_yaml), 2, "");
    EXPECT_TRUE(c.require_ticket);
    EXPECT_TRUE(c.token.empty());
  }
  // 3. 票据模式 YAML 带旧 token -> 报错且不打印 token
  try {
    (void)TaskConfig::parse(lm::Config::load_string(both_yaml), 2, nullptr);
    FAIL() << "expected ConfigError for YAML legacy token in ticket mode";
  } catch (const lm::ConfigError& e) {
    const std::string msg = e.what();
    EXPECT_NE(msg.find("task.token"), std::string::npos);
    EXPECT_EQ(msg.find("yaml-secret-value"), std::string::npos);
  }
  // 4. 票据模式非空 env token -> 报错且不打印 token
  try {
    (void)TaskConfig::parse(lm::Config::load_string(ticket_yaml), 2, "env-secret-value");
    FAIL() << "expected ConfigError for env legacy token in ticket mode";
  } catch (const lm::ConfigError& e) {
    const std::string msg = e.what();
    EXPECT_NE(msg.find("LM_TASK_TOKEN"), std::string::npos);
    EXPECT_EQ(msg.find("env-secret-value"), std::string::npos);
  }
  // 5. 旧模式非空 env token 覆盖 YAML
  {
    auto c = TaskConfig::parse(lm::Config::load_string(legacy_yaml), 2, "env-secret-value");
    EXPECT_FALSE(c.require_ticket);
    EXPECT_EQ(c.token, "env-secret-value");
  }
  // 6. 旧模式空 env token 保留 YAML
  {
    auto c = TaskConfig::parse(lm::Config::load_string(legacy_yaml), 2, "");
    EXPECT_FALSE(c.require_ticket);
    EXPECT_EQ(c.token, "yaml-secret-value");
  }
}

TEST(TaskService, TicketModeStartsWithoutLegacyTokenAndAcceptsSignedTicket) {
  lm::test::TempMtlsBundle tls("worker_ticket");
  const auto ledger = (tls.dir() / "ledger.bin").string();
  const std::string yaml =
      "task:\n"
      "  enabled: true\n"
      "  require_ticket: true\n"
      "  ledger_path: " + ledger + "\n"
      "  max_concurrent: 2\n"
      "  allowed_commands:\n"
      "    - /bin/sh\n"
      "admission_tls:\n"
      "  manager_identity: manager.test\n";

  // 残留 LM_TASK_TOKEN 时启动阶段解析即报错
  EXPECT_THROW((void)TaskConfig::parse(lm::Config::load_string(yaml), 2, "stale-env-token"),
               lm::ConfigError);

  // 清除环境变量后正常启动 mTLS Worker 并仅凭证书+票据完成 Submit
  std::filesystem::permissions(tls.dir(), std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace);
  {
    std::ofstream create_ledger(ledger, std::ios::binary);
    ASSERT_TRUE(create_ledger.good());
  }
  std::filesystem::permissions(ledger,
                               std::filesystem::perms::owner_read |
                                   std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
  TaskConfig cfg = TaskConfig::parse(lm::Config::load_string(yaml), 2, "");
  cfg.node_id = "worker-a.test";
  cfg.incarnation = 77;

  EventSender events([](const lm::TaskEvent&, std::chrono::milliseconds) { return grpc::Status::OK; },
                     fast());
  events.start();
  TaskService svc(cfg, events);

  const auto worker_tls = tls.issue("worker-a.test");
  const auto manager_tls = tls.issue("manager.test");
  const auto submitter_tls = tls.issue("submitter.test");

  int port = 0;
  grpc::ServerBuilder b;
  b.AddListeningPort("127.0.0.1:0", worker_tls.server(), &port);
  b.RegisterService(&svc);
  auto server = b.BuildAndStart();
  ASSERT_NE(server, nullptr);

  grpc::ChannelArguments args;
  args.SetSslTargetNameOverride("worker-a.test");
  const std::string addr = "127.0.0.1:" + std::to_string(port);
  auto mgr_stub = lm::WorkerTask::NewStub(
      grpc::CreateCustomChannel(addr, manager_tls.channel(), args));
  auto sub_stub = lm::WorkerTask::NewStub(
      grpc::CreateCustomChannel(addr, submitter_tls.channel(), args));

  // Manager 拉取快照获取 snapshot_fence
  lm::AdmissionSnapshotReq snap_req;
  snap_req.set_challenge(std::string(24, 'x'));
  lm::AdmissionSnapshot snap;
  {
    grpc::ClientContext ctx;
    ASSERT_TRUE(mgr_stub->GetAdmissionSnapshot(&ctx, snap_req, &snap).ok());
  }

  lm::TaskReq task_req;
  task_req.set_task_id("task-1");
  task_req.set_job_id("job-1");
  task_req.set_attempt_id(1);
  task_req.set_command("/bin/sh");
  task_req.add_args("-c");
  task_req.add_args("echo ok");

  // Manager 签发租约票据
  lm::IssueLeaseReq lease_req;
  lease_req.set_task_id("task-1");
  lease_req.set_job_id("job-1");
  lease_req.set_attempt_id(1);
  lease_req.set_task_fingerprint(lm::task_fingerprint(task_req));
  lease_req.set_submitter_identity("submitter.test");
  lease_req.set_worker_incarnation(77);
  lease_req.set_snapshot_fence(snap.snapshot_fence());
  lm::AdmissionTicket ticket;
  {
    grpc::ClientContext ctx;
    const auto st = mgr_stub->IssueLease(&ctx, lease_req, &ticket);
    ASSERT_TRUE(st.ok()) << st.error_message();
  }

  // Submitter 仅带 mTLS 证书 + 票据（不带 Bearer token）提交成功
  *task_req.mutable_ticket() = ticket;
  lm::TaskResult res;
  {
    grpc::ClientContext ctx;
    const auto st = sub_stub->Submit(&ctx, task_req, &res);
    ASSERT_TRUE(st.ok()) << st.error_message();
  }
  EXPECT_EQ(res.exit_code(), 0);
  EXPECT_EQ(res.stdout_tail(), "ok\n");

  server->Shutdown();
  events.stop();
}

}  // namespace

// ---------- Rescue（M6） ----------

namespace {

class FakeCpu : public CpuSource {
 public:
  bool read(CpuSnapshot& out) override {
    tick_ += 1000;
    out.cores = {{0, tick_ / 2, tick_}};  // 忙碌度 0.5
    return true;
  }

 private:
  uint64_t tick_ = 0;
};

struct RescueHarness {
  FakeCollector collector;
  std::unique_ptr<grpc::Server> mgr;
  std::unique_ptr<EventSender> events;
  std::unique_ptr<RescueSampler> sampler;
  std::unique_ptr<TaskService> svc;
  std::unique_ptr<grpc::Server> worker;
  std::shared_ptr<grpc::Channel> ch;
  explicit RescueHarness(uint32_t max_s = 15) {
    events = std::make_unique<EventSender>(
        [](const lm::TaskEvent&, std::chrono::milliseconds) { return grpc::Status::OK; },
        EventSender::Options{});
    sampler = std::make_unique<RescueSampler>(
        [] { return std::make_unique<FakeCpu>(); },
        [] {
          lm::Sample s;
          s.set_node_id("w1");
          s.set_mem_avail_ratio(0.7F);
          return s;
        });
    TaskConfig c = enabled_cfg();
    c.rescue_max_s = max_s;
    svc = std::make_unique<TaskService>(c, *events, sampler.get());
    int port = 0;
    grpc::ServerBuilder b;
    b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    b.RegisterService(svc.get());
    worker = b.BuildAndStart();
    ch = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
  }
};

TEST(WorkerRescue, EchoesSeqWithFreshSample) {
  RescueHarness h;
  auto stub = lm::WorkerTask::NewStub(h.ch);
  grpc::ClientContext ctx;
  auto stream = stub->Rescue(&ctx);
  int got = 0;
  for (uint64_t i = 1; i <= 1000; ++i) {
    lm::RescueReq req;
    req.set_seq(i);
    req.set_send_ts_us(static_cast<int64_t>(i) * 7);
    ASSERT_TRUE(stream->Write(req));
    lm::RescueResp resp;
    ASSERT_TRUE(stream->Read(&resp));
    EXPECT_EQ(resp.seq(), i);
    EXPECT_EQ(resp.send_ts_us(), static_cast<int64_t>(i) * 7);
    EXPECT_EQ(resp.sample().node_id(), "w1");
    EXPECT_FLOAT_EQ(resp.sample().mem_avail_ratio(), 0.7F);
    EXPECT_NEAR(resp.sample().cpu_busy(), 0.5, 1e-6);
    EXPECT_GT(resp.sample().ts_ms(), 0);
    ++got;
  }
  stream->WritesDone();
  EXPECT_TRUE(stream->Finish().ok());
  EXPECT_EQ(got, 1000);
  EXPECT_FALSE(h.sampler->active());
}

TEST(WorkerRescue, SecondStreamAborted) {
  RescueHarness h;
  auto stub = lm::WorkerTask::NewStub(h.ch);
  grpc::ClientContext c1;
  auto s1 = stub->Rescue(&c1);
  lm::RescueReq req;
  req.set_seq(1);
  ASSERT_TRUE(s1->Write(req));
  lm::RescueResp resp;
  ASSERT_TRUE(s1->Read(&resp));
  ASSERT_TRUE(wait_for([&] { return h.svc->rescue_active(); }));
  grpc::ClientContext c2;
  auto s2 = stub->Rescue(&c2);
  s2->WritesDone();
  EXPECT_EQ(s2->Finish().error_code(), grpc::StatusCode::ABORTED);
  req.set_seq(2);
  ASSERT_TRUE(s1->Write(req));
  ASSERT_TRUE(s1->Read(&resp));
  EXPECT_EQ(resp.seq(), 2U);
  s1->WritesDone();
  EXPECT_TRUE(s1->Finish().ok());
}

TEST(WorkerRescue, MaxDurationEnforced) {
  RescueHarness h(1);
  auto stub = lm::WorkerTask::NewStub(h.ch);
  grpc::ClientContext ctx;
  auto stream = stub->Rescue(&ctx);
  const auto t0 = std::chrono::steady_clock::now();
  lm::RescueResp resp;
  for (uint64_t i = 1;; ++i) {
    lm::RescueReq req;
    req.set_seq(i);
    if (!stream->Write(req) || !stream->Read(&resp)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
  }
  EXPECT_EQ(stream->Finish().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
  EXPECT_GE(ms, 950);
  EXPECT_FALSE(h.sampler->active());
}

}  // namespace
