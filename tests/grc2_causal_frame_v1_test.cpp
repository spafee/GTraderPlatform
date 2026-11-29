#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <array>

using namespace gtrader;
namespace {
std::uint64_t field(const trading_sim::Grc2FrameV1& frame,
                    std::size_t offset) {
  std::uint64_t value{};
  for (std::size_t i=0;i<8;++i) value=(value<<8)|frame[offset+i];
  return value;
}
}

int main() {
  trading_sim::Grc2RecordV1 record{};
  record.identity={7,11,12345};
  record.sequence=1;
  record.predecessor={{8,9},1,188,0x12345678};
  record.ingress={{1,90,70,42},{10,11},2,512,0x87654321};
  record.source_authority={1,12,13,14,15,256,0xabcdef01,16,17};
  record.command.risk_command_id=2;
  record.command.oms_command_id=12;
  record.command.intent={102,1,10,300,7,99,contracts::Side::Buy,100,2,0};
  record.command.order_id=902;
  record.command.order_revision=1;
  record.command.reservation_id=802;
  record.prepared_status=trading_sim::RiskOmsStatusV1::Ready;
  record.prospective_token=2;
  const auto frame=trading_sim::encode_grc2(record);
  assert(frame && frame->size()==372);
  assert((*frame)[0]=='G' && (*frame)[1]=='R' &&
         (*frame)[2]=='C' && (*frame)[3]=='2');
  assert(field(*frame,12)==7 && field(*frame,36)==1 &&
         field(*frame,44)==8 && field(*frame,84)==1 &&
         field(*frame,156)==1 && field(*frame,228)==2 &&
         field(*frame,348)==0 && field(*frame,356)==2);
  const auto decoded=trading_sim::decode_grc2(*frame,record.identity,1);
  assert(decoded && decoded->identity==record.identity &&
         decoded->sequence==1 &&
         decoded->predecessor==record.predecessor &&
         decoded->ingress==record.ingress &&
         decoded->source_authority==record.source_authority &&
         decoded->command.risk_command_id==2 &&
         decoded->command.intent.open_quantity_lots==2 &&
         decoded->prepared_status==trading_sim::RiskOmsStatusV1::Ready &&
         decoded->prospective_token==2);
  assert(!trading_sim::decode_grc2(*frame,{7,12,12345},1));
  assert(!trading_sim::decode_grc2(*frame,record.identity,2));
  assert(!trading_sim::decode_grc2(
      std::span<const std::uint8_t>(frame->data(),frame->size()-1),
      record.identity,1));
  auto corrupt=*frame;
  corrupt[190]^=1;
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));
  corrupt=*frame;
  corrupt[8]=2; // unsupported format version
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));
  corrupt=*frame;
  corrupt.back()=0;
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));

  auto genesis=record;
  genesis.predecessor={{8,9},0,0,0};
  genesis.ingress={{1,90,70,42},{10,11},0,0,0};
  const auto genesis_frame=trading_sim::encode_grc2(genesis);
  assert(genesis_frame &&
         trading_sim::decode_grc2(*genesis_frame,genesis.identity,1));
  auto invalid=genesis;
  invalid.ingress.byte_size=1;
  assert(!trading_sim::encode_grc2(invalid));
  invalid=record;
  invalid.ingress.sequence=0;
  assert(!trading_sim::encode_grc2(invalid));
  invalid=record;
  invalid.predecessor.byte_size=187;
  assert(!trading_sim::encode_grc2(invalid));
  invalid=record;
  invalid.ingress.file.inode=0;
  assert(!trading_sim::encode_grc2(invalid));
  invalid=record;
  invalid.source_authority.manifest_generation=0;
  assert(!trading_sim::encode_grc2(invalid));
  invalid=record;
  invalid.prospective_token=0;
  assert(!trading_sim::encode_grc2(invalid));

  const std::array rejected{
      trading_sim::RiskOmsStatusV1::Invalid,
      trading_sim::RiskOmsStatusV1::MissingLimit,
      trading_sim::RiskOmsStatusV1::MissingOrder,
      trading_sim::RiskOmsStatusV1::StaleRevision,
      trading_sim::RiskOmsStatusV1::ScopeMismatch,
      trading_sim::RiskOmsStatusV1::LimitExceeded,
      trading_sim::RiskOmsStatusV1::NoCapacity,
      trading_sim::RiskOmsStatusV1::ReservationExists,
      trading_sim::RiskOmsStatusV1::IdempotencyConflict,
      trading_sim::RiskOmsStatusV1::TokenExhausted};
  for (const auto status:rejected) {
    auto denied=record;
    denied.prepared_status=status;
    denied.prospective_token=0;
    const auto bytes=trading_sim::encode_grc2(denied);
    assert(bytes);
    const auto replay=trading_sim::decode_grc2(*bytes,record.identity,1);
    assert(replay && replay->prepared_status==status &&
           replay->prospective_token==0);
  }
  invalid=record;
  invalid.prepared_status=trading_sim::RiskOmsStatusV1::Backpressure;
  invalid.prospective_token=0;
  assert(!trading_sim::encode_grc2(invalid));
}
