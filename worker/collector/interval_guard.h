#pragma once

// 刷新周期守卫：用独立打开文件持有 cpustat 租约，离开作用域时只释放本租约。
// 来源不是共享页时什么也不做；设置失败只记警告，不影响采集。M6 急救流程使用。

#include <chrono>
#include <cstdint>

#include "cpu_source.h"

namespace lm::worker {

class IntervalGuard {
 public:
  IntervalGuard(CpuSource* source, uint32_t interval_us);
  ~IntervalGuard();
  IntervalGuard(const IntervalGuard&) = delete;
  IntervalGuard& operator=(const IntervalGuard&) = delete;

  bool active() const { return fd_ >= 0; }
  void renew_if_due();

 private:
  int fd_ = -1;
  uint32_t interval_us_;
  std::chrono::steady_clock::time_point renew_at_;
};

}  // namespace lm::worker
