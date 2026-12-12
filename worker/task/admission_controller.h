#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <string>

#include <grpcpp/support/status.h>
#include "task.pb.h"

namespace lm::worker {

// Owns the local lease and attempt state. The ledger must already exist in a
// private directory; the Worker takes an exclusive lock for its entire lifetime.
class AdmissionController {
 public:
  using Clock = std::chrono::steady_clock;
  AdmissionController(std::string node, uint64_t incarnation, unsigned limit,
                      const std::string& ledger_path);
  ~AdmissionController();
  AdmissionController(const AdmissionController&) = delete;
  AdmissionController& operator=(const AdmissionController&) = delete;

  grpc::Status issue(const IssueLeaseReq&, AdmissionTicket*, Clock::time_point now = Clock::now());
  grpc::Status accept(const TaskReq&, const std::string& identity, const std::string& fingerprint,
                      AttemptQueryResp*, bool* start, Clock::time_point now = Clock::now());
  grpc::Status complete(const TaskReq&, const TaskResult&);
  grpc::Status query(const AttemptQueryReq&, const std::string& identity, bool manager,
                     AttemptQueryResp*) const;
  AdmissionSnapshot snapshot(Clock::time_point now = Clock::now()) const;

 private:
  using Key = std::pair<std::string, uint64_t>;
  struct Attempt {
    std::string identity;
    std::string fingerprint;
    std::string task_id;
    AttemptQueryResp state;
  };
  struct Lease {
    IssueLeaseReq request;
    std::string ticket_id;
    Clock::time_point deadline;
  };
  bool append(const Key&, const Attempt&);
  void restore();
  static void prune(std::map<Key, Lease>&, Clock::time_point);
  const std::string node_;
  const uint64_t incarnation_;
  const unsigned limit_;
  int fd_ = -1;
  bool healthy_ = true;
  mutable std::mutex mu_;
  std::map<Key, Lease> leases_;
  std::map<Key, Attempt> attempts_;
  std::map<Key, AdmissionSnapshot::Member::State> active_attempts_;  // 仅保存 RUNNING / FROZEN，避免 snapshot 扫描终态历史
  unsigned occupied_ = 0;
};

}  // namespace lm::worker
