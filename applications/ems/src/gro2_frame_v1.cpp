#include <gtrader/ems/gro2_frame_v1.hpp>

#include <array>
#include <bit>
#include <cstddef>

namespace gtrader::ems {
namespace {
constexpr std::uint32_t kCommit=0x434f4d54U;
constexpr std::size_t kPayloadEnd=396;
// One byte of reflected IEEE CRC-32 using the persisted GRO2 polynomial.
constexpr auto kCrc32Byte=[] {
  std::array<std::uint32_t,256> table{};
  for (std::uint32_t entry=0;entry<table.size();++entry) {
    auto value=entry;
    for (int bit=0;bit<8;++bit)
      value=(value>>1U)^(0xedb88320U&(0U-(value&1U)));
    table[entry]=value;
  }
  return table;
}();

void put(Gro2FrameV1& frame,std::size_t& at,std::uint64_t value,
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
  for (const auto byte:bytes)
    value=(value>>8U)^kCrc32Byte[(value^byte)&0xffU];
  return ~value;
}
bool valid(const Gro2RecordV1& record) noexcept {
  const auto& f=record.fields;
  if (!f[0] || record.version<1 ||
      record.version>kGro2CrossingProofVersion)
    return false;
  if (record.kind==Gro2KindV1::Unknown) {
    for (std::size_t i=1;i<f.size();++i) if (f[i]) return false;
    return true;
  }
  if (record.version==kGro2CrossingProofVersion) {
    if (record.kind!=Gro2KindV1::Ready ||
        (f[11]!=1 && f[11]!=2) ||
        std::bit_cast<std::int64_t>(f[12])<=0 ||
        f[17]>UINT32_MAX || !f[46] || f[47]) return false;
    for (std::size_t i=1;i<=16;++i)
      if (i!=11 && i!=12 && !f[i]) return false;
    for (std::size_t i=18;i<=21;++i) if (!f[i]) return false;
    for (std::size_t i=22;i<=45;++i) if (f[i]) return false;
    return true;
  }
  if (record.kind!=Gro2KindV1::Ready ||
      (record.version>=kGro2PromotedProofVersion ? !f[47] : f[47]) ||
      (record.version==1 ? f[46]!=0 : f[46]==0) ||
      (record.version>=kGro2LiveProofVersion && !f[26]) ||
      (f[11]!=1 && f[11]!=2)) return false;
  // IDs, quantities, cuts and file identities must be present. CRC values
  // are permitted to be zero, which is a valid CRC-32 output.
  constexpr std::size_t required[]{
      1,2,3,4,5,6,7,8,9,10,13,14,15,16,17,18,19,22,23,
      24,25,28,29,30,31,32,34,35,36,37,38,39,
      41,42,43,44,45};
  for (const auto index:required) if (!f[index]) return false;
  return true;
}
} // namespace

std::optional<Gro2FrameV1> encode_gro2(
    const Gro2RecordV1& record) noexcept {
  if (!valid(record)) return std::nullopt;
  Gro2FrameV1 frame{};
  std::size_t at{};
  frame[at++]='G'; frame[at++]='R'; frame[at++]='O'; frame[at++]='2';
  put(frame,at,frame.size(),4);
  put(frame,at,record.version,2);
  put(frame,at,static_cast<std::uint16_t>(record.kind),2);
  for (const auto field:record.fields) put(frame,at,field,8);
  put(frame,at,crc32(std::span(frame.data(),kPayloadEnd)),4);
  put(frame,at,kCommit,4);
  return frame;
}

std::optional<Gro2RecordV1> decode_gro2(
    std::span<const std::uint8_t> frame) noexcept {
  if (frame.size()!=Gro2FrameV1{}.size() ||
      frame[0]!='G' || frame[1]!='R' ||
      frame[2]!='O' || frame[3]!='2') return std::nullopt;
  std::size_t at=4;
  if (get(frame,at,4)!=frame.size())
    return std::nullopt;
  const auto version=get(frame,at,2);
  if (version<1 || version>kGro2CrossingProofVersion) return std::nullopt;
  const auto kind=get(frame,at,2);
  if (kind!=1 && kind!=2) return std::nullopt;
  Gro2RecordV1 record;
  record.kind=static_cast<Gro2KindV1>(kind);
  record.version=static_cast<std::uint16_t>(version);
  for (auto& field:record.fields) field=get(frame,at,8);
  const auto checksum=get(frame,at,4);
  const auto marker=get(frame,at,4);
  if (at!=frame.size() || checksum!=crc32(frame.first(kPayloadEnd)) ||
      marker!=kCommit || !valid(record)) return std::nullopt;
  return record;
}

} // namespace gtrader::ems
