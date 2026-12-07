#include "task_service.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include "lm/task_fingerprint.h"

#include "lm/admission_tls.h"

#include <spdlog/spdlog.h>

#ifdef __linux__
#include <sys/prctl.h>
#include <cerrno>
#include <cstring>
#endif

#include "task_runner.h"

namespace lm::worker {

namespace {

constexpr std::size_t kMaxTaskIdLen = 128;


int64_t wall_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

TaskConfig TaskConfig::parse(const lm::Config& cfg, unsigned ncpu, const char* env_token) {
  TaskConfig c;
  c.enabled = cfg.get<bool>("task.enabled", false);
  c.listen = cfg.get<std::string>("task.listen", c.listen);
  c.token = cfg.get<std::string>("task.token", "");
  c.work_root_dir = cfg.get<std::string>("task.work_root_dir", "");
  c.require_ticket = cfg.get<bool>("task.require_ticket", false);
  c.ledger_path = cfg.get<std::string>("task.ledger_path", "");
  c.manager_identity = cfg.get<std::string>("admission_tls.manager_identity", "");
  const bool env_has_token = env_token != nullptr && env_token[0] != '\0';
  if (env_has_token) c.token = env_token;
  if (c.require_ticket) {
    if (!c.token.empty()) {
      throw lm::ConfigError(env_has_token
                                ? "ticket mode conflicts with legacy token in LM_TASK_TOKEN"
                                : "ticket mode conflicts with legacy token in task.token");
    }
    if (c.ledger_path.empty() || c.manager_identity.empty()) {
      throw lm::ConfigError(
          "ticket mode requires task.ledger_path and admission_tls.manager_identity");
    }
  }
  c.max_concurrent = cfg.get<int>("task.max_concurrent", 0);
  c.default_timeout_s = cfg.get<uint32_t>("task.default_timeout_s", c.default_timeout_s);
  c.max_timeout_s = cfg.get<uint32_t>("task.max_timeout_s", c.max_timeout_s);
  c.output_tail_bytes = cfg.get<std::size_t>("task.output_tail_bytes", c.output_tail_bytes);
  c.rescue_max_s = cfg.get<uint32_t>("task.rescue_max_s", c.rescue_max_s);
  const YAML::Node list = cfg.node("task.allowed_commands");
  if (list.IsDefined() && !list.IsNull()) {
    if (!list.IsSequence()) throw lm::ConfigError("配置项 task.allowed_commands 必须是列表");
    for (const auto& n : list) {
      const auto cmd = n.as<std::string>();
      if (cmd.empty() || cmd.front() != '/') {
        throw lm::ConfigError("配置项 task.allowed_commands 只能写绝对路径：" + cmd);
      }
      c.allowed_commands.push_back(cmd);
    }
  }
  if (c.max_concurrent < 0) throw lm::ConfigError("配置项 task.max_concurrent 不能为负");
  if (c.max_concurrent == 0) c.max_concurrent = static_cast<int>(2 * (ncpu == 0 ? 1 : ncpu));
  if (c.rescue_max_s == 0) throw lm::ConfigError("配置项 task.rescue_max_s 必须大于 0");
  if (c.default_timeout_s == 0) throw lm::ConfigError("配置项 task.default_timeout_s 必须大于 0");
  if (c.max_timeout_s < c.default_timeout_s) {
    throw lm::ConfigError("配置项 task.max_timeout_s 不能小于 task.default_timeout_s");
  }
  return c;
}

TaskService::TaskService(TaskConfig cfg, EventSender& events, RescueSampler* sampler)
    : cfg_(std::move(cfg)),
      allowed_(cfg_.allowed_commands.begin(), cfg_.allowed_commands.end()),
      events_(events),
      sampler_(sampler) {
  if (cfg_.require_ticket) {
    admission_ = std::make_unique<AdmissionController>(cfg_.node_id, cfg_.incarnation,
                                                       cfg_.max_concurrent, cfg_.ledger_path);
  }
}

void TaskService::emit(const std::string& task_id, lm::TaskEvent::Kind kind, uint32_t exec_ms, uint64_t attempt_id) {
  lm::TaskEvent e;
  e.set_task_id(task_id);
  e.set_kind(kind);
  e.set_ts_ms(wall_ms());
  e.set_exec_ms(exec_ms);
  e.set_attempt_id(attempt_id);
  events_.enqueue(std::move(e));
}

grpc::Status TaskService::Submit(grpc::ServerContext* ctx, const lm::TaskReq* req,
                                 lm::TaskResult* resp) {
  if (req->task_id().empty() || req->task_id().size() > kMaxTaskIdLen) {
    rejected_.fetch_add(1, std::memory_order_relaxed);
    return {grpc::StatusCode::INVALID_ARGUMENT, "task_id 为空或超过 128 字节"};
  }
  if (!cfg_.token.empty()) {
    const auto& md = ctx->client_metadata();
    auto it = md.find("authorization");
    if (it == md.end() || std::string(it->second.data(), it->second.size()) != "Bearer " + cfg_.token) {
      rejected_.fetch_add(1, std::memory_order_relaxed);
      return {grpc::StatusCode::UNAUTHENTICATED, "token 不正确"};
    }
  }
  const auto identity = admission_ ? lm::admission_peer(*ctx) : std::string{};
  if (admission_ && identity.empty()) return {grpc::StatusCode::UNAUTHENTICATED, "client certificate required"};
  if (admission_ && identity == cfg_.manager_identity) return {grpc::StatusCode::PERMISSION_DENIED, "submitter identity required"};
  if ((admission_ != nullptr) != req->has_ticket()) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "request and Worker ticket mode differ"};
  }
  if (req->command().find('\0') != std::string::npos ||
      std::any_of(req->args().begin(), req->args().end(), [](const auto& a) { return a.find('\0') != std::string::npos; })) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "command or argument contains NUL"};
  }
  if (allowed_.count(req->command()) == 0) {
    rejected_.fetch_add(1, std::memory_order_relaxed);
    return {grpc::StatusCode::PERMISSION_DENIED, "命令不在白名单中：" + req->command()};
  }
  if (req->timeout_s() > cfg_.max_timeout_s) {
    rejected_.fetch_add(1, std::memory_order_relaxed);
    return {grpc::StatusCode::INVALID_ARGUMENT,
            "timeout_s 超过上限 " + std::to_string(cfg_.max_timeout_s)};
  }
  std::string work_dir;
  if (!req->attempt_work_dir().empty()) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path supplied(req->attempt_work_dir());
    if (cfg_.work_root_dir.empty() || !supplied.is_absolute() ||
        req->attempt_work_dir().find('\0') != std::string::npos) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid attempt_work_dir"};
    }
    const auto root = fs::canonical(cfg_.work_root_dir, ec);
    if (ec || !fs::is_directory(root, ec)) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid work_root_dir"};
    }
    const auto resolved = fs::weakly_canonical(supplied, ec);
    const auto relative = resolved.lexically_relative(root);
    if (ec || relative.empty() || relative == "." || *relative.begin() == "..") {
      return {grpc::StatusCode::INVALID_ARGUMENT, "attempt_work_dir is outside work_root_dir"};
    }
    work_dir = resolved.string();
  }
  if (admission_) {
    std::lock_guard<std::mutex> lock(state_mu_);
    if (ctx->IsCancelled()) return {grpc::StatusCode::CANCELLED, "cancelled before admission"};
    bool start = false;
    lm::AttemptQueryResp existing;
    auto status = admission_->accept(*req, identity, lm::task_fingerprint(*req), &existing, &start);
    if (!status.ok()) {
      if (status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED) {
        emit(req->task_id(), lm::TaskEvent::FAILED, 0, req->attempt_id());
      }
      return status;
    }
    if (!start) {
      if (existing.has_result()) { *resp = existing.result(); return grpc::Status::OK; }
      return {grpc::StatusCode::FAILED_PRECONDITION, lm::AttemptQueryResp::State_Name(existing.state())};
    }
    running_.fetch_add(1);
    emit(req->task_id(), lm::TaskEvent::RECEIVED, 0, req->attempt_id());
  } else if (running_.fetch_add(1) >= cfg_.max_concurrent) {
    running_.fetch_sub(1);
    rejected_.fetch_add(1, std::memory_order_relaxed);
    emit(req->task_id(), lm::TaskEvent::FAILED, 0);  // 让 Manager 立即销账
    return {grpc::StatusCode::RESOURCE_EXHAUSTED,
            "并发任务已达上限 " + std::to_string(cfg_.max_concurrent)};
  }

  if (!admission_) emit(req->task_id(), lm::TaskEvent::RECEIVED, 0);
  RunSpec spec;
  spec.command = req->command();
  spec.args.assign(req->args().begin(), req->args().end());
  spec.env = {"PATH=/usr/local/bin:/usr/bin:/bin", "LM_TASK_ID=" + req->task_id()};
  if (req->ros_domain_id() >= 1 && req->ros_domain_id() <= 232) {
    spec.env.push_back("ROS_DOMAIN_ID=" + std::to_string(req->ros_domain_id()));
  }
  if (!work_dir.empty()) spec.env.push_back("LM_ATTEMPT_DIR=" + work_dir);
  spec.timeout_ms = static_cast<int64_t>(req->timeout_s() != 0 ? req->timeout_s()
                                                               : cfg_.default_timeout_s) * 1000;
  spec.tail_bytes = cfg_.output_tail_bytes;
  const RunResult r = run_task(spec, [ctx] { return ctx->IsCancelled(); });
  resp->set_task_id(req->task_id());
  resp->set_exit_code(r.exit_code);
  resp->set_stdout_tail(r.output_tail);
  resp->set_exec_ms(r.exec_ms);
  const bool ok = r.exit_code == 0;
  {
    std::lock_guard<std::mutex> lock(state_mu_);
    running_.fetch_sub(1);
    if (admission_) {
      auto status = admission_->complete(*req, *resp);
      if (!status.ok()) return status;
    }
    emit(req->task_id(), ok ? lm::TaskEvent::DONE : lm::TaskEvent::FAILED, r.exec_ms,
         admission_ ? req->attempt_id() : 0);
  }
  (ok ? done_ : failed_).fetch_add(1, std::memory_order_relaxed);
  spdlog::debug("任务 {} {} 退出码 {} 耗时 {} ms", req->task_id(), req->command(), r.exit_code,
                r.exec_ms);
  if (r.cancelled) return {grpc::StatusCode::CANCELLED, "客户端取消，已杀掉任务进程"};
  return grpc::Status::OK;
}

