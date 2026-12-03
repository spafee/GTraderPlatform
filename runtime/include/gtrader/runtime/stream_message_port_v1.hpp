#pragma once

#include <gtrader/runtime/message_wire_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace gtrader::runtime {

enum class StreamMessageStatusV1 : std::uint8_t {
  InvalidSocket, Idle, Queued, Pending, WouldBlock, Backpressure, Sent,
  Message, InvalidFrame, Truncated, Closed, IoError, Forbidden, WrongSource
};

struct StreamMessageReceiveV1 {
  StreamMessageStatusV1 status{StreamMessageStatusV1::InvalidSocket};
  RuntimeMessageViewV1 message{};
};

// A worker owns this connected stream and its two fixed slots. Adoption,
// polling and destruction belong on that worker. The descriptor is consumed
// even if adoption fails. The port sets nonblocking and close-on-exec flags.
// If the process can fork concurrently, set close-on-exec before adoption.
class StreamMessagePortV1 {
public:
  explicit StreamMessagePortV1(int connected_descriptor) noexcept;
  ~StreamMessagePortV1();
  StreamMessagePortV1(const StreamMessagePortV1&)=delete;
  StreamMessagePortV1& operator=(const StreamMessagePortV1&)=delete;

  [[nodiscard]] bool valid() const noexcept { return descriptor_>=0; }

  [[nodiscard]] StreamMessageStatusV1 queue_send(
      const RuntimeMessageViewV1& message) noexcept;
  // Sent confirms that the socket accepted every byte of the frame locally.
  [[nodiscard]] StreamMessageStatusV1 poll_send() noexcept;
  // The received payload remains borrowed until release or destruction.
  // Clean receive EOF returns Closed. Pending sends can still be flushed.
  [[nodiscard]] StreamMessageReceiveV1 poll_receive() noexcept;
  [[nodiscard]] bool release_received() noexcept;

private:
  static constexpr auto kSlotSize=kRuntimeMessageHeaderSizeV1+
                                  kRuntimeMessageMaxPayloadV1;
  StreamMessageStatusV1 terminate(StreamMessageStatusV1 status) noexcept;

  int descriptor_{-1};
  StreamMessageStatusV1 terminal_{StreamMessageStatusV1::InvalidSocket};
  std::array<std::uint8_t,kSlotSize> send_buffer_;
  std::array<std::uint8_t,kSlotSize> receive_buffer_;
  std::size_t send_size_{};
  std::size_t send_offset_{};
  std::size_t received_size_{};
  std::size_t receive_target_{kRuntimeMessageHeaderSizeV1};
  bool receive_closed_{};
  bool received_{};
  RuntimeMessageViewV1 received_message_{};
};

} // namespace gtrader::runtime
