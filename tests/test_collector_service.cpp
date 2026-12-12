#include <gtest/gtest.h>

#include <grpcpp/grpcpp.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "ingest/collector_service.h"
#include "lm/clock.h"
#include "task.grpc.pb.h"
#include "test_tls_helper.h"

using namespace lm::manager;

namespace {

struct Harness {
  NodeTable table{NodeTable::Options{}};
  BoundedQueue<AcceptedSample> queue{16};
  CollectorService svc{table, queue};
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<lm::Collector::Stub> stub;
  Harness() {
    int port = 0;
    grpc::ServerBuilder b;
    b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    b.RegisterService(&svc);
    server = b.BuildAndStart();
    stub = lm::Collector::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
  }
  grpc::Status report(const lm::Sample& s) {
    grpc::ClientContext ctx;
    lm::Ack ack;
    return stub->Report(&ctx, s, &ack);
  }
  grpc::Status event(lm::TaskEvent::Kind k, const std::string& task_id = "t1") {
    grpc::ClientContext ctx;
    lm::TaskEvent e;
    e.set_task_id(task_id);
    e.set_kind(k);
    lm::Ack ack;
    return stub->OnTaskEvent(&ctx, e, &ack);
  }
};

TEST(CollectorService, ReportAcceptedAndQueued) {
  Harness h;
  lm::Sample s;
  s.set_node_id("w1");
  s.set_seq(1);
  s.add_core_busy(0.5F);
  ASSERT_TRUE(h.report(s).ok());
  auto n = h.table.get("w1");
  ASSERT_TRUE(n);
  EXPECT_EQ(n->addr, "127.0.0.1:50052");
  auto batch = h.queue.pop_batch(10, std::chrono::milliseconds(0));
  ASSERT_EQ(batch.size(), 1U);
  EXPECT_EQ(batch[0].sample.seq(), 1U);
}

TEST(CollectorService, StaleSampleStillOkButNotQueued) {
  Harness h;
  lm::Sample s;
  s.set_node_id("w1");
  s.set_seq(5);
  ASSERT_TRUE(h.report(s).ok());
  s.set_seq(4);
  ASSERT_TRUE(h.report(s).ok());
  EXPECT_EQ(h.queue.size(), 1U);
  EXPECT_EQ(h.svc.stale(), 1U);
}

TEST(CollectorService, EmptyNodeIdIsInvalidArgument) {
  Harness h;
  lm::Sample s;
  s.set_seq(1);
  EXPECT_EQ(h.report(s).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(h.table.counts(0).total, 0U);
}

TEST(CollectorService, TaskEventKindValidation) {
  Harness h;
  EXPECT_TRUE(h.event(lm::TaskEvent::RECEIVED).ok());
  EXPECT_EQ(h.event(lm::TaskEvent::KIND_UNSPECIFIED).error_code(),
            grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(h.event(lm::TaskEvent::DONE, "").error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

TEST(CollectorService, TaskEventsSettleLedgerAndLateIsOk) {
  Harness h;
  lm::Sample s;
  s.set_node_id("w1");
  s.set_seq(1);
  s.set_mem_avail_ratio(0.8F);
  ASSERT_TRUE(h.report(s).ok());
  ASSERT_TRUE(h.table.allocate(lm::mono_ms(), 0.5, "t9", 10).pick);
  EXPECT_EQ(h.table.inflight_snapshot("w1").inflight_tasks, 1);
  EXPECT_TRUE(h.event(lm::TaskEvent::RECEIVED, "t9").ok());
  EXPECT_TRUE(h.event(lm::TaskEvent::DONE, "t9").ok());
  EXPECT_EQ(h.table.inflight_snapshot("w1").inflight_tasks, 0);
  EXPECT_TRUE(h.event(lm::TaskEvent::DONE, "t9").ok());  // 迟到：OK，只计数
  EXPECT_EQ(h.table.inflight_totals().late_events, 1U);
}

class GatedSnapshotWorker final : public lm::WorkerTask::Service {
 public:
  GatedSnapshotWorker(std::string node_id, uint64_t incarnation, uint64_t covered_seq)
      : node_id_(std::move(node_id)), incarnation_(incarnation), covered_seq_(covered_seq) {}

  void set_gate_first_call(bool v) {
    std::lock_guard<std::mutex> lk(mu_);
    gate_first_ = v;
  }

  void set_response(uint64_t incarnation, uint64_t fence, uint64_t covered_seq) {
    std::lock_guard<std::mutex> lk(mu_);
    incarnation_ = incarnation;
    fixed_fence_ = fence;
    covered_seq_ = covered_seq;
  }

  bool wait_until_gated(int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return in_gate_; });
  }

  void release_gate() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      released_ = true;
    }
    cv_.notify_all();
  }

  void set_query_state(const std::string& job_id, lm::AttemptQueryResp::State st) {
    std::lock_guard<std::mutex> lk(mu_);
    query_states_[job_id] = st;
  }

  void set_query_fail(const std::string& job_id, bool fail) {
    std::lock_guard<std::mutex> lk(mu_);
    query_fail_[job_id] = fail;
  }

  int calls() const { return calls_.load(); }
  int max_active() const { return max_active_.load(); }

  grpc::Status QueryAttempt(grpc::ServerContext* ctx, const lm::AttemptQueryReq* req,
                            lm::AttemptQueryResp* out) override {
    if (lm::admission_peer(*ctx) != "manager.test") {
      return {grpc::StatusCode::PERMISSION_DENIED, "manager cert required"};
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (query_fail_[req->job_id()]) {
      return {grpc::StatusCode::UNAVAILABLE, "temporary query failure"};
    }
    auto it = query_states_.find(req->job_id());
    out->set_state(it != query_states_.end() ? it->second : lm::AttemptQueryResp::UNKNOWN);
    return grpc::Status::OK;
  }

  grpc::Status GetAdmissionSnapshot(grpc::ServerContext* ctx,
                                    const lm::AdmissionSnapshotReq* req,
                                    lm::AdmissionSnapshot* out) override {
    if (lm::admission_peer(*ctx) != "manager.test") {
      return {grpc::StatusCode::PERMISSION_DENIED, "manager cert required"};
    }
    const int cur = active_.fetch_add(1) + 1;
    int prev_max = max_active_.load();
    while (cur > prev_max && !max_active_.compare_exchange_weak(prev_max, cur)) {
    }
    const int call_idx = calls_.fetch_add(1) + 1;

    std::unique_lock<std::mutex> lk(mu_);
    if (gate_first_ && call_idx == 1) {
      in_gate_ = true;
      cv_.notify_all();
      cv_.wait(lk, [&] { return released_; });
    }
    out->set_node_id(node_id_);
    out->set_worker_incarnation(incarnation_);
    out->set_covered_event_seq(covered_seq_);
    out->set_max_concurrent(2);
    out->set_challenge(req->challenge());
    out->set_snapshot_fence(fixed_fence_ > 0 ? fixed_fence_ : ++auto_fence_);
    lk.unlock();

    active_.fetch_sub(1);
    return grpc::Status::OK;
  }

 private:
  const std::string node_id_;
  std::mutex mu_;
  std::condition_variable cv_;
  uint64_t incarnation_ = 0;
  uint64_t covered_seq_ = 0;
  uint64_t fixed_fence_ = 0;
  uint64_t auto_fence_ = 0;
  bool gate_first_ = false;
  bool in_gate_ = false;
  bool released_ = false;
  std::atomic<int> calls_{0};
  std::atomic<int> active_{0};
  std::atomic<int> max_active_{0};
  std::unordered_map<std::string, lm::AttemptQueryResp::State> query_states_;
  std::unordered_map<std::string, bool> query_fail_;
};

TEST(CollectorService, PerNodeLockDoesNotBlockHealthyNodeAndSerializesSameNode) {
  lm::test::TempMtlsBundle tls("collector_per_node");
  const auto manager_tls = tls.issue("manager.test");
  const auto node_a_tls = tls.issue("node-a.test");
  const auto node_b_tls = tls.issue("node-b.test");

  GatedSnapshotWorker worker_a("node-a.test", 101, 0);
  worker_a.set_gate_first_call(true);
  GatedSnapshotWorker worker_b("node-b.test", 202, 0);

  int port_a = 0;
  int port_b = 0;
  grpc::ServerBuilder ba;
  ba.AddListeningPort("127.0.0.1:0", node_a_tls.server(), &port_a);
  ba.RegisterService(&worker_a);
  auto srv_a = ba.BuildAndStart();
  ASSERT_NE(srv_a, nullptr);

  grpc::ServerBuilder bb;
  bb.AddListeningPort("127.0.0.1:0", node_b_tls.server(), &port_b);
  bb.RegisterService(&worker_b);
  auto srv_b = bb.BuildAndStart();
  ASSERT_NE(srv_b, nullptr);

  NodeTable table{NodeTable::Options{}};
  BoundedQueue<AcceptedSample> queue{16};
  CollectorService svc{table, queue};
  svc.set_admission_credentials(manager_tls.channel());
  const std::unordered_map<std::string, int> ports = {
      {"node-a.test", port_a},
      {"node-b.test", port_b},
  };
  svc.set_worker_addr_resolver(
      [&](const std::string& node_id, const std::string& ip, uint16_t default_port) {
        auto it = ports.find(node_id);
        return ip + ":" + std::to_string(it != ports.end() ? it->second : default_port);
      });

  int mgr_port = 0;
  grpc::ServerBuilder bm;
  bm.AddListeningPort("127.0.0.1:0", manager_tls.server(), &mgr_port);
  bm.RegisterService(&svc);
  auto srv_mgr = bm.BuildAndStart();
  ASSERT_NE(srv_mgr, nullptr);

  auto make_stub = [&](const lm::AdmissionTls& client_tls) {
    grpc::ChannelArguments args;
    args.SetSslTargetNameOverride("manager.test");
    return lm::Collector::NewStub(grpc::CreateCustomChannel(
        "127.0.0.1:" + std::to_string(mgr_port), client_tls.channel(), args));
  };
  auto stub_a = make_stub(node_a_tls);
  auto stub_b = make_stub(node_b_tls);

  auto send_report = [](lm::Collector::Stub& stub, const std::string& node, uint64_t inc,
                        uint64_t seq) {
    grpc::ClientContext ctx;
    lm::Sample s;
    s.set_node_id(node);
    s.set_worker_incarnation(inc);
    s.set_seq(seq);
    s.set_mem_avail_ratio(0.8F);
    s.add_core_busy(0.2F);
    lm::Ack ack;
    return stub.Report(&ctx, s, &ack);
  };

  grpc::Status st_a1;
  std::thread t_a1([&] { st_a1 = send_report(*stub_a, "node-a.test", 101, 1); });
  ASSERT_TRUE(worker_a.wait_until_gated());

  // 同节点的第二个 Report 必须等待第一个完成，不能并发进入 GetAdmissionSnapshot
  grpc::Status st_a2;
  std::thread t_a2([&] { st_a2 = send_report(*stub_a, "node-a.test", 101, 2); });
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  EXPECT_EQ(worker_a.calls(), 1);
  EXPECT_EQ(worker_a.max_active(), 1);

  // 健康节点 B 在释放节点 A 之前即可完成上报
  const auto st_b = send_report(*stub_b, "node-b.test", 202, 1);
  EXPECT_TRUE(st_b.ok()) << st_b.error_message();
  EXPECT_EQ(worker_b.calls(), 1);
  ASSERT_TRUE(table.get("node-b.test").has_value());

  // 释放节点 A 后，两次同节点上报按串行顺序全部完成
  worker_a.release_gate();
  t_a1.join();
  t_a2.join();
  EXPECT_TRUE(st_a1.ok()) << st_a1.error_message();
  EXPECT_TRUE(st_a2.ok()) << st_a2.error_message();
  EXPECT_EQ(worker_a.calls(), 2);
  EXPECT_EQ(worker_a.max_active(), 1);
  auto snap_a = table.get("node-a.test");
  ASSERT_TRUE(snap_a.has_value());
  EXPECT_EQ(snap_a->last_seq, 2U);

  srv_mgr->Shutdown();
  srv_a->Shutdown();
  srv_b->Shutdown();
}

TEST(CollectorService, RejectsGapRollbackAndRetiredIncarnationSnapshots) {
  lm::test::TempMtlsBundle tls("collector_reconcile");
  const auto manager_tls = tls.issue("manager.test");
  const auto node_a_tls = tls.issue("node-a.test");

  GatedSnapshotWorker worker_a("node-a.test", 100, 5);
  worker_a.set_response(100, 10, 5);

  int port_a = 0;
  grpc::ServerBuilder ba;
  ba.AddListeningPort("127.0.0.1:0", node_a_tls.server(), &port_a);
  ba.RegisterService(&worker_a);
  auto srv_a = ba.BuildAndStart();
  ASSERT_NE(srv_a, nullptr);

  NodeTable table{NodeTable::Options{}};
  BoundedQueue<AcceptedSample> queue{16};
  CollectorService svc{table, queue};
  svc.set_admission_credentials(manager_tls.channel());
  svc.set_worker_addr_resolver([&](const std::string&, const std::string& ip, uint16_t) {
    return ip + ":" + std::to_string(port_a);
  });

  int mgr_port = 0;
  grpc::ServerBuilder bm;
  bm.AddListeningPort("127.0.0.1:0", manager_tls.server(), &mgr_port);
  bm.RegisterService(&svc);
  auto srv_mgr = bm.BuildAndStart();
  ASSERT_NE(srv_mgr, nullptr);

  grpc::ChannelArguments args;
  args.SetSslTargetNameOverride("manager.test");
  auto stub_a = lm::Collector::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(mgr_port), node_a_tls.channel(), args));

