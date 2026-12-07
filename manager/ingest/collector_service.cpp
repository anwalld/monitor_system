#include "collector_service.h"

#include <spdlog/spdlog.h>

#include <sys/random.h>

#include "lm/admission_tls.h"
#include "lm/clock.h"
#include "task.grpc.pb.h"

namespace lm::manager {

std::shared_ptr<std::mutex> CollectorService::snapshot_mutex_for(const std::string& node_id) {
  std::lock_guard<std::mutex> lk(snapshot_map_mu_);
  auto& mu = node_snapshot_mus_[node_id];
  if (!mu) mu = std::make_shared<std::mutex>();
  return mu;
}

grpc::Status CollectorService::Report(grpc::ServerContext* ctx, const lm::Sample* req,
                                      lm::Ack* /*resp*/) {
  if (auto why = table_.validate(*req)) {
    return {grpc::StatusCode::INVALID_ARGUMENT, *why};
  }
  const std::string ip = parse_peer_ip(ctx->peer());
  std::shared_ptr<std::mutex> node_mu;
  std::unique_lock<std::mutex> serial;
  if (creds_) {
    if (lm::admission_peer(*ctx) != req->node_id() || req->worker_incarnation() == 0 || ip.empty()) {
      return {grpc::StatusCode::PERMISSION_DENIED, "Worker identity does not match node"};
    }
    node_mu = snapshot_mutex_for(req->node_id());
    serial = std::unique_lock<std::mutex>(*node_mu);
    const auto addr = worker_addr_resolver_
                          ? worker_addr_resolver_(req->node_id(), ip, table_.options().worker_port)
                          : join_host_port(ip, table_.options().worker_port);
    grpc::ChannelArguments args;
    args.SetSslTargetNameOverride(req->node_id());  // Verify the configured node identity, not the transport IP.
    auto stub = lm::WorkerTask::NewStub(grpc::CreateCustomChannel(addr, creds_, args));
    lm::AdmissionSnapshotReq challenge;
    std::string nonce(24, '\0');
    if (::getentropy(nonce.data(), nonce.size()) != 0) return {grpc::StatusCode::UNAVAILABLE, "no entropy"};
    challenge.set_challenge(nonce);
    grpc::ClientContext outgoing;
    outgoing.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(300));
    lm::AdmissionSnapshot snapshot;
    std::vector<TicketOccupancy::TrackedTask> vanished_tasks;
    if (!stub->GetAdmissionSnapshot(&outgoing, challenge, &snapshot).ok() ||
        snapshot.challenge() != nonce || snapshot.node_id() != req->node_id() ||
        snapshot.worker_incarnation() != req->worker_incarnation() ||
        snapshot.covered_event_seq() < req->contiguous_event_seq() ||
        !table_.reconcile_ticket(snapshot, &vanished_tasks)) {
      return {grpc::StatusCode::FAILED_PRECONDITION, "Worker snapshot not confirmed"};
    }
    if (!vanished_tasks.empty()) {
      for (const auto& t : vanished_tasks) {
        lm::AttemptQueryReq qreq;
        qreq.set_job_id(t.key.first);
        qreq.set_attempt_id(t.key.second);
        qreq.set_task_id(t.task_id);
        lm::AttemptQueryResp qresp;
        grpc::ClientContext qctx;
        qctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(300));
        if (!stub->QueryAttempt(&qctx, qreq, &qresp).ok()) {
          // 暂时无法向 Worker 确认，保留在待确认集合中供后续对账重试
          continue;
        }
        std::optional<TaskKind> settled;
        switch (qresp.state()) {
          case lm::AttemptQueryResp::UNKNOWN:
            settled = TaskKind::kVoid;  // 从未核销的过期租约
            break;
          case lm::AttemptQueryResp::SUCCEEDED:
            settled = TaskKind::kDone;
            break;
          case lm::AttemptQueryResp::FAILED:
            settled = TaskKind::kFailed;
            break;
          case lm::AttemptQueryResp::RUNNING:
          case lm::AttemptQueryResp::FROZEN:
          default:
            break;  // 仍在运行或冻结：保留待确认状态
        }
        if (settled) {
          if (task_sink_) {
            TaskChange c;
            c.task_id = t.task_id;
            c.kind = *settled;
            c.ts_ms = lm::wall_ms();
            task_sink_(std::move(c));
          }
          table_.settle_ticket_task(req->node_id(), t.key);
        }
      }
    }
  }
  AcceptedSample acc;
  const auto r = table_.apply(*req, ip, lm::mono_ms(), lm::wall_ms(), &acc);
  if (serial.owns_lock()) serial.unlock();
  switch (r) {
    case NodeTable::Result::kAccepted:
      accepted_.fetch_add(1, std::memory_order_relaxed);
      if (acc.new_node) {
        spdlog::info("新节点 {} 地址 {} 核数 {}", req->node_id(), acc.addr, acc.ncpu);
      }
      if (acc.hint_runq_missing) {
        spdlog::info("节点 {} 未上报调度延迟，该项按 {} 计分，建议升级 Worker", req->node_id(),
                     table_.options().scoring.missing_score);
      }
      if (acc.hint_net_missing) {
        spdlog::info("节点 {} 没有网卡链路数据，网络分按 {} 计", req->node_id(),
                     table_.options().scoring.missing_score);
      }
      if (acc.evicted_changed) {
        if (acc.evicted) {
          spdlog::warn("节点 {} 关键指标越限，剔除（{}），分数 {:.3f}", req->node_id(),
                       acc.evict_reason, acc.score.total);
        } else {
          spdlog::info("节点 {} 关键指标恢复，回到候选集合，分数 {:.3f}", req->node_id(),
                       acc.score.total);
        }
      }
      if (acc.change && acc.change->from != acc.change->to) {
        const auto& c = *acc.change;
        if (c.to == NodeMode::kEvicted) {
          spdlog::warn("节点 {} 状态 {} → {}（{}）", c.node_id, mode_name(c.from), mode_name(c.to),
                       c.reason);
        } else {
          spdlog::info("节点 {} 状态 {} → {}", c.node_id, mode_name(c.from), mode_name(c.to));
        }
      }
      // 事件：新节点登记、上报引起的状态变化（剔除 → 慢启动等），由存储线程写 stream:events
      if (acc.new_node) {
        StateChange reg;
        reg.node_id = req->node_id();
        reg.since_wall_ms = acc.recv_wall_ms;
        acc.events = events_from_change(reg, acc.addr, acc.ncpu);
      }
      if (acc.change && acc.change->from != acc.change->to) {
        auto evs = events_from_change(*acc.change);
        acc.events.insert(acc.events.end(), evs.begin(), evs.end());
      }
      queue_.push(std::move(acc));  // 锁外入队
      break;
    case NodeTable::Result::kStale:
      stale_.fetch_add(1, std::memory_order_relaxed);
      break;
    case NodeTable::Result::kInvalid:
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid sample"};
  }
  return grpc::Status::OK;
}

