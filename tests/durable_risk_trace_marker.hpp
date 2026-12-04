#pragma once

#include <cstdlib>
#include <string>
#include <string_view>
#include <unistd.h>

inline void trace_durable_risk_owner_window(std::string_view label,
                                             bool begin) {
  if (!std::getenv("GTRADER_TRACE_DURABLE_RISK")) return;
  const auto marker = std::string("GTRADER_RISK_") +
      (begin ? "BEGIN:" : "END:") + std::string(label) + "\n";
  const auto written = ::write(STDERR_FILENO, marker.data(), marker.size());
  if (written != static_cast<ssize_t>(marker.size())) std::abort();
}
