#pragma once

#include <cstdint>

namespace gtrader::execution {

struct IngressStreamV1 {
  std::uint64_t tenant_id{};
  std::uint64_t producer_id{};
  std::uint64_t partition_key{};
  std::uint64_t epoch{};
};

} // namespace gtrader::execution
