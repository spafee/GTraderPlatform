#include <gtrader/runtime/message_wire_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <vector>

using namespace gtrader::runtime;

int main() {
  const EventEnvelopeV1 envelope{0x0102030405060708ULL,2,3,4,5,6,7,1};
  const std::array<std::uint8_t,3> payload{0,0xec,0xff};
  const RuntimeMessageViewV1 message{envelope,0x10203040,payload};
  std::array<std::uint8_t,kRuntimeMessageHeaderSizeV1+payload.size()> bytes{};
  const auto written=encode_runtime_message_v1(message,bytes);
  assert(written.status==MessageWireStatusV1::Ok && written.size==bytes.size());
  const std::array<std::uint8_t,79> golden{
      'G','T','R','M',0,1,0,0,0,0,0,3,0x10,0x20,0x30,0x40,
      1,2,3,4,5,6,7,8,0,0,0,0,0,0,0,2,0,0,0,0,0,0,0,3,
      0,0,0,0,0,0,0,4,0,0,0,0,0,0,0,5,0,0,0,0,0,0,0,6,
      0,0,0,0,0,0,0,7,0,0,0,1,0,0xec,0xff};
  assert(bytes==golden);
  const auto decoded=decode_runtime_message_v1(golden);
  assert(decoded.status==MessageWireStatusV1::Ok);
  assert(decoded.message.kind==message.kind &&
         identity_of(decoded.message.envelope)==identity_of(envelope) &&
         decoded.message.envelope.producer_sequence==5 &&
         decoded.message.envelope.correlation_id==6 &&
         decoded.message.envelope.causation_id==7 &&
         decoded.message.envelope.schema_version==1);
  assert(decoded.message.payload.data()==golden.data()+kRuntimeMessageHeaderSizeV1 &&
         std::ranges::equal(decoded.message.payload,payload));

  for (std::size_t size=0;size<golden.size();++size) {
    const auto partial=std::span(golden).first(size);
    assert(decode_runtime_message_v1(partial).status==MessageWireStatusV1::Incomplete);
  }
  const auto header=inspect_runtime_message_header_v1(
      std::span(golden).first(kRuntimeMessageHeaderSizeV1));
  assert(header.status==MessageWireStatusV1::Ok && header.size==golden.size());

  auto damaged=golden;
  damaged[0]='X';
  assert(decode_runtime_message_v1(damaged).status==MessageWireStatusV1::Malformed);
  damaged=golden;
  damaged[5]=2;
  assert(decode_runtime_message_v1(damaged).status==
         MessageWireStatusV1::UnsupportedVersion);
  damaged=golden;
  damaged[7]=1;
  assert(inspect_runtime_message_header_v1(damaged).status==MessageWireStatusV1::Malformed);
  damaged=golden;
  damaged[8]=1;
  assert(inspect_runtime_message_header_v1(damaged).status==MessageWireStatusV1::PayloadTooLarge);
  damaged=golden;
  damaged[75]=2;
  assert(decode_runtime_message_v1(damaged).status==MessageWireStatusV1::Malformed);
  damaged=golden;
  damaged[31]=0;
  assert(decode_runtime_message_v1(damaged).status==MessageWireStatusV1::Malformed);
  std::vector<std::uint8_t> trailing(golden.begin(),golden.end());
  trailing.push_back(0);
  assert(decode_runtime_message_v1(trailing).status==MessageWireStatusV1::Malformed);

  auto output=golden;
  assert(encode_runtime_message_v1({envelope,0,payload},output).status==
         MessageWireStatusV1::Malformed && output==golden);
  assert(encode_runtime_message_v1(message,std::span(output).first(78)).status==
         MessageWireStatusV1::OutputTooSmall && output==golden);
  std::vector<std::uint8_t> large(kRuntimeMessageMaxPayloadV1+1,0x7f);
  assert(encode_runtime_message_v1({envelope,1,large},output).status==
         MessageWireStatusV1::PayloadTooLarge && output==golden);
  large.pop_back();
  std::vector<std::uint8_t> frame(kRuntimeMessageHeaderSizeV1+large.size());
  assert(encode_runtime_message_v1({envelope,1,large},frame).status==MessageWireStatusV1::Ok);
  assert(std::ranges::equal(decode_runtime_message_v1(frame).message.payload,large));
  std::array<std::uint8_t,kRuntimeMessageHeaderSizeV1> empty_frame{};
  assert(encode_runtime_message_v1({envelope,1,{}},empty_frame).status==MessageWireStatusV1::Ok);
  assert(decode_runtime_message_v1(empty_frame).message.payload.empty());
}