grpc::Status CollectorService::OnTaskEvent(grpc::ServerContext* ctx, const lm::TaskEvent* req,
                                           lm::Ack* /*resp*/) {
  if (req->kind() == lm::TaskEvent::KIND_UNSPECIFIED) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "kind 不能为 KIND_UNSPECIFIED"};
  }
  if (req->task_id().empty()) return {grpc::StatusCode::INVALID_ARGUMENT, "task_id 不能为空"};
  if (creds_) {
    const auto node = lm::admission_peer(*ctx);
    if (node.empty() || !table_.ticket_event(node, req->worker_incarnation(), req->event_seq())) {
      return {grpc::StatusCode::FAILED_PRECONDITION, "event requires current Worker and continuous sequence"};
    }
    if (req->kind() == lm::TaskEvent::DONE || req->kind() == lm::TaskEvent::FAILED) {
      table_.settle_ticket_task_id(node, req->task_id());
    }
  } else if (req->worker_incarnation() != 0) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "ticket mode disabled"};
  }
  const auto r = table_.on_event(req->task_id(), req->kind(), lm::mono_ms());
  if (task_sink_) {
    // 迟到的也发：在途账已结算，但 task 表要更新（timeout → done）
    TaskChange c;
    c.task_id = req->task_id();
    c.ts_ms = lm::wall_ms();
    c.kind = req->kind() == lm::TaskEvent::RECEIVED ? TaskKind::kReceived
             : req->kind() == lm::TaskEvent::DONE   ? TaskKind::kDone
                                                    : TaskKind::kFailed;
    task_sink_(std::move(c));
  }
  if (r == InflightLedger::EventResult::kLate) {
    // 迟到或未知的事件只计数（M7 用它更新 task 表），Worker 不需要知道
    spdlog::debug("迟到的任务事件 {} {}", req->task_id(), lm::TaskEvent::Kind_Name(req->kind()));
  }
  return grpc::Status::OK;
}

}  // namespace lm::manager
