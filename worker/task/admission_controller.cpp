#include "admission_controller.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <stdexcept>
#include <string_view>

namespace lm::worker {
namespace {
using Code = grpc::StatusCode;
constexpr uint32_t kMaxRecord = 8 * 1024 * 1024;

bool transfer(int fd, char* data, size_t size, bool write) {
  while (size != 0) {
    const auto n = write ? ::write(fd, data, size) : ::read(fd, data, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data += n;
    size -= n;
  }
  return true;
}

uint32_t checksum(std::string_view bytes) {
  uint32_t sum = 2166136261u;
  for (unsigned char byte : bytes) sum = (sum ^ byte) * 16777619u;
  return sum;
}

bool key_valid(const std::string& job, uint64_t attempt) {
  return !job.empty() && job.size() <= 128 && attempt != 0;
}

bool same_lease(const IssueLeaseReq& a, const IssueLeaseReq& b) {
  return a.task_id() == b.task_id() && a.task_fingerprint() == b.task_fingerprint() &&
         a.submitter_identity() == b.submitter_identity();
}
}  // namespace

AdmissionController::AdmissionController(std::string node, uint64_t incarnation, unsigned limit,
                                         const std::string& ledger_path)
    : node_(std::move(node)), incarnation_(incarnation), limit_(limit) {
  if (node_.empty() || incarnation_ == 0 || limit_ == 0) {
    throw std::invalid_argument("invalid admission identity or capacity");
  }
  fd_ = ::open(ledger_path.c_str(), O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd_ < 0) throw std::runtime_error("cannot open pre-created admission ledger");
  try {
    struct stat st {};
    if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 077) != 0 ||
        st.st_uid != ::geteuid() || ::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      throw std::runtime_error("admission ledger is not private or already in use");
    }
    restore();
  } catch (...) {
    ::close(fd_);
    throw;
  }
}

AdmissionController::~AdmissionController() { ::close(fd_); }

bool AdmissionController::append(const Key& key, const Attempt& value) {
  AdmissionLedgerRecord r;
  r.set_job_id(key.first);
  r.set_attempt_id(key.second);
  r.set_task_id(value.task_id);
  r.set_identity(value.identity);
  r.set_fingerprint(value.fingerprint);
  *r.mutable_state() = value.state;
  auto bytes = r.SerializeAsString();
  if (bytes.empty() || bytes.size() > kMaxRecord) return false;
  uint32_t header[] = {static_cast<uint32_t>(bytes.size()), checksum(bytes)};
  if (!transfer(fd_, reinterpret_cast<char*>(header), sizeof(header), true) ||
      !transfer(fd_, bytes.data(), bytes.size(), true)) return false;
  int rc;
  do { rc = ::fsync(fd_); } while (rc != 0 && errno == EINTR);
  return rc == 0;
}

void AdmissionController::restore() {
  for (;;) {
    uint32_t header[2];
    auto* ptr = reinterpret_cast<char*>(header);
    ssize_t n;
    do { n = ::read(fd_, ptr, 1); } while (n < 0 && errno == EINTR);
    if (n == 0) break;
    if (n != 1 || !transfer(fd_, ptr + 1, sizeof(header) - 1, false) ||
        header[0] == 0 || header[0] > kMaxRecord) throw std::runtime_error("corrupt ledger header");
    std::string bytes(header[0], '\0');
    AdmissionLedgerRecord r;
    if (!transfer(fd_, bytes.data(), bytes.size(), false) || checksum(bytes) != header[1] ||
        !r.ParseFromString(bytes) || !key_valid(r.job_id(), r.attempt_id()) ||
        r.task_id().empty() || r.identity().empty() || r.fingerprint().size() != 32) {
      throw std::runtime_error("corrupt ledger record");
    }
    const Key key{r.job_id(), r.attempt_id()};
    auto it = attempts_.find(key);
    if (r.state().state() == AttemptQueryResp::RUNNING && it == attempts_.end()) {
      auto& value = attempts_[key];
      value = {r.identity(), r.fingerprint(), r.task_id(), r.state()};
      value.state.set_state(AttemptQueryResp::FROZEN);
      active_attempts_[key] = AdmissionSnapshot::Member::FROZEN;
      ++occupied_;
    } else if (it != attempts_.end() && it->second.state.state() == AttemptQueryResp::FROZEN &&
               (r.state().state() == AttemptQueryResp::SUCCEEDED ||
                r.state().state() == AttemptQueryResp::FAILED) && r.state().has_result() &&
               r.state().result().task_id() == r.task_id() && it->second.task_id == r.task_id() &&
               it->second.identity == r.identity() && it->second.fingerprint == r.fingerprint()) {
      it->second.state = r.state();
      active_attempts_.erase(key);
      --occupied_;
    } else {
      throw std::runtime_error("invalid ledger transition");
    }
  }
}

void AdmissionController::prune(std::map<Key, Lease>& leases, Clock::time_point now) {
  for (auto it = leases.begin(); it != leases.end();) {
    if (now >= it->second.deadline) it = leases.erase(it);
    else ++it;
  }
}

