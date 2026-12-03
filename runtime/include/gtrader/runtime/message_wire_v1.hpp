#pragma once

#include <gtrader/runtime/event_envelope.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

namespace gtrader::runtime {

inline constexpr std::size_t kRuntimeMessageHeaderSizeV1=76;
inline constexpr std::size_t kRuntimeMessageMaxPayloadV1=64*1024;

enum class MessageWireStatusV1 : std::uint8_t {
  Ok,Incomplete,Malformed,UnsupportedVersion,PayloadTooLarge,OutputTooSmall
};

struct RuntimeMessageViewV1 {
  EventEnvelopeV1 envelope{};
  std::uint32_t kind{};
  std::span<const std::uint8_t> payload{};
};

struct MessageWireSizeV1 {
  MessageWireStatusV1 status{MessageWireStatusV1::Malformed};
  std::size_t size{};
};

struct MessageWireDecodeV1 {
  MessageWireStatusV1 status{MessageWireStatusV1::Malformed};
  RuntimeMessageViewV1 message{};
};

// On failure the output remains untouched. OutputTooSmall reports the required
// size. No allocation or I/O is performed.
[[nodiscard]] MessageWireSizeV1 encode_runtime_message_v1(
    const RuntimeMessageViewV1& message,
    std::span<std::uint8_t> output) noexcept;

// Inspect the leading header of a stream buffer. Ok returns the full length
// even when the payload has not yet arrived.
[[nodiscard]] MessageWireSizeV1 inspect_runtime_message_header_v1(
    std::span<const std::uint8_t> input) noexcept;

// Decode exactly one frame. The returned payload borrows the input buffer.
[[nodiscard]] MessageWireDecodeV1 decode_runtime_message_v1(
    std::span<const std::uint8_t> input) noexcept;

} // namespace gtrader::runtime
