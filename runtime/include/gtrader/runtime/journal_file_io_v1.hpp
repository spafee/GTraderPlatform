#pragma once

#include <cstddef>
#include <cstdint>

namespace gtrader::runtime {

// Blocking byte I/O for journal workers. A failed transfer may have copied
// a prefix. Journal framing, sync and recovery determine durable publication.
[[nodiscard]] bool journal_read_exact_v1(int descriptor,std::uint64_t offset,
    std::uint8_t* target,std::size_t size) noexcept;
[[nodiscard]] bool journal_write_exact_v1(int descriptor,
    const std::uint8_t* source,std::size_t size) noexcept;

} // namespace gtrader::runtime
