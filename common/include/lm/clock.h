#pragma once

#include <chrono>
#include <cstdint>
#include <time.h>

namespace lm {

// 跨进程契约固定为 CLOCK_MONOTONIC，而非依赖 C++ 时钟的实现纪元。
inline uint64_t mono_ns() {
  timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

// Unix 毫秒（墙上时间），用于样本时间戳与 Redis 中的时间。
inline int64_t wall_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 单调时钟毫秒，用于超时与新鲜度判断。
inline int64_t mono_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace lm
