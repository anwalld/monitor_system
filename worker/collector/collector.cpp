#include "collector.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include <spdlog/spdlog.h>

#include "lm/clock.h"

namespace lm::worker {

lm::Sample Collector::latest() const {
  std::lock_guard<std::mutex> lk(latest_mu_);
  return latest_;
}

namespace {
constexpr int kErrorAfterFails = 10;

uint32_t scaled(double v, double scale, double limit = std::numeric_limits<uint32_t>::max()) {
  if (!std::isfinite(v) || v <= 0) return 0;
  return static_cast<uint32_t>(std::round(std::min(v * scale, limit)));
}

uint32_t ppm(double v) { return scaled(v, 1000000, 1000000); }
}  // namespace

Collector::Collector(std::string node_id, std::unique_ptr<CpuSource> cpu, MetricReaders readers,
                     SampleRing& ring, std::chrono::milliseconds interval,
                     const std::string& edge_telemetry_path)
    : node_id_(std::move(node_id)),
      cpu_(std::move(cpu)),
      readers_(std::move(readers)),
      ring_(ring),
      interval_(interval) {
  if (!edge_telemetry_path.empty()) {
    edge_writer_.emplace();
    if (!edge_writer_->open(edge_telemetry_path)) {
      spdlog::error("无法创建本机遥测共享页 {}，Worker 继续采集和上报", edge_telemetry_path);
      edge_writer_.reset();
    }
  }
}

Collector::~Collector() { stop(); }

void Collector::start() {
  if (running_.exchange(true)) return;
  thread_ = std::thread([this] { run(); });
}

void Collector::stop() {
  running_.store(false);
  if (thread_.joinable()) thread_.join();
}

void Collector::run() {
  // 按绝对时间对齐周期，避免采集耗时累积成漂移；落后超过一个周期时直接对齐到下一个整周期
  auto next = std::chrono::steady_clock::now();
  while (running_.load(std::memory_order_relaxed)) {
    collect_once();
    next += interval_;
    const auto now = std::chrono::steady_clock::now();
    if (next < now) next = now + interval_;
    // 分段睡眠，stop() 最多等待 100ms
    while (running_.load(std::memory_order_relaxed)) {
      const auto left = next - std::chrono::steady_clock::now();
      if (left <= std::chrono::milliseconds::zero()) break;
      std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
          left, std::chrono::milliseconds(100)));
    }
  }
}

float Collector::read_with_fallback(const char* name, std::optional<double> v, float& last,
                                    int& fails) {
  if (v) {
    if (fails >= kErrorAfterFails) spdlog::info("{} 读取恢复", name);
    fails = 0;
    last = static_cast<float>(*v);
    return last;
  }
  ++fails;
  if (fails == kErrorAfterFails) {
    spdlog::error("{} 连续 {} 次读取失败，沿用上次的值", name, fails);
  } else if (fails < kErrorAfterFails) {
    spdlog::warn("{} 读取失败，沿用上次的值", name);
  }
  return last;
}

std::optional<RunqStats> Collector::read_runq() {
  if (!readers_.runq) return std::nullopt;
  const RunqResult r = readers_.runq();
  switch (r.status) {
    case RunqResult::kOk:
      if (runq_fails_ >= kErrorAfterFails) spdlog::info("调度延迟读取恢复");
      runq_fails_ = 0;
      last_runq_ = r.stats;
      if (r.stats.samples > 0 && r.sample_mono_ns > edge_.runq_sample_mono_ns) {
        edge_.runq_sample_mono_ns = r.sample_mono_ns;
        edge_.runq_window_count = std::min<uint64_t>(r.stats.samples, UINT32_MAX);
        edge_.runq_p50_us = scaled(r.stats.p50_us, 1);
        edge_.runq_p99_us = scaled(r.stats.p99_us, 1);
        edge_.runq_drop_ppm = ppm(r.stats.drop_rate);
        edge_.valid_mask |= LM_TELEMETRY_VALID_RUNQLAT;
      }
      return last_runq_;
    case RunqResult::kFailed:
      ++runq_fails_;
      if (runq_fails_ == kErrorAfterFails) {
        spdlog::error("调度延迟连续 {} 次读取失败，沿用上次的值", runq_fails_);
      } else if (runq_fails_ < kErrorAfterFails) {
        spdlog::warn("调度延迟读取失败，沿用上次的值");
      }
      return last_runq_;
    case RunqResult::kBaseline:
    case RunqResult::kDisabled:
      break;
  }
  return std::nullopt;
}

