#include <gtrader/runtime/message_wire_v1.hpp>

#include <algorithm>
#include <array>
#include <cstring>

namespace gtrader::runtime {
namespace {
constexpr std::array<std::uint8_t,4> kMagic{'G','T','R','M'};
constexpr std::uint16_t kWireVersion=1;
constexpr std::size_t kPrefixSize=16;
static_assert(kRuntimeMessageHeaderSizeV1==kPrefixSize+7*8+4);

template<class UInt>
void put(std::span<std::uint8_t>& output,UInt value) noexcept {
  for (std::size_t i=sizeof(UInt);i>0;--i) {
    output[i-1]=static_cast<std::uint8_t>(value);
    value=static_cast<UInt>(value>>8);
  }
  output=output.subspan(sizeof(UInt));
}

template<class UInt>
UInt take(std::span<const std::uint8_t>& input) noexcept {
  UInt value{};
  for (const auto byte:input.first(sizeof(UInt)))
    value=static_cast<UInt>((value<<8)|byte);
  input=input.subspan(sizeof(UInt));
  return value;
}
} // namespace

MessageWireSizeV1 encode_runtime_message_v1(
    const RuntimeMessageViewV1& message,std::span<std::uint8_t> output) noexcept {
  if (!message.kind || !message.envelope.valid())
    return {MessageWireStatusV1::Malformed,0};
  if (message.payload.size()>kRuntimeMessageMaxPayloadV1)
    return {MessageWireStatusV1::PayloadTooLarge,0};
  const auto size=kRuntimeMessageHeaderSizeV1+message.payload.size();
  if (output.size()<size) return {MessageWireStatusV1::OutputTooSmall,size};

  if (!message.payload.empty())
    std::memmove(output.data()+kRuntimeMessageHeaderSizeV1,
                 message.payload.data(),message.payload.size());
  std::ranges::copy(kMagic,output.begin());
  auto fields=output.subspan(kMagic.size());
  put(fields,kWireVersion);
  put(fields,std::uint16_t{0});
  put(fields,static_cast<std::uint32_t>(message.payload.size()));
  put(fields,message.kind);
  const auto& event=message.envelope;
  put(fields,event.event_id);
  put(fields,event.tenant_id);
  put(fields,event.partition_key);
  put(fields,event.producer_id);
  put(fields,event.producer_sequence);
  put(fields,event.correlation_id);
  put(fields,event.causation_id);
  put(fields,event.schema_version);
  return {MessageWireStatusV1::Ok,size};
}

MessageWireSizeV1 inspect_runtime_message_header_v1(
    std::span<const std::uint8_t> input) noexcept {
  if (input.size()<kRuntimeMessageHeaderSizeV1)
    return {MessageWireStatusV1::Incomplete,0};
  if (!std::ranges::equal(kMagic,input.first(kMagic.size())))
    return {MessageWireStatusV1::Malformed,0};
  input=input.subspan(kMagic.size());
  if (take<std::uint16_t>(input)!=kWireVersion)
    return {MessageWireStatusV1::UnsupportedVersion,0};
  if (take<std::uint16_t>(input)) return {MessageWireStatusV1::Malformed,0};
  const auto payload_size=take<std::uint32_t>(input);
  if (payload_size>kRuntimeMessageMaxPayloadV1)
    return {MessageWireStatusV1::PayloadTooLarge,0};
  if (!take<std::uint32_t>(input)) return {MessageWireStatusV1::Malformed,0};
  return {MessageWireStatusV1::Ok,kRuntimeMessageHeaderSizeV1+payload_size};
}

MessageWireDecodeV1 decode_runtime_message_v1(
    std::span<const std::uint8_t> input) noexcept {
  const auto header=inspect_runtime_message_header_v1(input);
  if (header.status!=MessageWireStatusV1::Ok) return {header.status,{}};
  if (input.size()<header.size) return {MessageWireStatusV1::Incomplete,{}};
  if (input.size()!=header.size) return {MessageWireStatusV1::Malformed,{}};

  auto fields=input.subspan(kPrefixSize-sizeof(std::uint32_t));
  const auto kind=take<std::uint32_t>(fields);
  const EventEnvelopeV1 envelope{
      take<std::uint64_t>(fields),take<std::uint64_t>(fields),
      take<std::uint64_t>(fields),take<std::uint64_t>(fields),
      take<std::uint64_t>(fields),take<std::uint64_t>(fields),
      take<std::uint64_t>(fields),take<std::uint32_t>(fields)};
  if (!envelope.valid()) return {MessageWireStatusV1::Malformed,{}};
  return {MessageWireStatusV1::Ok,{envelope,kind,fields}};
}

} // namespace gtrader::runtime
