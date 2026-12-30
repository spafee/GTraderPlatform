#include "src/internal/offline_trader_v1.hpp"
#include <iostream>

using namespace gtrader::client::v1;

struct Client : TraderSpi {
  TraderApi* api{};
  bool ready{}, working{}, done{};

  void OnRspUserLogin(const Session*, Error error, Id) noexcept override {
    ready = error == Error::Ok &&
        api->ReqOrderInsert({42, 99, Side::Buy, 100, 3}, 2) == Submit::Queued;
  }
  void OnRspOrderInsert(const InputOrder&, Error error, Id request) noexcept override {
    std::cout << "insert request " << request << " result " << int(error) << '\n';
  }
  void OnRtnOrder(const Order& order) noexcept override {
    working = order.status == Status::Working;
    done = order.status == Status::Cancelled && order.filled == 1 && order.cancelled == 2;
    std::cout << "order " << order.input.order_ref << " filled " << order.filled
              << " cancelled " << order.cancelled << '\n';
  }
  void OnRtnTrade(const Trade& trade) noexcept override {
    std::cout << "trade " << trade.trade_id << " ticks " << trade.price_ticks << '\n';
  }
};

int main() {
  Client client;
  auto host = CreateOfflineTrader(client, {10, 7, 99, 20261229}, 10);
  TraderApi& api = *host;
  client.api = &api;
  if (api.ReqUserLogin(10, 1) != Submit::Queued) return 1;
  while (api.DispatchOne()) {}
  if (!client.ready || !client.working) return 2;
  if (host->Fill({501, 42, 1, 99}) != Delivery::Applied) return 3;
  if (api.ReqOrderAction(42, 3) != Submit::Queued || !api.DispatchOne()) return 4;
  if (host->ConfirmCancel(42, 2) != Delivery::Applied) return 5;
  return client.done ? 0 : 6;
}
