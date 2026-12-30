#pragma once
#include <gtrader/execution_projection/tap_trader_mode_v1.hpp>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace gtrader::execution_projection::counter {

// One authenticated trader per store. Only load/save run on the settings
// worker. Routes share the stable, read-only choice and never touch storage.
class TapTraderPreferencesV1 final {
  using Mode=TapTraderModeV1::Mode;
  const std::filesystem::path root_;
  const U tenant_;
  const std::shared_ptr<TapTraderModeV1> choice_;
  mutable std::mutex mutex_;
  std::string error_;
  std::optional<U> revision_;
  bool access(std::optional<Mode> requested);
public:
  TapTraderPreferencesV1(std::filesystem::path root,U tenant,Id trader);
  bool load() { return access({}); }
  bool save(Mode mode) { return access(mode); }
  std::shared_ptr<const TapTraderModeV1> choice() const { return choice_; }
  std::string error() const;
};

}
