#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>

#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <span>

namespace gtrader::runtime {
namespace {
constexpr std::size_t kTrailerSize = 8 + 32;
constexpr char kFrameLabel[] = "GTR-FRAME-C2S-V1";

bool matches(const RuntimeMessageViewV1& message,
             const TcpAuthSourceV1& source) noexcept {
  return message.envelope.tenant_id == source.tenant_id &&
         message.envelope.partition_key == source.partition_key &&
         message.envelope.producer_id == source.producer_id &&
         message.kind == source.kind;
}

bool frame_mac(const TcpAuthSessionV1& session,
               const RuntimeMessageViewV1& original,
               std::uint64_t ordinal,
               std::span<std::uint8_t, 32> output) noexcept {
  std::array<std::uint8_t, sizeof(kFrameLabel) - 1 + 8 +
      kRuntimeMessageHeaderSizeV1 + kRuntimeMessageMaxPayloadV1> bytes{};
  std::memcpy(bytes.data(), kFrameLabel, sizeof(kFrameLabel) - 1);
  std::span<std::uint8_t> cursor{bytes};
  cursor = cursor.subspan(sizeof(kFrameLabel) - 1);
  detail::put_be(cursor, ordinal);
  const auto encoded = encode_runtime_message_v1(original, cursor);
  if (encoded.status != MessageWireStatusV1::Ok) return false;
  const auto length = sizeof(kFrameLabel) - 1 + 8 + encoded.size;
  const bool success = detail::tcp_auth_hmac_sha256_v1(
      session.session_key(), std::span{bytes}.first(length), output);
  detail::tcp_auth_clear_v1(bytes.data(), length);
  return success;
}

std::uint64_t read_be64(std::span<const std::uint8_t> bytes) noexcept {
  return detail::take_be<std::uint64_t>(bytes);
}

}  // namespace

AuthenticatedTcpSenderV1::AuthenticatedTcpSenderV1(
    std::unique_ptr<TcpAuthSessionV1> session) noexcept
    : source_(session ? session->source() : TcpAuthSourceV1{}),
      session_(std::move(session)) {
  if (session_ && session_->server_role()) session_.reset();
}

StreamMessageStatusV1 AuthenticatedTcpSenderV1::queue_send(
    const RuntimeMessageViewV1& message) noexcept {
  using Status = StreamMessageStatusV1;
  if (HotPathIoScopeV1::active()) return Status::Forbidden;
  if (!session_) return Status::Closed;
  if (queued_) return Status::Backpressure;
  if (!matches(message, source_)) return Status::WrongSource;
  if (message.payload.size() > kRuntimeMessageMaxPayloadV1 - kTrailerSize)
    return Status::InvalidFrame;
  std::array<std::uint8_t, kRuntimeMessageMaxPayloadV1> wrapped{};
  std::copy(message.payload.begin(), message.payload.end(), wrapped.begin());
  std::span<std::uint8_t> trailer{wrapped.data() + message.payload.size(),
                                  kTrailerSize};
  detail::put_be(trailer, ordinal_);
  std::array<std::uint8_t, 32> mac{};
  if (!frame_mac(*session_, message, ordinal_, mac)) return Status::InvalidFrame;
  std::copy(mac.begin(), mac.end(), trailer.begin());
  detail::tcp_auth_clear_v1(mac.data(), mac.size());
  const auto status = session_->port().queue_send(
      {message.envelope, message.kind,
       std::span{wrapped}.first(message.payload.size() + kTrailerSize)});
  if (status == Status::Queued) queued_ = true;
  return status;
}

StreamMessageStatusV1 AuthenticatedTcpSenderV1::poll_send() noexcept {
  using Status = StreamMessageStatusV1;
  if (!session_) return Status::Closed;
  const auto status = session_->port().poll_send();
  if (status == Status::Sent) {
    queued_ = false;
    if (ordinal_ == std::numeric_limits<std::uint64_t>::max()) session_.reset();
    else ++ordinal_;
  } else if (status == Status::Closed || status == Status::IoError ||
             status == Status::InvalidSocket) {
    session_.reset();
  }
  return status;
}

AuthenticatedTcpReceiverV1::AuthenticatedTcpReceiverV1(
    std::unique_ptr<TcpAuthSessionV1> session) noexcept
    : source_(session ? session->source() : TcpAuthSourceV1{}),
      session_(std::move(session)) {
  if (session_ && !session_->server_role()) session_.reset();
}

StreamMessageReceiveV1 AuthenticatedTcpReceiverV1::poll_receive() noexcept {
  using Status = StreamMessageStatusV1;
  if (HotPathIoScopeV1::active()) return {Status::Forbidden, {}};
  if (received_) return {Status::Message, received_message_};
  if (!session_) return {terminal_, {}};
  const auto wrapped = session_->port().poll_receive();
  if (wrapped.status != Status::Message) {
    if (wrapped.status == Status::Closed || wrapped.status == Status::Truncated ||
        wrapped.status == Status::InvalidFrame || wrapped.status == Status::IoError) {
      terminal_ = wrapped.status;
      session_.reset();
    }
    return wrapped;
  }
  if (!matches(wrapped.message, source_)) {
    terminal_ = Status::WrongSource;
    session_.reset();
    return {terminal_, {}};
  }
  const auto payload = wrapped.message.payload;
  if (payload.size() < kTrailerSize) {
    terminal_ = Status::InvalidFrame;
    session_.reset();
    return {terminal_, {}};
  }
  const auto original_payload = payload.first(payload.size() - kTrailerSize);
  const auto trailer = payload.last(kTrailerSize);
  const auto observed_ordinal = read_be64(trailer.first(8));
  const RuntimeMessageViewV1 original{
      wrapped.message.envelope, wrapped.message.kind, original_payload};
  std::array<std::uint8_t, 32> expected{};
  const bool valid = observed_ordinal == ordinal_ &&
      frame_mac(*session_, original, observed_ordinal, expected) &&
      detail::tcp_auth_equal_v1(expected, trailer.last(32));
  detail::tcp_auth_clear_v1(expected.data(), expected.size());
  if (!valid) {
    terminal_ = Status::InvalidFrame;
    session_.reset();
    return {terminal_, {}};
  }
  received_ = true;
  received_message_ = original;
  return {Status::Message, received_message_};
}

bool AuthenticatedTcpReceiverV1::release_received() noexcept {
  if (!received_ || !session_) return false;
  received_ = false;
  received_message_ = {};
  const bool released = session_->port().release_received();
  if (ordinal_ == std::numeric_limits<std::uint64_t>::max()) {
    session_.reset();
    terminal_ = StreamMessageStatusV1::Closed;
  } else ++ordinal_;
  return released;
}
}  // namespace gtrader::runtime
