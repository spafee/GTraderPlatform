#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#include <bit>
#include <cstddef>
#include <limits>

namespace gtrader::trading_sim {
namespace {
constexpr std::uint32_t kCommit=0x434f4d54U;
constexpr std::size_t kPayloadEnd=372;

void put(Grc2FrameV1& frame,std::size_t& at,std::uint64_t value,
         unsigned width) noexcept {
  for (unsigned i=0;i<width;++i)
    frame[at++]=static_cast<std::uint8_t>(value>>((width-i-1)*8));
}
std::uint64_t get(std::span<const std::uint8_t> frame,std::size_t& at,
                  unsigned width) noexcept {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8)|frame[at++];
  return value;
}
std::uint32_t crc32(std::span<const std::uint8_t> bytes) noexcept {
  std::uint32_t value=0xffffffffU;
  for (const auto byte:bytes) {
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
bool valid(const Grc2RecordV1& record) noexcept {
  const auto& predecessor=record.predecessor;
  const auto& ingress=record.ingress;
  const auto& source=record.source_authority;
  const auto& command=record.command;
  const auto side=static_cast<std::uint8_t>(command.intent.side);
  const auto grc1_size=Grc1FrameV1{}.size();
  return record.identity.partition && record.identity.epoch &&
      record.identity.preload_fingerprint && record.sequence &&
      predecessor.file.device && predecessor.file.inode &&
      predecessor.sequence<=
          std::numeric_limits<std::uint64_t>::max()/grc1_size &&
      predecessor.byte_size==predecessor.sequence*grc1_size &&
      (predecessor.sequence || !predecessor.prefix_crc32) &&
      ingress.stream.tenant_id && ingress.stream.producer_id &&
      ingress.stream.partition_key && ingress.stream.epoch &&
      ingress.file.device && ingress.file.inode &&
      ((ingress.sequence==0 && ingress.byte_size==0 &&
        ingress.prefix_crc32==0) ||
       (ingress.sequence>0 && ingress.byte_size>0)) &&
      source.manifest_generation && source.manifest_device &&
      source.manifest_inode && source.registry_device &&
      source.registry_inode && source.registry_byte_size &&
      source.manifest_path_hash && source.registry_path_hash &&
      command.risk_command_id && command.oms_command_id &&
      command.intent.tenant_id==ingress.stream.tenant_id &&
      recordable(record.prepared_status) &&
      (record.prepared_status==RiskOmsStatusV1::Invalid ||
       side<=static_cast<std::uint8_t>(contracts::Side::Sell)) &&
      (record.prepared_status!=RiskOmsStatusV1::Ready ||
       (side && record.prospective_token)) &&
      (record.prepared_status==RiskOmsStatusV1::Ready ||
       !record.prospective_token);
}
} // namespace

std::uint64_t grc2_path_hash_v1(const std::filesystem::path& path) noexcept {
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:path.native()) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return hash;
}

std::optional<Grc2FrameV1> encode_grc2(
    const Grc2RecordV1& record) noexcept {
  if (!valid(record)) return std::nullopt;
  Grc2FrameV1 frame{};
  std::size_t at{};
  frame[at++]='G'; frame[at++]='R'; frame[at++]='C'; frame[at++]='2';
  put(frame,at,frame.size(),4);
  put(frame,at,1,2); // version
  put(frame,at,1,2); // causal command/result
  put(frame,at,record.identity.partition,8);
  put(frame,at,record.identity.epoch,8);
  put(frame,at,record.identity.preload_fingerprint,8);
  put(frame,at,record.sequence,8);
  put(frame,at,record.predecessor.file.device,8);
  put(frame,at,record.predecessor.file.inode,8);
  put(frame,at,record.predecessor.sequence,8);
  put(frame,at,record.predecessor.byte_size,8);
  put(frame,at,record.predecessor.prefix_crc32,8);
  const auto& ingress=record.ingress;
  put(frame,at,ingress.stream.tenant_id,8);
  put(frame,at,ingress.stream.producer_id,8);
  put(frame,at,ingress.stream.partition_key,8);
  put(frame,at,ingress.stream.epoch,8);
  put(frame,at,ingress.file.device,8);
  put(frame,at,ingress.file.inode,8);
  put(frame,at,ingress.sequence,8);
  put(frame,at,ingress.byte_size,8);
  put(frame,at,ingress.prefix_crc32,8);
  const auto& source=record.source_authority;
  put(frame,at,source.manifest_generation,8);
  put(frame,at,source.manifest_device,8);
  put(frame,at,source.manifest_inode,8);
  put(frame,at,source.manifest_checksum,8);
  put(frame,at,source.registry_device,8);
  put(frame,at,source.registry_inode,8);
  put(frame,at,source.registry_byte_size,8);
  put(frame,at,source.registry_prefix_crc32,8);
  put(frame,at,source.manifest_path_hash,8);
  put(frame,at,source.registry_path_hash,8);
  const auto& command=record.command;
  const auto& intent=command.intent;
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
  if (at!=kPayloadEnd) return std::nullopt;
  put(frame,at,crc32(std::span(frame.data(),kPayloadEnd)),4);
  put(frame,at,kCommit,4);
  return frame;
}

std::optional<Grc2RecordV1> decode_grc2(
    std::span<const std::uint8_t> frame,Grc2IdentityV1 expected_identity,
    std::uint64_t expected_sequence) noexcept {
  if (frame.size()!=Grc2FrameV1{}.size() || !expected_sequence ||
      frame[0]!='G' || frame[1]!='R' || frame[2]!='C' || frame[3]!='2')
    return std::nullopt;
  std::size_t at=4;
  if (get(frame,at,4)!=frame.size() || get(frame,at,2)!=1 ||
      get(frame,at,2)!=1) return std::nullopt;
  Grc2RecordV1 record;
  record.identity.partition=get(frame,at,8);
  record.identity.epoch=get(frame,at,8);
  record.identity.preload_fingerprint=get(frame,at,8);
  record.sequence=get(frame,at,8);
  if (record.identity!=expected_identity ||
      record.sequence!=expected_sequence) return std::nullopt;
  auto& predecessor=record.predecessor;
  predecessor.file.device=get(frame,at,8);
  predecessor.file.inode=get(frame,at,8);
  predecessor.sequence=get(frame,at,8);
  predecessor.byte_size=get(frame,at,8);
  const auto predecessor_crc=get(frame,at,8);
  if (predecessor_crc>std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  predecessor.prefix_crc32=static_cast<std::uint32_t>(predecessor_crc);
  auto& ingress=record.ingress;
  ingress.stream.tenant_id=get(frame,at,8);
  ingress.stream.producer_id=get(frame,at,8);
  ingress.stream.partition_key=get(frame,at,8);
  ingress.stream.epoch=get(frame,at,8);
  ingress.file.device=get(frame,at,8);
  ingress.file.inode=get(frame,at,8);
  ingress.sequence=get(frame,at,8);
  ingress.byte_size=get(frame,at,8);
  const auto ingress_crc=get(frame,at,8);
  if (ingress_crc>std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  ingress.prefix_crc32=static_cast<std::uint32_t>(ingress_crc);
  auto& source=record.source_authority;
  source.manifest_generation=get(frame,at,8);
  source.manifest_device=get(frame,at,8);
  source.manifest_inode=get(frame,at,8);
  const auto manifest_crc=get(frame,at,8);
  if (manifest_crc>std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  source.manifest_checksum=static_cast<std::uint32_t>(manifest_crc);
  source.registry_device=get(frame,at,8);
  source.registry_inode=get(frame,at,8);
  source.registry_byte_size=get(frame,at,8);
  const auto registry_crc=get(frame,at,8);
  if (registry_crc>std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  source.registry_prefix_crc32=static_cast<std::uint32_t>(registry_crc);
  source.manifest_path_hash=get(frame,at,8);
  source.registry_path_hash=get(frame,at,8);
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
  if (status>std::numeric_limits<std::uint8_t>::max())
    return std::nullopt;
  record.prepared_status=static_cast<RiskOmsStatusV1>(status);
  record.prospective_token=get(frame,at,8);
  const auto checksum=get(frame,at,4);
  const auto marker=get(frame,at,4);
  if (at!=frame.size() || checksum!=crc32(frame.first(kPayloadEnd)) ||
      marker!=kCommit || !valid(record)) return std::nullopt;
  return record;
}

} // namespace gtrader::trading_sim
