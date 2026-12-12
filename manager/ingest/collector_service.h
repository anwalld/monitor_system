#pragma once

// Collector gRPC 服务：接收 Worker 上报与任务事件。
// Report 在节点表锁内更新内存状态，锁外把待写数据交给存储队列；不做任何 IO。

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <grpcpp/grpcpp.h>
#include "monitor.grpc.pb.h"
#include "node_table.h"
#include "storage/storage_queue.h"
#include "storage/task_rows.h"

namespace lm::manager {

class CollectorService final : public lm::Collector::Service {
 public:
  CollectorService(NodeTable& table, BoundedQueue<AcceptedSample>& queue)
      : table_(table), queue_(queue) {}

  grpc::Status Report(grpc::ServerContext* ctx, const lm::Sample* req, lm::Ack* resp) override;
  grpc::Status OnTaskEvent(grpc::ServerContext* ctx, const lm::TaskEvent* req,
                           lm::Ack* resp) override;

  using WorkerAddrResolver =
      std::function<std::string(const std::string& node_id, const std::string& ip, uint16_t port)>;

  void set_admission_credentials(std::shared_ptr<grpc::ChannelCredentials> c) { creds_ = std::move(c); }
  void set_worker_addr_resolver(WorkerAddrResolver r) { worker_addr_resolver_ = std::move(r); }
  void set_task_sink(TaskSink s) { task_sink_ = std::move(s); }

  uint64_t accepted() const { return accepted_.load(); }
  uint64_t stale() const { return stale_.load(); }

 private:
  std::shared_ptr<std::mutex> snapshot_mutex_for(const std::string& node_id);

  NodeTable& table_;
  BoundedQueue<AcceptedSample>& queue_;
  TaskSink task_sink_;
  std::shared_ptr<grpc::ChannelCredentials> creds_;
  WorkerAddrResolver worker_addr_resolver_;
  std::mutex snapshot_map_mu_;
  std::unordered_map<std::string, std::shared_ptr<std::mutex>> node_snapshot_mus_;
  std::atomic<uint64_t> accepted_{0};
  std::atomic<uint64_t> stale_{0};
};

}  // namespace lm::manager
