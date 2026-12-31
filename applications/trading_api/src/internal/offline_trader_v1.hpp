#pragma once

#include "trading_api_v1.hpp"

namespace gtrader::client::v1 {

enum class Delivery { Applied, Replay, Busy, WrongThread, Frozen };

// Only the simulator host supplies venue evidence. Give clients TraderApi&.
struct OfflineTrader : TraderApi {
  // Same-turn correlation for the simulator host only. A rejected or
  // non-insert request produces an empty result. Never a routing grant.
  struct Admission { InputOrder order{}; Id request{},slot{},token{}; };
  virtual bool DispatchWithAdmission(Admission& out) = 0;
  virtual Id RemainingOpenLots() const = 0;
  virtual Delivery Fill(Trade trade) = 0;
  virtual Delivery ConfirmCancel(Id order_ref, Id cancelled_lots) = 0;
};

// The SPI must outlive the API. Throws invalid_argument for invalid scope/limit.
std::unique_ptr<OfflineTrader> CreateOfflineTrader(
    TraderSpi& spi, Session scope, Id max_reserved_lots);

} // namespace gtrader::client::v1
