#include "scheduler_service.h"

#include <cstdio>

#include <spdlog/spdlog.h>

#include "lm/clock.h"
#include "lm/admission_tls.h"

namespace lm::manager {

SchedulerService::SchedulerService(NodeTable& table, Options opt)
    : table_(table), opt_(opt) {
  const int64_t start = opt_.start_wall_ms != 0 ? opt_.start_wall_ms : lm::wall_ms();
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(start));
  prefix_ = buf;
  rng_.seed(opt_.seed != 0 ? opt_.seed : std::random_device{}());
}

double SchedulerService::uniform() {
  std::lock_guard<std::mutex> lk(rng_mu_);
  return std::uniform_real_distribution<double>(0.0, 1.0)(rng_);
}

grpc::Status SchedulerService::Allocate(grpc::ServerContext* ctx, const lm::AllocateReq* req,
                                        lm::AllocateResp* resp) {
  if (req->client_id().empty()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "client_id 不能为空"};
  }
  if (req->client_id().size() > opt_.max_client_id_len) {
    return {grpc::StatusCode::INVALID_ARGUMENT,
            "client_id 超过 " + std::to_string(opt_.max_client_id_len) + " 字节"};
  }
  const std::optional<Policy> policy = parse_policy(req->policy());
  if (!policy) {
    return {grpc::StatusCode::INVALID_ARGUMENT,
            "未知的分配策略 " + req->policy() + "（可选 score、score_nopred、rr、wrr）"};
  }
  if (*policy != Policy::kScore && !opt_.allow_policy) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "对照策略未开启（allocation.allow_policy）"};
  }
  const double u = uniform();  // 锁外生成随机数和 task_id
  const uint64_t seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
  std::string task_id = prefix_ + "-" + std::to_string(seq);
  const bool ticket_mode = opt_.admission_credentials != nullptr;
  const TicketOccupancy::Key key{req->job_id().empty() ? task_id : req->job_id(),
                                 req->attempt_id() == 0 ? 1 : req->attempt_id()};
  std::string peer;
  if (ticket_mode) {
    peer = lm::admission_peer(*ctx);
    if (peer.empty()) return {grpc::StatusCode::UNAUTHENTICATED, "client certificate required"};
    if (req->task_fingerprint().size() != 32 || key.first.size() > 128 || *policy != Policy::kScore) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "ticket allocation requires SHA-256 and score policy"};
    }
  } else if (!req->task_fingerprint().empty()) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "ticket mode disabled"};
  }
  const SelectResult r = ticket_mode ? table_.reserve_ticket(lm::mono_ms(), u, key, task_id)
                                     : table_.allocate(lm::mono_ms(), u, task_id, req->input_bytes(), *policy);
  if (!r.pick) {
    rejected_.fetch_add(1, std::memory_order_relaxed);
    return {grpc::StatusCode::RESOURCE_EXHAUSTED,
            "没有可用节点：总数 " + std::to_string(r.total) + "，剔除 " + std::to_string(r.evicted) +
                "，失联 " + std::to_string(r.lost) + "，在途已满 " +
                std::to_string(r.full)};
  }
  if (ticket_mode) {
    grpc::ChannelArguments args;
    args.SetSslTargetNameOverride(r.pick->node_id);
    auto stub = lm::WorkerTask::NewStub(grpc::CreateCustomChannel(r.pick->addr, opt_.admission_credentials, args));
    IssueLeaseReq lease;
    lease.set_worker_incarnation(r.pick->incarnation);
    lease.set_snapshot_fence(r.pick->snapshot_fence);
    lease.set_task_id(task_id);
    lease.set_job_id(key.first);
    lease.set_attempt_id(key.second);
    lease.set_task_fingerprint(req->task_fingerprint());
    lease.set_submitter_identity(peer);
    grpc::ClientContext outgoing;
    outgoing.set_deadline(std::min(ctx->deadline(), std::chrono::system_clock::now() + std::chrono::seconds(1)));
    AdmissionTicket ticket;
    auto status = stub->IssueLease(&outgoing, lease, &ticket);
    const bool issued = status.ok() && ticket.node_id() == r.pick->node_id &&
        ticket.worker_incarnation() == r.pick->incarnation && ticket.job_id() == key.first &&
        ticket.attempt_id() == key.second && ticket.ticket_id().size() == 24;
    const bool definite = status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED ||
        status.error_code() == grpc::StatusCode::ALREADY_EXISTS ||
        status.error_code() == grpc::StatusCode::INVALID_ARGUMENT ||
        status.error_code() == grpc::StatusCode::FAILED_PRECONDITION ||
        status.error_code() == grpc::StatusCode::PERMISSION_DENIED;
    const bool current = table_.finish_ticket(r.pick->node_id, r.pick->incarnation, key, issued, definite);
    if (!status.ok()) return status;
    if (!issued || !current) return {grpc::StatusCode::FAILED_PRECONDITION, "Worker lease generation changed"};
    *resp->mutable_ticket() = std::move(ticket);
  }
  if (task_sink_) {
    TaskChange c;
    c.task_id = task_id;
    c.node_id = r.pick->node_id;
    c.input_bytes = req->input_bytes();
    c.kind = TaskKind::kAllocated;
    c.ts_ms = lm::wall_ms();
    task_sink_(std::move(c));
  }
  resp->set_task_id(std::move(task_id));
  resp->set_worker_addr(r.pick->addr);
  allocated_.fetch_add(1, std::memory_order_relaxed);
  spdlog::debug("分配 {} → {}（{}），概率 {:.3f}，客户端 {}，输入 {} 字节，类型 {}，策略 {}",
                resp->task_id(), r.pick->node_id, r.pick->addr, r.pick->prob, req->client_id(),
                req->input_bytes(), req->kind(), policy_name(*policy));
  return grpc::Status::OK;
}

grpc::Status SchedulerService::MarkSent(grpc::ServerContext* /*ctx*/, const lm::TaskRef* req,
                                        lm::Ack* /*resp*/) {
  if (req->task_id().empty()) return {grpc::StatusCode::INVALID_ARGUMENT, "task_id 不能为空"};
  if (table_.mark_sent(req->task_id(), lm::mono_ms()) == InflightLedger::MarkResult::kNotFound) {
    return {grpc::StatusCode::NOT_FOUND, "未知任务 " + req->task_id()};
  }
  if (task_sink_) {
    TaskChange c;
    c.task_id = req->task_id();
    c.kind = TaskKind::kSent;
    c.ts_ms = lm::wall_ms();
    task_sink_(std::move(c));
  }
  return grpc::Status::OK;
}

}  // namespace lm::manager
