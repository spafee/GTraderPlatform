#pragma once

#include <cstdint>
#include <limits>

namespace gtrader::runtime::detail {

inline bool advance_tcp_auth_ordinal_v1(std::uint64_t& ordinal) noexcept {
  if (ordinal == std::numeric_limits<std::uint64_t>::max()) return false;
  ++ordinal;
  return true;
}

}  // namespace gtrader::runtime::detail
