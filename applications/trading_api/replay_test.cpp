#include <ThostFtdcTraderReplay.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <future>
#include <string_view>
#include <thread>

#include "ctp_values.inc"

namespace {
struct Receiver final : CThostFtdcTraderSpi {
  std::promise<void> done;
  int received{};
  template<class F> static void submit(F request) {
    int result;
    while ((result = request()) == -2) std::this_thread::yield();
    assert(result == 0);
  }
#include "ctp_replay_test.inc"
};
}
int main() {
  Receiver receiver;
  auto done = receiver.done.get_future();
  auto* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  auto* replay = dynamic_cast<CThostFtdcTraderReplay*>(api);
  assert(replay);
  char address[] = "sim://replay";
  api->RegisterFront(address);
  api->RegisterSpi(&receiver);
  api->Init();
  CThostFtdcInputOrderField order{};
  CThostFtdcQryTradingAccountField funds{};
  assert(api->ReqOrderInsert(&order, 1) == -4);
  assert(api->ReqQryTradingAccount(&funds, 2) == -4);
  receiver.feed(replay);
  assert(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  assert(!api->GetTradingDay()[0]);
  api->RegisterSpi(nullptr);
  api->Release();

  auto* sim = CThostFtdcTraderApi::CreateFtdcTraderApi();
  char normal[] = "sim://offline";
  sim->RegisterFront(normal);
  sim->Init();
  CThostFtdcTradeField trade{};
  assert(dynamic_cast<CThostFtdcTraderReplay*>(sim)->ReplayRtnTrade(&trade) == -4);
  sim->Release();
}
