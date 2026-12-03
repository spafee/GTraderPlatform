#pragma once

#include <array>
#include <cstdint>

namespace gtrader::strategy_sim::detail {

// Hash the complete current regular file through an already opened descriptor.
// Returns false when the platform crypto backend is unavailable.
[[nodiscard]] bool quote_signal_sha256_fd_v1(
    int descriptor,std::array<std::uint8_t,32>& digest) noexcept;

} // namespace gtrader::strategy_sim::detail
