#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>

#include <bit>
#include <cstddef>
#include <limits>

namespace gtrader::trading_sim {
namespace {
constexpr std::uint32_t kMarker=0x434f4d54U;
constexpr std::size_t kPayloadEnd=180;

void put(Grc1FrameV1& frame,std::size_t& at,std::uint64_t value,
         unsigned width) noexcept {
  for (unsigned i=0;i<width;++i)
    frame[at++]=static_cast<std::uint8_t>(value>>((width-i-1)*8));
}
std::uint64_t get(std::span<const std::uint8_t> frame,
                  std::size_t& at,unsigned width) noexcept {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8)|frame[at++];
  return value;
}
std::uint32_t crc32(std::span<const std::uint8_t> frame) noexcept {
  std::uint32_t value=0xffffffffU;
  for (const auto byte:frame) {
    value^=byte;
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return ~value;
}
bool recordable(RiskOmsStatusV1 status) noexcept {
  switch (status) {
    case RiskOmsStatusV1::Ready:
    case RiskOmsStatusV1::Invalid:
    case RiskOmsStatusV1::MissingLimit:
    case RiskOmsStatusV1::MissingOrder:
    case RiskOmsStatusV1::StaleRevision:
    case RiskOmsStatusV1::ScopeMismatch:
    case RiskOmsStatusV1::LimitExceeded:
    case RiskOmsStatusV1::NoCapacity:
    case RiskOmsStatusV1::ReservationExists:
    case RiskOmsStatusV1::IdempotencyConflict:
    case RiskOmsStatusV1::TokenExhausted:
      return true;
    default:
      return false;
  }
}
bool valid(const Grc1RecordV1& record) noexcept {
  const auto& command=record.command;
  const auto side=static_cast<std::uint8_t>(command.intent.side);
  return record.identity.partition && record.identity.epoch &&
         record.identity.preload_fingerprint && record.sequence &&
         command.risk_command_id && command.oms_command_id &&
         command.intent.tenant_id && recordable(record.prepared_status) &&
         (record.prepared_status==RiskOmsStatusV1::Invalid ||
          side<=static_cast<std::uint8_t>(contracts::Side::Sell)) &&
         (record.prepared_status!=RiskOmsStatusV1::Ready ||
          (side && record.prospective_token)) &&
         (record.prepared_status==RiskOmsStatusV1::Ready ||
          !record.prospective_token);
}
} // namespace

std::optional<Grc1FrameV1> encode_grc1(
    const Grc1RecordV1& record) noexcept {
  if (!valid(record)) return std::nullopt;
  Grc1FrameV1 frame{};
  std::size_t at{};
  frame[at++]='G'; frame[at++]='R'; frame[at++]='C'; frame[at++]='1';
  put(frame,at,frame.size(),4);
  put(frame,at,1,2); // version
  put(frame,at,1,2); // command/result record
  put(frame,at,record.identity.partition,8);
  put(frame,at,record.identity.epoch,8);
  put(frame,at,record.identity.preload_fingerprint,8);
  put(frame,at,record.sequence,8);
  const auto& command=record.command;
  const auto& intent=command.intent;
  // Fifteen fixed-width fields; never serialize native struct layout.
  put(frame,at,command.risk_command_id,8);
  put(frame,at,command.oms_command_id,8);
  put(frame,at,intent.intent_id,8);
  put(frame,at,intent.tenant_id,8);
  put(frame,at,intent.account_id,8);
  put(frame,at,intent.book_id,8);
  put(frame,at,intent.venue_id,8);
  put(frame,at,intent.instrument_id,8);
  put(frame,at,static_cast<std::uint8_t>(intent.side),8);
  put(frame,at,std::bit_cast<std::uint64_t>(intent.limit_price_ticks),8);
  put(frame,at,intent.open_quantity_lots,8);
  put(frame,at,intent.risk_admission_token,8);
  put(frame,at,command.order_id,8);
  put(frame,at,command.order_revision,8);
  put(frame,at,command.reservation_id,8);
  put(frame,at,static_cast<std::uint8_t>(record.prepared_status),8);
  put(frame,at,record.prospective_token,8);
  put(frame,at,crc32(std::span(frame.data(),kPayloadEnd)),4);
  put(frame,at,kMarker,4);
  return frame;
}

std::optional<Grc1RecordV1> decode_grc1(
    std::span<const std::uint8_t> frame,Grc1IdentityV1 expected_identity,
    std::uint64_t expected_sequence) noexcept {
  if (frame.size()!=Grc1FrameV1{}.size() || !expected_sequence ||
      frame[0]!='G' || frame[1]!='R' || frame[2]!='C' || frame[3]!='1')
    return std::nullopt;
  std::size_t at=4;
  if (get(frame,at,4)!=frame.size() || get(frame,at,2)!=1 ||
      get(frame,at,2)!=1) return std::nullopt;
  Grc1RecordV1 record;
  record.identity.partition=get(frame,at,8);
  record.identity.epoch=get(frame,at,8);
  record.identity.preload_fingerprint=get(frame,at,8);
  record.sequence=get(frame,at,8);
  if (record.identity!=expected_identity ||
      record.sequence!=expected_sequence) return std::nullopt;
  auto& command=record.command;
  auto& intent=command.intent;
  command.risk_command_id=get(frame,at,8);
  command.oms_command_id=get(frame,at,8);
  intent.intent_id=get(frame,at,8);
  intent.tenant_id=get(frame,at,8);
  intent.account_id=get(frame,at,8);
  intent.book_id=get(frame,at,8);
  intent.venue_id=get(frame,at,8);
  intent.instrument_id=get(frame,at,8);
  const auto side=get(frame,at,8);
  if (side>std::numeric_limits<std::uint8_t>::max())
    return std::nullopt;
  intent.side=static_cast<contracts::Side>(side);
  intent.limit_price_ticks=std::bit_cast<std::int64_t>(get(frame,at,8));
  intent.open_quantity_lots=get(frame,at,8);
  intent.risk_admission_token=get(frame,at,8);
  command.order_id=get(frame,at,8);
  command.order_revision=get(frame,at,8);
  command.reservation_id=get(frame,at,8);
  const auto status=get(frame,at,8);
  if (status>static_cast<std::uint8_t>(RiskOmsStatusV1::StalePrepared))
    return std::nullopt;
  record.prepared_status=static_cast<RiskOmsStatusV1>(status);
  record.prospective_token=get(frame,at,8);
  const auto checksum=get(frame,at,4);
  const auto marker=get(frame,at,4);
  if (at!=frame.size() || checksum!=crc32(frame.first(kPayloadEnd)) ||
      marker!=kMarker || !valid(record)) return std::nullopt;
  return record;
}

} // namespace gtrader::trading_sim
