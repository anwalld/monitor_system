#pragma once
#include <memory>
#include <optional>
#include <string>

namespace lm::worker {
class RclcppProbe {
 public:
  RclcppProbe(const std::string& path, const std::string& symbol, const std::string& build_id);
  ~RclcppProbe();
  std::optional<float> read();
 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace lm::worker
