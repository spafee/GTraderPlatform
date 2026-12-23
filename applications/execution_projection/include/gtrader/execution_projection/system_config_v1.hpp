#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace gtrader::execution_projection {

// Cold path only. A missing key uses the default. Never replace an unreadable
// file or an ambiguous setting with a potentially larger allocation.
struct SystemConfigV1 {
  std::size_t daily_order_slots=default_daily_order_slots_v1;

  static std::optional<SystemConfigV1> load(const std::filesystem::path& file) {
    std::ifstream input(file);
    if (!input) return {};
    SystemConfigV1 config;
    bool seen=false;
    const auto trim=[](std::string_view s) {
      constexpr auto spaces=" \t\r";
      s.remove_prefix(std::min(s.size(),s.find_first_not_of(spaces)));
      return s.substr(0,s.find_last_not_of(spaces)+1);
    };
    std::string line;
    while (std::getline(input,line)) {
      auto setting=trim(std::string_view(line).substr(0,line.find('#')));
      if (setting.empty()) continue;
      const auto pos=setting.find('=');
      if (pos==setting.npos || seen || trim(setting.substr(0,pos))!="daily_order_slots") return {};
      const auto value=trim(setting.substr(pos+1));
      auto& slots=config.daily_order_slots;
      const auto end=value.data()+value.size();
      const auto result=std::from_chars(value.data(),end,slots);
      if (result.ec!=std::errc{} || result.ptr!=end || !slots ||
          slots>maximum_daily_order_slots_v1) return {};
      seen=true;
    }
    if (input.bad() || !input.eof()) return {};
    return config;
  }
};

} // namespace gtrader::execution_projection
