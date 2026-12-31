#include <ThostFtdcMdApi.h>

#include <chrono>
#include <cstring>
#include <future>

// One API batch must keep its request number, per-symbol errors and last flag.
namespace {
struct Batch final : CThostFtdcMdSpi {
  CThostFtdcMdApi* api = CThostFtdcMdApi::CreateFtdcMdApi();
  std::promise<bool> result;
  int count{}, request{};
  bool done{};
  ~Batch() {
    api->RegisterSpi(nullptr);
    api->Release();
  }
  void finish(bool ok) {
    if (!done) result.set_value(ok);
    done = true;
  }
  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField login{};
    if (api->ReqUserLogin(&login, 1)) finish(false);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* login,
                      CThostFtdcRspInfoField*, int, bool) override {
    char a[] = "TEST99", b[] = "MISSING", c[] = "TEST98";
    char* symbols[]{a, b, c};
    if (!login || api->SubscribeMarketData(symbols, 3)) finish(false);
  }
  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* row,
                          CThostFtdcRspInfoField* info, int id,
                          bool last) override {
    const char* names[]{"TEST99", "MISSING", "TEST98"};
    if (!count) request = id;
    if (!row || !info || count >= 3 || id != request ||
        std::strcmp(row->InstrumentID, names[count]) ||
        info->ErrorID != (count == 1 ? 9004 : 0) || last != (count == 2))
      return finish(false);
    if (++count == 3) finish(true);
  }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  Batch test;
  auto result = test.result.get_future();
  test.api->RegisterSpi(&test);
  test.api->RegisterFront(argv[1]);
  test.api->Init();
  return result.wait_for(std::chrono::seconds(6)) ==
                     std::future_status::ready &&
                 result.get()
             ? 0
             : 1;
}
