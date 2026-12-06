#pragma once

// WorkerTask gRPC 服务（M5）：Submit 执行白名单里的命令并上报 RECEIVED、DONE/FAILED；Probe 回 seq；
// Rescue 在 M6 实现（基类默认返回 UNIMPLEMENTED）。

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "admission_controller.h"
#include "event_sender.h"
#include "rescue_sampler.h"
#include "lm/config.h"
#include "task.grpc.pb.h"

namespace lm::worker {

struct TaskConfig {
  bool enabled = false;
  std::string listen = "0.0.0.0:50052";
  std::vector<std::string> allowed_commands;
  std::string token;
  std::string work_root_dir;
  bool require_ticket = false;
  std::string ledger_path, manager_identity, node_id;
  uint64_t incarnation = 0;
  int max_concurrent = 0;  // 解析后为实际值（0 → 2 × 核数）
  uint32_t default_timeout_s = 300;
  uint32_t max_timeout_s = 3600;
  std::size_t output_tail_bytes = 4096;
  uint32_t rescue_max_s = 15;  // 一条急救流的最长时长

  // 解析 task 段；环境变量 LM_TASK_TOKEN 非空时覆盖 token。不合法抛 lm::ConfigError。
  static TaskConfig parse(const lm::Config& cfg, unsigned ncpu, const char* env_token);
};

class TaskService final : public lm::WorkerTask::Service {
 public:
  // sampler 为空时 Rescue 返回 UNIMPLEMENTED。
  TaskService(TaskConfig cfg, EventSender& events, RescueSampler* sampler = nullptr);

  grpc::Status Submit(grpc::ServerContext* ctx, const lm::TaskReq* req,
                      lm::TaskResult* resp) override;
  grpc::Status Probe(grpc::ServerContext* ctx, const lm::ProbeReq* req,
                     lm::ProbeResp* resp) override;
  grpc::Status Rescue(grpc::ServerContext* ctx,
                      grpc::ServerReaderWriter<lm::RescueResp, lm::RescueReq>* stream) override;

  grpc::Status QueryAttempt(grpc::ServerContext*, const lm::AttemptQueryReq*, lm::AttemptQueryResp*) override;
  grpc::Status IssueLease(grpc::ServerContext*, const lm::IssueLeaseReq*, lm::AdmissionTicket*) override;
  grpc::Status GetAdmissionSnapshot(grpc::ServerContext*, const lm::AdmissionSnapshotReq*, lm::AdmissionSnapshot*) override;
  void decorate(lm::Sample&) const;

  uint64_t rescues() const { return rescues_.load(); }
  bool rescue_active() const { return rescue_active_.load(); }

  int running() const { return running_.load(); }
  uint64_t done() const { return done_.load(); }
  uint64_t failed() const { return failed_.load(); }
  uint64_t rejected() const { return rejected_.load(); }

 private:
  void emit(const std::string& task_id, lm::TaskEvent::Kind kind, uint32_t exec_ms, uint64_t attempt_id = 0);

  const TaskConfig cfg_;
  const std::unordered_set<std::string> allowed_;
  EventSender& events_;
  RescueSampler* sampler_;
  std::unique_ptr<AdmissionController> admission_;
  uint64_t snapshot_fence_ = 0;  // Under state_mu_.
  mutable std::mutex state_mu_;  // Serialize state transitions and event publication.
  std::mutex rescue_mu_;  // 同一时刻只服务一条急救流
  std::atomic<bool> rescue_active_{false};
  std::atomic<uint64_t> rescues_{0};
  std::atomic<int> running_{0};
  std::atomic<uint64_t> done_{0};
  std::atomic<uint64_t> failed_{0};
  std::atomic<uint64_t> rejected_{0};
};

// 清空本进程的 ambient capability，之后 exec 的子进程不再继承能力（Linux）。其他平台返回 true。
bool clear_ambient_caps(std::string* err);

}  // namespace lm::worker
