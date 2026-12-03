#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace gtrader::runtime::detail {

// The caller checks the full frame length before reading or writing fields.
template<std::unsigned_integral UInt>
void put_be(std::span<std::uint8_t>& output,UInt value) noexcept {
  for (std::size_t i=sizeof(UInt);i>0;--i) {
    output[i-1]=static_cast<std::uint8_t>(value);
    value=static_cast<UInt>(value>>8);
  }
  output=output.subspan(sizeof(UInt));
}

template<std::unsigned_integral UInt>
UInt take_be(std::span<const std::uint8_t>& input) noexcept {
  UInt value{};
  for (const auto byte : input.first(sizeof(UInt)))
    value=static_cast<UInt>((value<<8)|byte);
  input=input.subspan(sizeof(UInt));
  return value;
}

} // namespace gtrader::runtime::detail
