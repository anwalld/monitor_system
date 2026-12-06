#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <thread>

#include "admission_controller.h"

namespace {
using namespace lm;
using worker::AdmissionController;
using Code = grpc::StatusCode;

class Admission : public testing::Test {
 protected:
  char path[256]{};
  const std::string hash = std::string(32, 'h');
  const AdmissionController::Clock::time_point now{};

  void SetUp() override {
    const char* tmp = std::getenv("TMPDIR");
    ASSERT_LT(std::snprintf(path, sizeof(path), "%s/lm-ledger-XXXXXX", tmp ? tmp : "/tmp"),
              static_cast<int>(sizeof(path)));
    const int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    ::close(fd);
  }
  void TearDown() override { ::unlink(path); }

  TaskReq reserve(AdmissionController& a, std::string job, uint64_t incarnation = 1,
                  uint64_t attempt = 1) {
    IssueLeaseReq issue;
    issue.set_task_id(job);
    issue.set_job_id(job);
    issue.set_attempt_id(attempt);
    issue.set_task_fingerprint(hash);
    issue.set_submitter_identity("client");
    issue.set_worker_incarnation(incarnation);
    TaskReq task;
    task.set_task_id(job);
    task.set_job_id(job);
    task.set_attempt_id(attempt);
    EXPECT_TRUE(a.issue(issue, task.mutable_ticket(), now).ok());
    return task;
  }
};

TEST_F(Admission, LostTerminalReplyDoesNotRerunAfterRestart) {
  TaskReq task;
  {
    AdmissionController a("node", 1, 1, path);
    task = reserve(a, "a");
    AttemptQueryResp state;
    bool start;
    ASSERT_TRUE(a.accept(task, "client", hash, &state, &start, now).ok());
    ASSERT_TRUE(start);
    TaskResult result;
    result.set_task_id("a");
    result.set_stdout_tail("first execution");
    ASSERT_TRUE(a.complete(task, result).ok());
  }
  AdmissionController a("node", 2, 1, path);
  AttemptQueryResp state;
  bool start;
  ASSERT_TRUE(a.accept(task, "client", hash, &state, &start, now).ok());
  EXPECT_FALSE(start);
  EXPECT_EQ(state.result().stdout_tail(), "first execution");
  EXPECT_EQ(a.accept(task, "other", hash, &state, &start, now).error_code(), Code::PERMISSION_DENIED);
  EXPECT_EQ(a.accept(task, "client", std::string(32, 'z'), &state, &start, now).error_code(), Code::ALREADY_EXISTS);
}

TEST_F(Admission, AcceptedButNotStartedIsFrozenAndConsumesCapacity) {
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    AdmissionController a("node", 1, 1, path);
    const auto task = reserve(a, "a");
    AttemptQueryResp state;
    bool start = false;
    // Model process loss after durable ACCEPT but before spawn or teardown.
    ::_exit(a.accept(task, "client", hash, &state, &start, now).ok() && start ? 0 : 1);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  AdmissionController a("node", 2, 1, path);
  AttemptQueryReq query;
  query.set_job_id("a");
  query.set_attempt_id(1);
  AttemptQueryResp state;
  ASSERT_TRUE(a.query(query, "client", false, &state).ok());
  EXPECT_EQ(state.state(), AttemptQueryResp::FROZEN);
  auto task = reserve(a, "b", 2);
  bool start;
  EXPECT_EQ(a.accept(task, "client", hash, &state, &start, now).error_code(), Code::RESOURCE_EXHAUSTED);
  EXPECT_FALSE(start);
}

TEST_F(Admission, ExpiryAndSimultaneousReplay) {
  AdmissionController a("node", 1, 1, path);
  auto task = reserve(a, "a");
  AttemptQueryResp expired;
  bool start = true;
  EXPECT_EQ(a.accept(task, "client", hash, &expired, &start, now + std::chrono::seconds(5)).error_code(),
            Code::FAILED_PRECONDITION);
  EXPECT_FALSE(start);
  unsigned starts[2]{};
  auto attempt = [&](unsigned i) {
    AttemptQueryResp state;
    bool accepted = false;
    EXPECT_TRUE(a.accept(task, "client", hash, &state, &accepted, now).ok());
    starts[i] = accepted;
  };
  std::thread t(attempt, 0);
  attempt(1);
  t.join();
  EXPECT_EQ(starts[0] + starts[1], 1u);
}

TEST_F(Admission, DifferentAttemptsCompeteForLastSlot) {
  AdmissionController a("node", 1, 2, path);
  const auto first = reserve(a, "first");
  AttemptQueryResp state;
  bool start = false;
  ASSERT_TRUE(a.accept(first, "client", hash, &state, &start, now).ok());
  ASSERT_TRUE(start);
  const auto b = reserve(a, "job", 1, 1);
  const auto c = reserve(a, "job", 1, 2);
  Code codes[2]{};
  bool starts[2]{};
  auto submit = [&](const TaskReq& task, unsigned i) {
    AttemptQueryResp reply;
    codes[i] = a.accept(task, "client", hash, &reply, &starts[i], now).error_code();
  };
  std::thread t([&] { submit(b, 0); });
  submit(c, 1);
  t.join();
  ASSERT_NE(starts[0], starts[1]);
  EXPECT_EQ(codes[starts[0] ? 0 : 1], Code::OK);
  EXPECT_EQ(codes[starts[0] ? 1 : 0], Code::RESOURCE_EXHAUSTED);
  AttemptQueryReq query;
  query.set_job_id("job");
  query.set_attempt_id(starts[0] ? c.attempt_id() : b.attempt_id());
  ASSERT_TRUE(a.query(query, "client", false, &state).ok());
  EXPECT_EQ(state.state(), AttemptQueryResp::UNKNOWN);
}

TEST_F(Admission, DamagedLedgerFailsClosed) {
  const int fd = ::open(path, O_WRONLY);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(::write(fd, "bad", 3), 3);
  ::close(fd);
  EXPECT_THROW((AdmissionController("node", 1, 1, path)), std::runtime_error);
}
}  // namespace