grpc::Status AdmissionController::issue(const IssueLeaseReq& req, AdmissionTicket* out,
                                       Clock::time_point now) {
  if (!key_valid(req.job_id(), req.attempt_id()) || req.task_id().empty() ||
      req.task_id().size() > 128 || req.task_fingerprint().size() != 32 ||
      req.submitter_identity().empty()) return {Code::INVALID_ARGUMENT, "invalid lease request"};
  if (req.worker_incarnation() != incarnation_) return {Code::FAILED_PRECONDITION, "stale Worker"};
  std::lock_guard<std::mutex> lock(mu_);
  if (!healthy_) return {Code::UNAVAILABLE, "ledger unavailable"};
  prune(leases_, now);
  const Key key{req.job_id(), req.attempt_id()};
  if (attempts_.count(key)) return {Code::ALREADY_EXISTS, "attempt already accepted; query it"};
  auto it = leases_.find(key);
  if (it == leases_.end()) {
    if (leases_.size() >= limit_) return {Code::RESOURCE_EXHAUSTED, "lease limit"};
    std::string id(24, '\0');
    if (::getentropy(id.data(), id.size()) != 0) return {Code::UNAVAILABLE, "randomness unavailable"};
    it = leases_.emplace(key, Lease{req, std::move(id), now + std::chrono::seconds(5)}).first;
  } else if (!same_lease(it->second.request, req)) {
    return {Code::ALREADY_EXISTS, "attempt already reserved"};
  }
  out->set_ticket_id(it->second.ticket_id);
  out->set_node_id(node_);
  out->set_worker_incarnation(incarnation_);
  out->set_job_id(key.first);
  out->set_attempt_id(key.second);
  return grpc::Status::OK;
}

grpc::Status AdmissionController::accept(const TaskReq& req, const std::string& identity,
                                        const std::string& fingerprint, AttemptQueryResp* out,
                                        bool* start, Clock::time_point now) {
  *start = false;
  std::lock_guard<std::mutex> lock(mu_);
  const Key key{req.job_id(), req.attempt_id()};
  if (const auto it = attempts_.find(key); it != attempts_.end()) {
    if (it->second.identity != identity) return {Code::PERMISSION_DENIED, "wrong submitter"};
    if (it->second.fingerprint != fingerprint || it->second.task_id != req.task_id()) {
      return {Code::ALREADY_EXISTS, "attempt payload differs"};
    }
    *out = it->second.state;
    return grpc::Status::OK;
  }
  if (!healthy_) return {Code::UNAVAILABLE, "ledger unavailable"};
  const auto it = leases_.find(key);
  const auto& t = req.ticket();
  if (it == leases_.end() || now >= it->second.deadline || t.node_id() != node_ ||
      t.worker_incarnation() != incarnation_ || t.job_id() != key.first ||
      t.attempt_id() != key.second || t.ticket_id() != it->second.ticket_id) {
    return {Code::FAILED_PRECONDITION, "missing, expired or invalid lease"};
  }
  if (it->second.request.submitter_identity() != identity ||
      it->second.request.task_fingerprint() != fingerprint || it->second.request.task_id() != req.task_id()) {
    return {Code::PERMISSION_DENIED, "lease is not bound to this submitter or task"};
  }
  if (occupied_ >= limit_) return {Code::RESOURCE_EXHAUSTED, "no execution slot"};
  Attempt value{identity, fingerprint, req.task_id(), {}};
  value.state.set_state(AttemptQueryResp::RUNNING);
  if (!append(key, value)) {
    healthy_ = false;
    return {Code::UNAVAILABLE, "ACCEPT was not confirmed durable"};
  }
  attempts_.emplace(key, std::move(value));
  active_attempts_[key] = AdmissionSnapshot::Member::RUNNING;
  leases_.erase(it);
  ++occupied_;
  *start = true;
  return grpc::Status::OK;
}

grpc::Status AdmissionController::complete(const TaskReq& req, const TaskResult& result) {
  std::lock_guard<std::mutex> lock(mu_);
  const Key key{req.job_id(), req.attempt_id()};
  auto it = attempts_.find(key);
  if (it == attempts_.end() || it->second.state.state() != AttemptQueryResp::RUNNING) {
    return {Code::FAILED_PRECONDITION, "attempt is not running"};
  }
  auto terminal = it->second;
  terminal.state.set_state(result.exit_code() == 0 ? AttemptQueryResp::SUCCEEDED : AttemptQueryResp::FAILED);
  *terminal.state.mutable_result() = result;
  if (!healthy_ || !append(key, terminal)) {
    healthy_ = false;
    it->second.state.set_state(AttemptQueryResp::FROZEN);
    active_attempts_[key] = AdmissionSnapshot::Member::FROZEN;
    return {Code::UNAVAILABLE, "terminal record was not confirmed durable"};
  }
  it->second = std::move(terminal);
  active_attempts_.erase(key);
  --occupied_;
  return grpc::Status::OK;
}

grpc::Status AdmissionController::query(const AttemptQueryReq& req, const std::string& identity,
                                       bool manager, AttemptQueryResp* out) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = attempts_.find({req.job_id(), req.attempt_id()});
  if (it == attempts_.end()) return grpc::Status::OK;
  if (!manager && identity != it->second.identity) return {Code::PERMISSION_DENIED, "wrong submitter"};
  *out = it->second.state;
  return grpc::Status::OK;
}

AdmissionSnapshot AdmissionController::snapshot(Clock::time_point now) const {
  std::lock_guard<std::mutex> lock(mu_);
  AdmissionSnapshot out;
  out.set_node_id(node_);
  out.set_worker_incarnation(incarnation_);
  out.set_max_concurrent(healthy_ ? limit_ : 0);
  auto add = [&](const Key& key, AdmissionSnapshot::Member::State state) {
    auto* m = out.add_members();
    m->set_job_id(key.first);
    m->set_attempt_id(key.second);
    m->set_state(state);
  };
  for (const auto& [key, lease] : leases_) {
    if (now < lease.deadline) add(key, AdmissionSnapshot::Member::RESERVED);
  }
  for (const auto& [key, state] : active_attempts_) {
    add(key, state);
  }
  return out;
}

}  // namespace lm::worker
