#pragma once
#include <filesystem>
#include <memory>
#include <span>
#include <gtrader/execution_projection/tap_trader_mode_v1.hpp>

namespace gtrader::execution_projection::counter {

// Single-owner simulated order entry. The archive must be a new file path.
// Use the constructing thread for every call. No vendor API is created.
class TapOfflineDeskV1 final {
  struct Impl;
  std::unique_ptr<Impl> impl_;
public:
  TapOfflineDeskV1(std::shared_ptr<const TapTraderModeV1> choice,std::filesystem::path archive);
  ~TapOfflineDeskV1();
  struct InstrumentInfo {
    Text symbol;
    char mode;
    CounterPositionRiskV1::Initial opening;
  };
  static std::span<const InstrumentInfo> instruments();
  bool ready() const;
  TapTraderModeV1::Decision preview(char product,Side side,Offset intent) const;
  // Returns the emitted native position effect or zero on refusal.
  // A simulated submission remains outstanding. No executions are invented.
  char submit(char product,Side side,Offset intent);
};

}
