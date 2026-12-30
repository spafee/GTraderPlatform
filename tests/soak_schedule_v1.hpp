#pragma once
#include <charconv>
#include <chrono>
#include <stdexcept>
#include <string_view>

namespace gtrader::test {
// Only the offline 24-hour owner may opt into a longer pre-arrival polling
// window. Cap it at 50 ms per ~450 ms interval, leaving the feed unchanged.
inline std::chrono::milliseconds owner_lead(bool soak, const char* value) {
  using namespace std::chrono_literals;
  if (!soak || !value) return 1ms;
  const std::string_view text(value);
  unsigned ms=0;
  const auto end=text.data()+text.size();
  const auto parsed=std::from_chars(text.data(),end,ms);
  if (parsed.ec!=std::errc{} || parsed.ptr!=end || ms<1 || ms>50)
    throw std::invalid_argument("GTRADER_SOAK_OWNER_LEAD_MS must be 1..50");
  return std::chrono::milliseconds(ms);
}
}