grpc::Status TaskService::QueryAttempt(grpc::ServerContext* ctx, const lm::AttemptQueryReq* req,
                                       lm::AttemptQueryResp* out) {
  if (!admission_) return {grpc::StatusCode::UNIMPLEMENTED, "ticket mode disabled"};
  const auto peer = lm::admission_peer(*ctx);
  if (peer.empty()) return {grpc::StatusCode::UNAUTHENTICATED, "client certificate required"};
  return admission_->query(*req, peer, peer == cfg_.manager_identity, out);
}

grpc::Status TaskService::IssueLease(grpc::ServerContext* ctx, const lm::IssueLeaseReq* req,
                                     lm::AdmissionTicket* out) {
  if (!admission_) return {grpc::StatusCode::UNIMPLEMENTED, "ticket mode disabled"};
  if (lm::admission_peer(*ctx) != cfg_.manager_identity) {
    return {grpc::StatusCode::PERMISSION_DENIED, "Manager certificate required"};
  }
  if (ctx->IsCancelled()) return {grpc::StatusCode::CANCELLED, "cancelled before lease"};
  std::lock_guard<std::mutex> lock(state_mu_);
  if (ctx->IsCancelled() || req->snapshot_fence() == 0 || req->snapshot_fence() != snapshot_fence_) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "lease request was fenced by reconciliation"};
  }
  return admission_->issue(*req, out);
}

