#pragma once

#include <gtrader/runtime/stream_message_port_v1.hpp>

#include <cstdint>
#include <memory>
#include <sys/types.h>

namespace gtrader::runtime {

struct UnixMessageSourceV1 {
  std::uint64_t tenant_id{};
  std::uint64_t partition_key{};
  std::uint64_t producer_id{};
  std::uint32_t kind{};
  uid_t peer_uid{};
  gid_t peer_gid{};
};

// Worker-owned receive-only gate. The connected descriptor is consumed even
// on rejection. A borrowed message lasts until release or destruction.
class SourceBoundUnixReceiverV1 {
public:
  SourceBoundUnixReceiverV1(int connected_descriptor,
                            UnixMessageSourceV1 source) noexcept;
  ~SourceBoundUnixReceiverV1();
  SourceBoundUnixReceiverV1(const SourceBoundUnixReceiverV1&)=delete;
  SourceBoundUnixReceiverV1& operator=(const SourceBoundUnixReceiverV1&)=delete;

  [[nodiscard]] bool valid() const noexcept { return port_!=nullptr; }
  [[nodiscard]] StreamMessageReceiveV1 poll_receive() noexcept;
  [[nodiscard]] bool release_received() noexcept;

private:
  UnixMessageSourceV1 source_{};
  std::unique_ptr<StreamMessagePortV1> port_;
  StreamMessageStatusV1 terminal_{StreamMessageStatusV1::InvalidSocket};
};

} // namespace gtrader::runtime
