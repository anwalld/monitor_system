#pragma once

#include <string>
#include <sys/types.h>

#include "lm/lm_edge_telemetry_abi.h"

namespace lm {

// Operations on an initialized page with a stable lifetime and a single
// publisher, also usable when the caller owns the shared mapping.
void publish_edge_telemetry(lm_edge_telemetry_shm& page, const lm_edge_telemetry_shm& snapshot);
bool read_edge_telemetry(const lm_edge_telemetry_shm& page, lm_edge_telemetry_shm& out);

// One publisher per mapped instance. Destruction unmaps but leaves the last
// snapshot for consumers to age out; the next open replaces it by rename.
class EdgeTelemetryWriter {
 public:
  EdgeTelemetryWriter() = default;
  ~EdgeTelemetryWriter();
  EdgeTelemetryWriter(const EdgeTelemetryWriter&) = delete;
  EdgeTelemetryWriter& operator=(const EdgeTelemetryWriter&) = delete;

  // An empty path disables publishing without creating a file.
  bool open(const std::string& path);
  // Only the payload is copied; seq and immutable headers are managed here.
  bool publish(const lm_edge_telemetry_shm& snapshot);

 private:
  lm_edge_telemetry_shm* page_ = nullptr;
};

// Owns one read-only mapping. Call refresh and read from the same thread, or
// serialize refresh against read. No path lookup is performed by read.
class EdgeTelemetryReader {
 public:
  EdgeTelemetryReader() = default;
  ~EdgeTelemetryReader();
  EdgeTelemetryReader(const EdgeTelemetryReader&) = delete;
  EdgeTelemetryReader& operator=(const EdgeTelemetryReader&) = delete;

  // Opens first, then validates the opened file and checks (dev, ino).
  // Failure drops any cached mapping so a failed path probe cannot pass off
  // a retired instance as current.
  bool refresh(const std::string& path);
  // Returns false without modifying out when no consistent snapshot exists.
  bool read(lm_edge_telemetry_shm& out) const;

 private:
  void reset();

  const lm_edge_telemetry_shm* page_ = nullptr;
  dev_t device_ = 0;
  ino_t inode_ = 0;
};

}  // namespace lm
