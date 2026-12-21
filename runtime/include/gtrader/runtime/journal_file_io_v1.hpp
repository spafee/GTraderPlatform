#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace gtrader::runtime {

// Blocking byte I/O for journal workers. A failed transfer may have copied
// a prefix. Journal framing, sync and recovery determine durable publication.
[[nodiscard]] bool journal_read_exact_v1(int descriptor,std::uint64_t offset,
    std::uint8_t* target,std::size_t size) noexcept;
[[nodiscard]] bool journal_write_exact_v1(int descriptor,
    const std::uint8_t* source,std::size_t size) noexcept;

enum class JournalCompareStatusV1 : std::uint8_t { Unavailable,Different,Equal };

struct JournalCompareResultV1 {
  JournalCompareStatusV1 status{JournalCompareStatusV1::Unavailable};
  // Relative first differing byte, or the length of the fully compared
  // prefix. An incomplete read contributes no bytes from its last block.
  std::size_t matched_bytes{};
  // Sum of successful comparisons excluding I/O. Zero unless requested
  // and the entire range matched.
  std::chrono::nanoseconds comparison_time{};
};

// Compare one range of an already opened file with independent expected
// bytes. Reject a marked hot path, overlapping storage or an invalid range.
// No allocation, seek or publication. The caller owns identity, stability,
// file size and durable commit checks. Empty ranges require no scratch.
[[nodiscard]] JournalCompareResultV1 journal_compare_range_v1(
    int descriptor,std::uint64_t offset,std::span<const std::uint8_t> expected,
    std::span<std::uint8_t> scratch,bool measure_comparison=false) noexcept;

} // namespace gtrader::runtime
