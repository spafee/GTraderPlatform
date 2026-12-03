#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace gtrader::runtime {

inline constexpr std::uint32_t kJournalCommitMarkerV1=0x434f4d54U;

class JournalCrc32V1 {
  std::uint32_t running_{0xffffffffU};
public:
  void update(std::span<const std::uint8_t> bytes) noexcept;
  [[nodiscard]] std::uint32_t value() const noexcept { return ~running_; }
};

[[nodiscard]] std::uint32_t journal_crc32_v1(
    std::span<const std::uint8_t> bytes) noexcept;

enum class JournalFrameStatusV1 : std::uint8_t {
  Frame,End,TornTail,UnsupportedVersion,Corrupt,IoError
};

struct JournalReplayLayoutV1 {
  std::array<std::uint8_t,4> magic{};
  // Bytes required before checking magic and before decoding the header.
  std::uint8_t prefix_size{};
  std::uint8_t header_size{};
  std::uint32_t max_frame_size{};
  // Validate a complete header. Return Frame, UnsupportedVersion or Corrupt.
  JournalFrameStatusV1 (*validate)(std::uint16_t,std::uint32_t) noexcept{};
};

struct JournalReplayFrameV1 {
  JournalFrameStatusV1 status{JournalFrameStatusV1::Corrupt};
  std::uint16_t version{};
  std::vector<std::uint8_t> bytes{};
};

// Reads one positional frame with a big-endian size/version and a CRC32/COMT
// trailer. The caller owns file identity, snapshot size, replay position and
// any decision to truncate a torn tail or publish replayed state.
[[nodiscard]] JournalReplayFrameV1 read_journal_frame_v1(int descriptor,
    std::uint64_t offset,std::uint64_t file_size,
    const JournalReplayLayoutV1& layout);

} // namespace gtrader::runtime
