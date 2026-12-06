#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

#include "lm/clock.h"
#include "lm/edge_telemetry_shm.h"

namespace {

constexpr uint64_t kNsPerMs = 1000000;

void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

struct TempPage {
  TempPage() {
    auto pattern = (std::filesystem::temp_directory_path() / "lm-edge-bench.XXXXXX").string();
    require(mkdtemp(pattern.data()) != nullptr, "mkdtemp failed");
    dir = pattern;
    path = dir + "/telemetry";
  }
  ~TempPage() {
    unlink(path.c_str());
    rmdir(dir.c_str());
  }
  std::string dir;
  std::string path;
};

void report(const char* name, std::vector<uint64_t>& samples) {
  std::sort(samples.begin(), samples.end());
  const auto percentile = [&](size_t p) { return samples[(samples.size() * p + 99) / 100 - 1]; };
  std::printf("%-12s n=%zu p50=%llu ns p95=%llu ns p99=%llu ns\n", name, samples.size(),
              static_cast<unsigned long long>(percentile(50)),
              static_cast<unsigned long long>(percentile(95)),
              static_cast<unsigned long long>(percentile(99)));
}

template <typename Operation>
uint64_t elapsed(Operation op) {
  const auto start = lm::mono_ns();
  const bool ok = op();
  const auto end = lm::mono_ns();
  require(ok, "timed operation failed");
  require(start != 0 && end >= start, "invalid monotonic clock");
  return end - start;
}

template <typename Operation>
void measure(const char* name, size_t count, size_t batch, Operation op) {
  std::vector<uint64_t> samples(count);
  for (auto& sample : samples) {
    sample = elapsed([&] {
      for (size_t i = 0; i < batch; ++i) {
        if (!op()) return false;
      }
      return true;
    }) / batch;
  }
  report(name, samples);
}

void report_age(const lm_edge_telemetry_shm& snapshot) {
  const auto now = lm::mono_ns();
  require(now != 0, "invalid monotonic clock");
  const auto age = [&](const char* name, bool valid, uint64_t stamp) {
    if (!valid || stamp == 0 || stamp > now) {
      std::printf("age %-7s unavailable\n", name);
      return;
    }
    std::printf("age %-7s %.3f ms\n", name, static_cast<double>(now - stamp) / kNsPerMs);
  };
  age("runq", snapshot.valid_mask & LM_TELEMETRY_VALID_RUNQLAT, snapshot.runq_sample_mono_ns);
  age("cpu_mem", snapshot.valid_mask & LM_TELEMETRY_VALID_CPU_MEM, snapshot.cpu_sample_mono_ns);
  for (size_t i = 0; i < LM_TELEMETRY_MAX_NICS; ++i) {
    char slot[16];
    std::snprintf(slot, sizeof(slot), "nic[%zu]", i);
    age(slot, snapshot.valid_mask & LM_TELEMETRY_VALID_NIC(i), snapshot.nics[i].sample_mono_ns);
  }
}

void run_synthetic() {
  TempPage file;
  lm::EdgeTelemetryWriter writer;
  lm::EdgeTelemetryReader reader;
  lm_edge_telemetry_shm input{};
  lm_edge_telemetry_shm snapshot{};
  require(writer.open(file.path) && writer.publish(input) && reader.refresh(file.path) &&
              reader.read(snapshot),
          "failed to initialize synthetic telemetry page");

  std::printf("synthetic single-thread benchmark (%s)\n", file.dir.c_str());
  std::puts("publish/mapped_read percentiles are of 1024-operation batch averages; "
            "other samples time one operation.");
  measure("clock_pair", 50000, 1, [] { return true; });
  measure("publish", 1024, 1024, [&] { return writer.publish(input); });
  measure("mapped_read", 1024, 1024, [&] { return reader.read(snapshot); });
  measure("path_check", 50000, 1, [&] { return reader.refresh(file.path); });

  std::vector<uint64_t> remaps(256);
  for (auto& sample : remaps) {
    const auto previous = snapshot.writer_instance_id;
    require(writer.open(file.path), "failed to replace synthetic page");
    sample = elapsed([&] { return reader.refresh(file.path); });
    require(reader.read(snapshot) && snapshot.writer_instance_id != previous,
            "reader did not observe synthetic writer replacement");
  }
  report("remap", remaps);

  const auto now = lm::mono_ns();
  require(now > 6 * kNsPerMs, "monotonic clock has insufficient history");
  input.valid_mask = LM_TELEMETRY_VALID_RUNQLAT | LM_TELEMETRY_VALID_CPU_MEM;
  input.runq_sample_mono_ns = now - kNsPerMs;
  input.cpu_sample_mono_ns = now - 2 * kNsPerMs;
  for (size_t i = 0; i < LM_TELEMETRY_MAX_NICS; ++i) {
    input.valid_mask |= LM_TELEMETRY_VALID_NIC(i);
    input.nics[i].valid_mask = LM_TELEMETRY_NIC_VALID_THROUGHPUT;
    input.nics[i].sample_mono_ns = now - (3 + i) * kNsPerMs;
  }
  require(writer.publish(input) && reader.read(snapshot) && snapshot.valid_mask == input.valid_mask &&
              snapshot.runq_sample_mono_ns == input.runq_sample_mono_ns &&
              snapshot.cpu_sample_mono_ns == input.cpu_sample_mono_ns,
          "synthetic age inputs did not survive publish/read");
  for (size_t i = 0; i < LM_TELEMETRY_MAX_NICS; ++i) {
    require(snapshot.nics[i].sample_mono_ns == input.nics[i].sample_mono_ns,
            "synthetic NIC age inputs did not survive publish/read");
  }
  std::puts("synthetic ages (injected 1-6 ms, not measured collection latency):");
  report_age(snapshot);
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 1) {
      run_synthetic();
    } else if (argc == 3 && std::strcmp(argv[1], "--read") == 0) {
      lm::EdgeTelemetryReader reader;
      lm_edge_telemetry_shm snapshot{};
      require(reader.refresh(argv[2]) && reader.read(snapshot), "failed to read telemetry page");
      std::puts("read-only live snapshot ages:");
      report_age(snapshot);
    } else {
      std::fprintf(stderr, "usage: %s [--read TELEMETRY_PATH]\n", argv[0]);
      return 2;
    }
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