  auto report = [&](uint64_t inc, uint64_t seq, uint64_t contiguous_seq) {
    grpc::ClientContext ctx;
    lm::Sample s;
    s.set_node_id("node-a.test");
    s.set_worker_incarnation(inc);
    s.set_seq(seq);
    s.set_contiguous_event_seq(contiguous_seq);
    s.set_mem_avail_ratio(0.8F);
    s.add_core_busy(0.2F);
    lm::Ack ack;
    return stub_a->Report(&ctx, s, &ack);
  };

  // 1. 初始确认状态：incarnation=100, fence=10, covered=5
  ASSERT_TRUE(report(100, 1, 5).ok());
  ASSERT_TRUE(table.get("node-a.test").has_value());
  EXPECT_EQ(table.get("node-a.test")->last_seq, 1U);

  // 2. 快照未覆盖事件缺口（covered=5 < contiguous=7）-> 拒绝，不覆盖状态
  worker_a.set_response(100, 11, 5);
  EXPECT_EQ(report(100, 2, 7).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(table.get("node-a.test")->last_seq, 1U);

  // 3. 回退的 fence（fence=9 < 10）-> 拒绝，不覆盖状态
  worker_a.set_response(100, 9, 5);
  EXPECT_EQ(report(100, 3, 5).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(table.get("node-a.test")->last_seq, 1U);

  // 4. Worker 重启到新实例（incarnation=200, fence=1, covered=0）-> 接受
  worker_a.set_response(200, 1, 0);
  ASSERT_TRUE(report(200, 4, 0).ok());
  EXPECT_EQ(table.get("node-a.test")->last_seq, 4U);

  // 5. 重启后迟到的旧实例（incarnation=100, 即使 fence=99 更高）-> 拒绝，不覆盖已确认状态
  worker_a.set_response(100, 99, 6);
  EXPECT_EQ(report(100, 5, 6).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(table.get("node-a.test")->last_seq, 4U);

  srv_mgr->Shutdown();
  srv_a->Shutdown();
}

TEST(CollectorService, SettlesVanishedTicketsByWorkerAuthority) {
  lm::test::TempMtlsBundle tls("collector_ticket_settle");
  const auto manager_tls = tls.issue("manager.test");
  const auto node_a_tls = tls.issue("node-a.test");

  GatedSnapshotWorker worker_a("node-a.test", 100, 0);
  int port_a = 0;
  grpc::ServerBuilder ba;
  ba.AddListeningPort("127.0.0.1:0", node_a_tls.server(), &port_a);
  ba.RegisterService(&worker_a);
  auto srv_a = ba.BuildAndStart();
  ASSERT_NE(srv_a, nullptr);

  NodeTable::Options opt;
  opt.ticket_mode = true;
  NodeTable table{opt};
  BoundedQueue<AcceptedSample> queue{16};
  CollectorService svc{table, queue};
  svc.set_admission_credentials(manager_tls.channel());
  svc.set_worker_addr_resolver([&](const std::string&, const std::string& ip, uint16_t) {
    return ip + ":" + std::to_string(port_a);
  });

  std::mutex sink_mu;
  std::vector<TaskChange> sink_changes;
  svc.set_task_sink([&](TaskChange c) {
    std::lock_guard<std::mutex> lk(sink_mu);
    sink_changes.push_back(std::move(c));
  });

  int mgr_port = 0;
  grpc::ServerBuilder bm;
  bm.AddListeningPort("127.0.0.1:0", manager_tls.server(), &mgr_port);
  bm.RegisterService(&svc);
  auto srv_mgr = bm.BuildAndStart();
  ASSERT_NE(srv_mgr, nullptr);

  grpc::ChannelArguments args;
  args.SetSslTargetNameOverride("manager.test");
  auto stub_a = lm::Collector::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(mgr_port), node_a_tls.channel(), args));

  auto report = [&](uint64_t seq) {
    grpc::ClientContext ctx;
    lm::Sample s;
    s.set_node_id("node-a.test");
    s.set_worker_incarnation(100);
    s.set_max_concurrent(2);
    s.set_seq(seq);
    s.set_mem_avail_ratio(0.8F);
    s.add_core_busy(0.2F);
    lm::Ack ack;
    return stub_a->Report(&ctx, s, &ack);
  };

  // 先建立 node-a.test 的初始就绪快照（max_concurrent=2）
  ASSERT_TRUE(report(1).ok());

  // 1) 未核销过期租约（Worker 查询返回 UNKNOWN）-> 结算为 kVoid，且仅结算一次
  auto r_void = table.reserve_ticket(lm::mono_ms(), 0.0, {"job-void", 1}, "t-void");
  ASSERT_TRUE(r_void.pick.has_value());
  ASSERT_TRUE(table.finish_ticket("node-a.test", 100, {"job-void", 1}, true, false));

  // 2) 已成功但终态事件丢失（Worker 查询返回 SUCCEEDED）-> 结算为 kDone
  auto r_done = table.reserve_ticket(lm::mono_ms(), 0.0, {"job-done", 1}, "t-done");
  ASSERT_TRUE(r_done.pick.has_value());
  ASSERT_TRUE(table.finish_ticket("node-a.test", 100, {"job-done", 1}, true, false));
  worker_a.set_query_state("job-done", lm::AttemptQueryResp::SUCCEEDED);

  // 下一次对账快照空（两者都不在 members 中）
  ASSERT_TRUE(report(2).ok());
  {
    std::lock_guard<std::mutex> lk(sink_mu);
    ASSERT_EQ(sink_changes.size(), 2U);
    std::unordered_map<std::string, TaskKind> by_id;
    for (const auto& c : sink_changes) by_id[c.task_id] = c.kind;
    EXPECT_EQ(by_id["t-void"], TaskKind::kVoid);
    EXPECT_EQ(by_id["t-done"], TaskKind::kDone);
  }

  // 再次对账不应重复结算
  ASSERT_TRUE(report(3).ok());
  {
    std::lock_guard<std::mutex> lk(sink_mu);
    EXPECT_EQ(sink_changes.size(), 2U);
  }

  // 3) 失败任务（终态事件丢失）+ 暂时查询失败的待确认任务
  auto r_fail = table.reserve_ticket(lm::mono_ms(), 0.0, {"job-fail", 1}, "t-fail");
  ASSERT_TRUE(r_fail.pick.has_value());
  ASSERT_TRUE(table.finish_ticket("node-a.test", 100, {"job-fail", 1}, true, false));
  worker_a.set_query_state("job-fail", lm::AttemptQueryResp::FAILED);

  auto r_retry = table.reserve_ticket(lm::mono_ms(), 0.0, {"job-retry", 1}, "t-retry");
  ASSERT_TRUE(r_retry.pick.has_value());
  ASSERT_TRUE(table.finish_ticket("node-a.test", 100, {"job-retry", 1}, true, false));
  worker_a.set_query_fail("job-retry", true);

  ASSERT_TRUE(report(4).ok());
  {
    std::lock_guard<std::mutex> lk(sink_mu);
    ASSERT_EQ(sink_changes.size(), 3U);
    EXPECT_EQ(sink_changes[2].task_id, "t-fail");
    EXPECT_EQ(sink_changes[2].kind, TaskKind::kFailed);
  }

  // Worker 查询恢复后，待确认任务落入正确终态 kDone
  worker_a.set_query_fail("job-retry", false);
  worker_a.set_query_state("job-retry", lm::AttemptQueryResp::SUCCEEDED);
  ASSERT_TRUE(report(5).ok());
  {
    std::lock_guard<std::mutex> lk(sink_mu);
    ASSERT_EQ(sink_changes.size(), 4U);
    EXPECT_EQ(sink_changes[3].task_id, "t-retry");
    EXPECT_EQ(sink_changes[3].kind, TaskKind::kDone);
  }

  srv_mgr->Shutdown();
  srv_a->Shutdown();
}

}  // namespace
