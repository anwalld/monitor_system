#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "task_runner.h"

namespace {
using lm::worker::RunSpec;
using lm::worker::run_task;
const char* executable;

RunSpec probe(int check_fd) {
  RunSpec spec;
  spec.command = executable;
  spec.args = {"--probe-fd", std::to_string(check_fd)};
  spec.env = {"PATH=/usr/bin:/bin"};  // 子进程启用 TSan 时可定位系统符号化工具。
  spec.timeout_ms = 5000;
  return spec;
}

TEST(FdIsolation, ForeignDescriptorsStayClosedDuringConcurrentSpawns) {
  const int raw = ::open("/dev/null", O_RDONLY);
  ASSERT_GE(raw, 0);
  const int foreign_fd = ::fcntl(raw, F_DUPFD, 100);
  ::close(raw);
  ASSERT_GE(foreign_fd, 100);
  std::atomic<bool> stop{false};
  std::atomic<unsigned> opens{0};
  std::thread unrelated([&] {
    while (!stop.load()) {
      const int fd = ::open("/dev/null", O_RDONLY);
      if (fd >= 0) {
        ++opens;
        ::close(fd);
      }
    }
  });
  auto repeat = [&] {
    for (int i = 0; i < 25; ++i) {
      const auto r = run_task(probe(foreign_fd));
      EXPECT_EQ(r.exit_code, 0) << r.output_tail;
      EXPECT_EQ(r.output_tail, "stdout\nstderr\n");
    }
  };
  std::thread another(repeat);
  repeat();
  another.join();
  stop = true;
  unrelated.join();
  ::close(foreign_fd);
  EXPECT_GT(opens.load(), 0u);
}

TEST(FdIsolation, RedirectsWhenParentStandardDescriptorsWereClosed) {
  auto spec = probe(100);
  spec.args = {"--probe-closed-stdio"};
  const auto r = run_task(spec);
  EXPECT_EQ(r.exit_code, 0) << r.output_tail;
}
}  // namespace

int main(int argc, char** argv) {
  executable = argv[0];
  if (argc == 3 && std::strcmp(argv[1], "--probe-fd") == 0) {
    if (::fcntl(std::atoi(argv[2]), F_GETFD) != -1 || errno != EBADF) return 2;
    char unused;
    if (::read(STDIN_FILENO, &unused, 1) != 0) return 3;
    if (::write(STDOUT_FILENO, "stdout\n", 7) != 7) return 4;
    if (::write(STDERR_FILENO, "stderr\n", 7) != 7) return 5;
    return 0;
  }
  if (argc == 2 && std::strcmp(argv[1], "--probe-closed-stdio") == 0) {
    ::close(STDIN_FILENO);
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    const auto r = run_task(probe(100));
    return r.exit_code == 0 && r.output_tail == "stdout\nstderr\n" ? 0 : 6;
  }
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
