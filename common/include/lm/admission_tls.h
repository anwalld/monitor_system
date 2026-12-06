#pragma once

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <grpcpp/grpcpp.h>
#include "lm/config.h"

namespace lm {

struct AdmissionTls {
  std::string roots, cert, key;

  static AdmissionTls load(const Config& cfg) {
    auto read = [&](const char* field) {
      const auto path = cfg.get<std::string>(field, "");
      std::ifstream in(path, std::ios::binary);
      std::string pem((std::istreambuf_iterator<char>(in)), {});
      if (pem.empty() || in.bad()) throw std::runtime_error(std::string("invalid TLS file: ") + field);
      return pem;
    };
    return {read("admission_tls.ca"), read("admission_tls.cert"), read("admission_tls.key")};
  }

  std::shared_ptr<grpc::ServerCredentials> server() const {
    grpc::SslServerCredentialsOptions opts(GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
    opts.pem_root_certs = roots;
    opts.pem_key_cert_pairs.push_back({key, cert});
    return grpc::SslServerCredentials(opts);
  }

  std::shared_ptr<grpc::ChannelCredentials> channel() const {
    grpc::SslCredentialsOptions opts;
    opts.pem_root_certs = roots;
    opts.pem_cert_chain = cert;
    opts.pem_private_key = key;
    return grpc::SslCredentials(opts);
  }
};

// Deployment uses a single SAN identity per certificate. Never accept metadata
// or a string supplied inside the request as a substitute for authenticated SAN.
inline std::string admission_peer(const grpc::ServerContext& ctx) {
  auto auth = ctx.auth_context();
  if (!auth || !auth->IsPeerAuthenticated()) return {};
  const auto transport = auth->FindPropertyValues("transport_security_type");
  if (transport.size() != 1 || transport[0] != "ssl") return {};
  const auto san = auth->FindPropertyValues("x509_subject_alternative_name");
  if (san.size() != 1) return {};
  return {san[0].data(), san[0].size()};
}

}  // namespace lm
