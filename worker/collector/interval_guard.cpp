#include "interval_guard.h"

#include <cerrno>
#include <cstring>

#include <spdlog/spdlog.h>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#include "shm_cpu_source.h"

namespace lm::worker {

IntervalGuard::IntervalGuard(CpuSource* source, uint32_t interval_us) : interval_us_(interval_us) {
  auto* shm = dynamic_cast<ShmCpuSource*>(source);
  if (shm == nullptr) return;  // /proc 来源没有刷新周期可调
#if defined(__linux__)
  fd_ = ::open(shm->path().c_str(), O_RDONLY | O_CLOEXEC);
  if (fd_ >= 0) {
    if (::ioctl(fd_, CPUSTAT_SET_INTERVAL, &interval_us_) == 0) {
      renew_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(CPUSTAT_LEASE_TTL_MS / 2);
      return;
    }
    const int error = errno;
    ::close(fd_);
    fd_ = -1;
    errno = error;
  }
#else
  errno = ENOTSUP;
#endif
  spdlog::warn("设置 cpustat 刷新周期为 {}us 失败：{}", interval_us_, std::strerror(errno));
}

IntervalGuard::~IntervalGuard() {
#if defined(__linux__)
  if (fd_ >= 0) ::close(fd_);
#endif
}

void IntervalGuard::renew_if_due() {
#if defined(__linux__)
  if (fd_ < 0) return;
  const auto now = std::chrono::steady_clock::now();
  if (now < renew_at_) return;
  renew_at_ = now + std::chrono::milliseconds(CPUSTAT_LEASE_TTL_MS / 2);
  if (::ioctl(fd_, CPUSTAT_SET_INTERVAL, &interval_us_) != 0) {
    spdlog::warn("续租 cpustat 刷新周期失败：{}", std::strerror(errno));
  }
#endif
}

}  // namespace lm::worker
