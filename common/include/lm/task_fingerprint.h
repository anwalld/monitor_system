#pragma once

#include <openssl/sha.h>
#include "task.pb.h"

namespace lm {
inline std::string task_fingerprint(const lm::TaskReq& r) {
  std::string data = "LM-TASK-1";
  auto number = [&](uint64_t n) {
    for (int shift = 56; shift >= 0; shift -= 8) data += static_cast<char>(n >> shift);
  };
  auto text = [&](const std::string& t) { number(t.size()); data += t; };
  text(r.command());
  number(r.args_size());
  for (const auto& arg : r.args()) text(arg);
  number(r.timeout_s());
  number(r.ros_domain_id());
  text(r.attempt_work_dir());
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
  return {reinterpret_cast<const char*>(digest), sizeof(digest)};
}
}  // namespace lm
