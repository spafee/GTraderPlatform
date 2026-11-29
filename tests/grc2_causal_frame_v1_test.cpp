#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <array>
#include <limits>
#include <tuple>

using namespace gtrader;
namespace {
std::uint64_t field(const trading_sim::Grc2FrameV1& frame,
                    std::size_t offset) {
  std::uint64_t value{};
  for (std::size_t i=0;i<8;++i) value=(value<<8)|frame[offset+i];
  return value;
}
std::uint32_t independent_crc(const trading_sim::Grc2FrameV1& frame) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<372;++i) {
    crc^=frame[i];
    for (int j=0;j<8;++j)
      crc=(crc>>1U)^((crc&1U)?0xedb88320U:0U);
  }
  return ~crc;
}
void replace_field(trading_sim::Grc2FrameV1& frame,std::size_t offset,
                   std::uint64_t value) {
  for (std::size_t i=0;i<8;++i)
    frame[offset+i]=static_cast<std::uint8_t>(value>>((7-i)*8));
  const auto crc=independent_crc(frame);
  for (std::size_t i=0;i<4;++i)
    frame[372+i]=static_cast<std::uint8_t>(crc>>((3-i)*8));
}
bool same_command(const trading_sim::RiskOmsCommandV1& a,
                  const trading_sim::RiskOmsCommandV1& b) {
  const auto& x=a.intent;
  const auto& y=b.intent;
  return std::tie(a.risk_command_id,a.oms_command_id,a.order_id,
                  a.order_revision,a.reservation_id)==
         std::tie(b.risk_command_id,b.oms_command_id,b.order_id,
                  b.order_revision,b.reservation_id) &&
         std::tie(x.intent_id,x.tenant_id,x.account_id,x.book_id,
                  x.venue_id,x.instrument_id,x.side,x.limit_price_ticks,
                  x.open_quantity_lots,x.risk_admission_token)==
         std::tie(y.intent_id,y.tenant_id,y.account_id,y.book_id,
                  y.venue_id,y.instrument_id,y.side,y.limit_price_ticks,
                  y.open_quantity_lots,y.risk_admission_token);
}
}

int main() {
  trading_sim::Grc2RecordV1 record{};
  record.identity={7,11,12345};
  record.sequence=1;
  record.predecessor={{8,9},1,188,0x12345678};
  record.ingress={{1,90,70,42},{10,11},2,512,0x87654321};
  record.source_authority={1,12,13,0x9abcdef0,14,15,256,
                           0xabcdef01,16,17};
  record.command.risk_command_id=2;
  record.command.oms_command_id=12;
  record.command.intent={102,1,10,300,7,99,contracts::Side::Buy,100,2,0};
  record.command.order_id=902;
  record.command.order_revision=1;
  record.command.reservation_id=802;
  record.prepared_status=trading_sim::RiskOmsStatusV1::Ready;
  record.prospective_token=2;
  const auto frame=trading_sim::encode_grc2(record);
  assert(frame && frame->size()==380);
  assert((*frame)[0]=='G' && (*frame)[1]=='R' &&
         (*frame)[2]=='C' && (*frame)[3]=='2');
  // Independently specified wire fixture: every 64-bit field, not only a
  // round trip through the same encoder/decoder. CRC came from Python zlib.
  constexpr std::array<std::uint64_t,45> golden{
      7,11,12345,1,8,9,1,188,0x12345678,
      1,90,70,42,10,11,2,512,0x87654321,
      1,12,13,0x9abcdef0,14,15,256,0xabcdef01,16,17,
      2,12,102,1,10,300,7,99,1,100,2,0,902,1,802,0,2};
  assert((*frame)[4]==0 && (*frame)[5]==0 &&
         (*frame)[6]==1 && (*frame)[7]==0x7c &&
         (*frame)[8]==0 && (*frame)[9]==1 &&
         (*frame)[10]==0 && (*frame)[11]==1);
  for (std::size_t i=0;i<golden.size();++i)
    assert(field(*frame,12+8*i)==golden[i]);
  assert(independent_crc(*frame)==0xb0315f26U);
  assert((*frame)[372]==0xb0 && (*frame)[373]==0x31 &&
         (*frame)[374]==0x5f && (*frame)[375]==0x26 &&
         (*frame)[376]=='C' && (*frame)[377]=='O' &&
         (*frame)[378]=='M' && (*frame)[379]=='T');
  const auto decoded=trading_sim::decode_grc2(*frame,record.identity,1);
  assert(decoded && decoded->identity==record.identity &&
         decoded->sequence==1 &&
         decoded->predecessor==record.predecessor &&
         decoded->ingress==record.ingress &&
         decoded->source_authority==record.source_authority &&
         same_command(decoded->command,record.command) &&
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
  corrupt=*frame;
  replace_field(corrupt,68,187); // valid CRC, noncanonical predecessor
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));
  corrupt=*frame;
  replace_field(corrupt,180,1ULL<<32); // valid CRC, invalid manifest CRC width
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));
  corrupt=*frame;
  replace_field(corrupt,156,0); // valid CRC, missing manifest generation
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));

  auto genesis=record;
  genesis.predecessor={{8,9},0,0,0};
  genesis.ingress={{1,90,70,42},{10,11},0,0,0};
  const auto genesis_frame=trading_sim::encode_grc2(genesis);
  assert(genesis_frame &&
         trading_sim::decode_grc2(*genesis_frame,genesis.identity,1));
  corrupt=*genesis_frame;
  replace_field(corrupt,140,1); // valid CRC, noncanonical genesis
  assert(!trading_sim::decode_grc2(corrupt,record.identity,1));
  assert(trading_sim::grc2_path_hash_v1("/tmp/gtrader")==
         0x6fce0f7e7309a695ULL);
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
