#pragma once

#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace gtrader::runtime {

struct EtcdGatewayConfigV1 {
  std::string endpoint;
  std::string auth_token;
  std::string ca_bundle_path;
  std::string client_cert_path;
  std::string client_key_path;
  long timeout_ms{3000};
  bool allow_insecure_loopback{};
  // A dedicated serialized offline client may reuse its own loopback connection.
  bool reuse_loopback_connection{};
};

// Strict etcd v3 gRPC-gateway codec. The callback sends one POST to the
// requested fixed path and returns its complete response body.
class EtcdGatewayTxnTransportV1 final : public QuorumTxnTransportV1 {
public:
  using Post=std::function<std::optional<std::string>(
      std::string_view,std::string_view)>;
  explicit EtcdGatewayTxnTransportV1(Post post):post_(std::move(post)) {}
  explicit EtcdGatewayTxnTransportV1(EtcdGatewayConfigV1 config);
  [[nodiscard]] std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override;
  [[nodiscard]] std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override;
private:
  Post post_;
};

} // namespace gtrader::runtime