grpc::Status TaskService::GetAdmissionSnapshot(grpc::ServerContext* ctx,
                                                const lm::AdmissionSnapshotReq* req,
                                                lm::AdmissionSnapshot* out) {
  if (!admission_) return {grpc::StatusCode::UNIMPLEMENTED, "ticket mode disabled"};
  if (lm::admission_peer(*ctx) != cfg_.manager_identity) {
    return {grpc::StatusCode::PERMISSION_DENIED, "Manager certificate required"};
  }
  if (req->challenge().size() != 24) return {grpc::StatusCode::INVALID_ARGUMENT, "invalid challenge"};
  std::lock_guard<std::mutex> lock(state_mu_);
  *out = admission_->snapshot();
  out->set_covered_event_seq(events_.last_enqueued_seq());
  out->set_challenge(req->challenge());
  out->set_snapshot_fence(++snapshot_fence_);
  return grpc::Status::OK;
}

void TaskService::decorate(lm::Sample& sample) const {
  if (!admission_) return;
  std::lock_guard<std::mutex> lock(state_mu_);
  const auto snapshot = admission_->snapshot();
  uint32_t occupied = 0;
  for (const auto& m : snapshot.members()) {
    if (m.state() != lm::AdmissionSnapshot::Member::RESERVED) ++occupied;
  }
  sample.set_worker_incarnation(cfg_.incarnation);
  sample.set_running_slots(occupied);
  sample.set_contiguous_event_seq(events_.contiguous_event_seq());
}