void Collector::update_edge_nics(const std::vector<lm::NicStat>& nics,
                                 const std::vector<ProbePeriod>& periods) {
  for (std::size_t i = 0; i < std::min({nics.size(), periods.size(), std::size(edge_.nics)}); ++i) {
    const auto& name = nics[i].name();
    auto& nic = edge_.nics[i];
    char stored_name[sizeof(nic.ifname_words)]{};
    if (name.empty() || name.size() >= sizeof(stored_name)) {
      nic = {};
      edge_.valid_mask &= ~LM_TELEMETRY_VALID_NIC(i);
      continue;
    }
    std::memcpy(stored_name, name.data(), name.size());
    if (std::memcmp(nic.ifname_words, stored_name, sizeof(stored_name)) != 0) {
      nic = {};
      edge_.valid_mask &= ~LM_TELEMETRY_VALID_NIC(i);
    }
    const auto& p = periods[i];
    const auto count = p.ok + p.timeouts;
    if (count == 0 || p.sample_mono_ns <= 0 ||
        static_cast<uint64_t>(p.sample_mono_ns) <= nic.sample_mono_ns) continue;
    std::memcpy(nic.ifname_words, stored_name, sizeof(stored_name));
    nic.sample_mono_ns = p.sample_mono_ns;
    nic.window_count = std::min<uint64_t>(count, UINT32_MAX);
    nic.valid_mask = LM_TELEMETRY_NIC_VALID_TIMEOUT;
    nic.timeout_ppm = ppm(p.timeout_rate);
    nic.rtt_us = scaled(p.rtt_ms, 1000);
    nic.jitter_us = scaled(p.jitter_ms, 1000);
    if (p.ok != 0) nic.valid_mask |= LM_TELEMETRY_NIC_VALID_RTT;
    // TCP 和流量的沿用值不属于这个 ICMP 窗口，不能借用它的采样时间。
    edge_.valid_mask |= LM_TELEMETRY_VALID_NIC(i);
  }
}

bool Collector::collect_once() {
  const int64_t ts = lm::wall_ms();
  const int64_t mono = lm::mono_ms();

  const auto mem_value = readers_.mem_avail_ratio ? readers_.mem_avail_ratio() : std::nullopt;
  const uint64_t mem_sample_ns = edge_writer_ && mem_value ? lm::mono_ns() : 0;
  const float mem = read_with_fallback("内存", mem_value, last_mem_, mem_fails_);
  const float disk = read_with_fallback(
      "磁盘", readers_.disk_util ? readers_.disk_util(mono) : std::nullopt, last_disk_,
      disk_fails_);

  const std::optional<RunqStats> runq = read_runq();
  std::vector<lm::NicStat> nics;
  std::vector<ProbePeriod> periods;
  if (readers_.nics) nics = readers_.nics(edge_writer_ ? &periods : nullptr);
  if (edge_writer_) update_edge_nics(nics, periods);
  const auto publish_edge = [&] {
    if (edge_writer_) edge_writer_->publish(edge_);
  };

  snap_.sample_mono_ns = 0;
  if (!cpu_->read(snap_)) {
    // CPU 读不到就没有可用的忙碌度，本周期不出样本，也不破坏基线
    ++cpu_fails_;
    if (cpu_fails_ == kErrorAfterFails) {
      spdlog::error("CPU 连续 {} 次读取失败", cpu_fails_);
    } else if (cpu_fails_ < kErrorAfterFails) {
      spdlog::warn("CPU 读取失败");
    }
    publish_edge();
    return false;
  }
  cpu_fails_ = 0;
  const uint64_t cpu_sample_ns = !edge_writer_ ? 0 :
      snap_.sample_mono_ns ? snap_.sample_mono_ns : lm::mono_ns();

  lm::Sample s;
  std::vector<float> core_busy;
  float cpu_busy = 0.0F;
  switch (busy_.update(snap_, core_busy, cpu_busy)) {
    case BusyResult::kBaseline:
      edge_.valid_mask &= ~LM_TELEMETRY_VALID_CPU_MEM;
      publish_edge();
      return false;  // 首次只存基线
    case BusyResult::kNoNewData:
      // 读到与上次相同的一份 CPU 数据：沿用上次的忙碌度照常出样本，保证每秒一条
      if (!has_busy_) {
        publish_edge();
        return false;
      }
      core_busy = last_core_busy_;
      cpu_busy = last_cpu_busy_;
      break;
    case BusyResult::kUpdated:
      last_core_busy_ = core_busy;
      last_cpu_busy_ = cpu_busy;
      has_busy_ = true;
      if (mem_sample_ns != 0 && cpu_sample_ns != 0 && std::isfinite(*mem_value)) {
        const uint64_t group_stamp = std::min(mem_sample_ns, cpu_sample_ns);
        if (group_stamp > edge_.cpu_sample_mono_ns) {
          edge_.cpu_sample_mono_ns = group_stamp;
          edge_.cpu_busy_ppm = ppm(cpu_busy);
          edge_.mem_avail_ppm = ppm(*mem_value);
          edge_.valid_mask |= LM_TELEMETRY_VALID_CPU_MEM;
        }
      }
      break;
  }
  publish_edge();

  s.set_node_id(node_id_);
  s.set_seq(seq_.load(std::memory_order_relaxed) + 1);
  s.set_ts_ms(ts);
  s.set_cpu_busy(cpu_busy);
  for (float b : core_busy) s.add_core_busy(b);
  s.set_mem_avail_ratio(mem);
  s.set_disk_util(disk);
  for (auto& n : nics) *s.add_nics() = std::move(n);
  if (runq) {
    s.set_runq_p50_us(runq->p50_us);
    s.set_runq_p99_us(runq->p99_us);
    s.set_runq_drop_rate(runq->drop_rate);
  }

  if (readers_.rclcpp_p99) {
    if (auto p99 = readers_.rclcpp_p99()) s.set_rclcpp_cb_p99_us(*p99);
  }
  ring_.publish(s);
  {
    std::lock_guard<std::mutex> lk(latest_mu_);
    latest_ = s;
  }
  seq_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

}  // namespace lm::worker
