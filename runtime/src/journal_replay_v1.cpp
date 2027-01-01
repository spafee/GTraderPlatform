#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#if defined(__ARM_FEATURE_CRC32) && defined(__AARCH64EL__)
#include <arm_acle.h>
#elif defined(GTRADER_JOURNAL_LIBDEFLATE)
#include <libdeflate.h>
#endif

namespace gtrader::runtime {
namespace {
constexpr std::size_t kTrailerSize=8;

std::uint32_t read_u32(const std::uint8_t* bytes) noexcept {
  std::uint32_t value=0;
  for (std::size_t i=0;i<4;++i) value=(value<<8U)|bytes[i];
  return value;
}
}

void JournalCrc32V1::update(std::span<const std::uint8_t> bytes) noexcept {
  // The journal uses reflected IEEE CRC-32. Use the non-Castagnoli Arm
  // instructions only when the target guarantees CRC and little-endian words.
#if defined(__ARM_FEATURE_CRC32) && defined(__AARCH64EL__)
  while (bytes.size()>=sizeof(std::uint64_t)) {
    std::uint64_t word;
    std::memcpy(&word,bytes.data(),sizeof(word));
    running_=__crc32d(running_,word);
    bytes=bytes.subspan(sizeof(word));
  }
  if (bytes.size()>=sizeof(std::uint32_t)) {
    std::uint32_t word;
    std::memcpy(&word,bytes.data(),sizeof(word));
    running_=__crc32w(running_,word);
    bytes=bytes.subspan(sizeof(word));
  }
  for (const auto byte:bytes) running_=__crc32b(running_,byte);
#elif defined(GTRADER_JOURNAL_LIBDEFLATE)
  // libdeflate takes and returns complemented IEEE CRCs. A null pointer
  // requests initialization, whereas an empty journal update is a no-op.
  if (!bytes.empty()) running_=~libdeflate_crc32(value(),bytes.data(),bytes.size());
#else
  static constexpr auto table=[] {
    std::array<std::array<std::uint32_t,256>,8> entries{};
    for (std::uint32_t i=0;i<256;++i) {
      auto crc=i;
      for (int bit=0;bit<8;++bit)
        crc=(crc>>1U)^(0xedb88320U&(0U-(crc&1U)));
      entries[0][i]=crc;
    }
    for (std::size_t k=1;k<entries.size();++k)
      for (std::size_t i=0;i<256;++i) {
        const auto prior=entries[k-1][i];
        entries[k][i]=(prior>>8U)^entries[0][prior&0xffU];
      }
    return entries;
  }();
  // Slicing-by-8, with explicit byte order for unaligned inputs on either
  // endian. Slice k includes the contribution of k trailing zero bytes.
  while (bytes.size()>=8) {
    const auto c=running_;
    running_=table[7][(c^bytes[0])&255U]^table[6][((c>>8U)^bytes[1])&255U]^
             table[5][((c>>16U)^bytes[2])&255U]^table[4][(c>>24U)^bytes[3]]^
             table[3][bytes[4]]^table[2][bytes[5]]^table[1][bytes[6]]^table[0][bytes[7]];
    bytes=bytes.subspan(8);
  }
  for (const auto byte:bytes)
    running_=(running_>>8U)^table[0][(running_^byte)&0xffU];
#endif
}

std::uint32_t journal_crc32_v1(std::span<const std::uint8_t> bytes) noexcept {
  JournalCrc32V1 crc;
  crc.update(bytes);
  return crc.value();
}

JournalReplayFrameV1 read_journal_frame_v1(int descriptor,
    std::uint64_t offset,std::uint64_t file_size,
    const JournalReplayLayoutV1& layout) {
  using Status=JournalFrameStatusV1;
  if (!layout.validate || layout.prefix_size<8 || layout.header_size<10 ||
      layout.header_size<layout.prefix_size ||
      layout.max_frame_size<layout.header_size+kTrailerSize)
    return {Status::Corrupt};
  if (offset>file_size) return {Status::IoError};
  const auto remaining=file_size-offset;
  if (!remaining) return {Status::End};
  if (remaining<layout.prefix_size) return {Status::TornTail};

  std::array<std::uint8_t,std::numeric_limits<std::uint8_t>::max()> header;
  const auto header_read=remaining<layout.header_size ?
      layout.prefix_size : layout.header_size;
  if (!journal_read_exact_v1(descriptor,offset,header.data(),header_read))
    return {Status::IoError};
  if (!std::equal(layout.magic.begin(),layout.magic.end(),header.begin()))
    return {Status::Corrupt};
  if (remaining<layout.header_size) return {Status::TornTail};

  const auto frame_size=read_u32(header.data()+4);
  const auto version=static_cast<std::uint16_t>((header[8]<<8U)|header[9]);
  const auto validated=layout.validate(version,frame_size);
  if (validated==Status::UnsupportedVersion) return {Status::UnsupportedVersion};
  if (validated!=Status::Frame || frame_size<layout.header_size+kTrailerSize ||
      frame_size>layout.max_frame_size) return {Status::Corrupt};
  if (remaining<frame_size) return {Status::TornTail};

  std::vector<std::uint8_t> frame(frame_size);
  if (!journal_read_exact_v1(descriptor,offset,frame.data(),frame.size()))
    return {Status::IoError};
  const auto payload_size=frame.size()-kTrailerSize;
  if (!std::equal(header.begin(),header.begin()+header_read,frame.begin()) ||
      read_u32(frame.data()+payload_size+4)!=kJournalCommitMarkerV1 ||
      read_u32(frame.data()+payload_size)!=
          journal_crc32_v1(std::span{frame}.first(payload_size)))
    return {Status::Corrupt};
  return {Status::Frame,version,std::move(frame)};
}

} // namespace gtrader::runtime
