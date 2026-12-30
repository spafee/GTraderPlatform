#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <future>

namespace {
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int next = 1;
  void OnFrontConnected() override { submitAll(); }
#include "ctp_negative.inc"
};
}
int main() {
  Client client;
  auto finished = client.done.get_future();
  char front[] = "sim://offline";
  client.api->RegisterSpi(&client);
  client.api->RegisterFront(front);
  client.api->Init();
  const auto status = finished.wait_for(std::chrono::seconds(5));
  client.api->RegisterSpi(nullptr);
  client.api->Release();
  return status == std::future_status::ready ? 0 : 1;
}
