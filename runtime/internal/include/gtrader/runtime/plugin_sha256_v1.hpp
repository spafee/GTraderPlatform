#pragma once

#include <array>
#include <cstdint>

namespace gtrader::runtime {

// Hash the current regular file through an already-open descriptor.
// Returns false when the platform crypto backend is unavailable.
[[nodiscard]] bool plugin_sha256_fd_v1(
    int descriptor,std::array<std::uint8_t,32>& digest) noexcept;

} // namespace gtrader::runtime
