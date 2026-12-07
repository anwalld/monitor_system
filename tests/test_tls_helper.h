#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <unistd.h>

#include "lm/admission_tls.h"

namespace lm::test {

class TempMtlsBundle {
 public:
  explicit TempMtlsBundle(const std::string& tag) {
    dir_ = std::filesystem::temp_directory_path() /
           ("lm_mtls_" + tag + "_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    run("openssl ecparam -name prime256v1 -genkey -noout -out '" + (dir_ / "ca.key").string() + "'");
    run("openssl req -x509 -new -key '" + (dir_ / "ca.key").string() +
        "' -sha256 -days 1 -subj '/CN=lm-test-ca' -out '" + (dir_ / "ca.crt").string() + "'");
    ca_pem_ = slurp(dir_ / "ca.crt");
  }

  ~TempMtlsBundle() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  lm::AdmissionTls issue(const std::string& san) const {
    const auto key = dir_ / (san + ".key");
    const auto csr = dir_ / (san + ".csr");
    const auto ext = dir_ / (san + ".ext");
    const auto crt = dir_ / (san + ".crt");
    {
      std::ofstream out(ext);
      out << "subjectAltName=DNS:" << san << "\n";
    }
    run("openssl ecparam -name prime256v1 -genkey -noout -out '" + key.string() + "'");
    run("openssl req -new -key '" + key.string() + "' -subj '/CN=" + san + "' -out '" +
        csr.string() + "'");
    run("openssl x509 -req -in '" + csr.string() + "' -CA '" + (dir_ / "ca.crt").string() +
        "' -CAkey '" + (dir_ / "ca.key").string() + "' -CAcreateserial -out '" + crt.string() +
        "' -days 1 -sha256 -extfile '" + ext.string() + "'");
    return {ca_pem_, slurp(crt), slurp(key)};
  }

  const std::filesystem::path& dir() const { return dir_; }

 private:
  static void run(const std::string& cmd) {
    if (std::system((cmd + " >/dev/null 2>&1").c_str()) != 0) {
      throw std::runtime_error("openssl command failed: " + cmd);
    }
  }

  static std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
  }

  std::filesystem::path dir_;
  std::string ca_pem_;
};

}  // namespace lm::test