grpc::Status TaskService::Probe(grpc::ServerContext* ctx, const lm::ProbeReq* req,
                                lm::ProbeResp* resp) {
  if (admission_ && lm::admission_peer(*ctx) != cfg_.manager_identity) {
    return {grpc::StatusCode::PERMISSION_DENIED, "Manager certificate required"};
  }
  resp->set_seq(req->seq());
  return grpc::Status::OK;
}

grpc::Status TaskService::Rescue(grpc::ServerContext* ctx,
                                 grpc::ServerReaderWriter<lm::RescueResp, lm::RescueReq>* stream) {
  if (admission_ && lm::admission_peer(*ctx) != cfg_.manager_identity) {
    return {grpc::StatusCode::PERMISSION_DENIED, "Manager certificate required"};
  }
  if (sampler_ == nullptr) return {grpc::StatusCode::UNIMPLEMENTED, "本 Worker 未启用急救"};
  std::unique_lock<std::mutex> lk(rescue_mu_, std::try_to_lock);
  if (!lk.owns_lock()) return {grpc::StatusCode::ABORTED, "已有一条急救流"};
  rescue_active_.store(true);
  rescues_.fetch_add(1, std::memory_order_relaxed);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(cfg_.rescue_max_s);
  uint64_t n = 0;
  grpc::Status result = grpc::Status::OK;
  lm::RescueReq req;
  while (stream->Read(&req)) {
    if (n == 0) sampler_->begin();  // 第一条请求到达时切到 1 ms 刷新
    ++n;
    if (std::chrono::steady_clock::now() >= deadline) {
      result = {grpc::StatusCode::DEADLINE_EXCEEDED,
                "急救超过 " + std::to_string(cfg_.rescue_max_s) + " 秒上限"};
      break;
    }
    lm::RescueResp resp;
    resp.set_seq(req.seq());
    resp.set_send_ts_us(req.send_ts_us());
    *resp.mutable_sample() = sampler_->sample();
    if (!stream->Write(resp)) break;
    if (ctx->IsCancelled()) break;
  }
  if (sampler_->active()) sampler_->end();
  rescue_active_.store(false);
  spdlog::info("急救流结束：收到 {} 条请求（{}）", n, result.ok() ? "正常" : result.error_message());
  return result;
}

bool clear_ambient_caps(std::string* err) {
#ifdef __linux__
  if (::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
    if (err != nullptr) *err = std::strerror(errno);
    return false;
  }
#else
  (void)err;
#endif
  return true;
}

}  // namespace lm::worker
