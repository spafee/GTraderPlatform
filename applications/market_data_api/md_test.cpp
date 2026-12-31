#include <ThostFtdcMdReplay.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Api = CThostFtdcMdApi;
using Info = CThostFtdcRspInfoField;
using Symbol = CThostFtdcSpecificInstrumentField;
using Login = CThostFtdcReqUserLoginField;
using Logout = CThostFtdcUserLogoutField;
using Query = CThostFtdcQryMulticastInstrumentField;
using Depth = CThostFtdcDepthMarketDataField;
using Inquiry = CThostFtdcForQuoteRspField;

enum Event { Connected, Disconnected, Logged, Out, QueryRow, Sub, Unsub, QuoteSub,
             QuoteUnsub, Tick, Quote, Heartbeat, Error };
struct Notice {
  Event type;
  int id, code;
  bool last;
  std::string value;
};
struct Client final : CThostFtdcMdSpi {
  Api* api = Api::CreateFtdcMdApi();
  CThostFtdcMdReplay* replay = dynamic_cast<CThostFtdcMdReplay*>(api);
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Notice> events;
  ~Client() {
    api->RegisterSpi(nullptr);
    api->Release();
  }
  void record(Event type, int id=0, int code=0, bool last=true, const char* value="") {
    std::lock_guard<std::mutex> lock(mutex);
    events.push_back({type,id,code,last,value});
    cv.notify_one();
  }
  Notice expect(Event type, int code=0, bool last=true) {
    std::unique_lock<std::mutex> lock(mutex);
    assert(cv.wait_for(lock,5s,[&]{return !events.empty();}));
    auto e = events.front();
    events.pop_front();
    assert(e.type == type && e.code == code && e.last == last);
    return e;
  }
  void OnFrontConnected() override { record(Connected); }
  void OnFrontDisconnected(int reason) override { record(Disconnected,reason); }
  void OnHeartBeatWarning(int seconds) override { record(Heartbeat,seconds); }
  void OnRspError(Info* e,int id,bool last) override { record(Error,id,e->ErrorID,last,e->ErrorMsg); }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row,Info* e,int id,bool last) override {
    assert((row != nullptr) == !e->ErrorID);
    if (row) assert(!std::strcmp(row->TradingDay,"20261229") && !std::strcmp(row->UserID,"10"));
    record(Logged,id,e->ErrorID,last);
  }
  void OnRspUserLogout(Logout* row,Info* e,int id,bool last) override {
    assert((row != nullptr) == !e->ErrorID);
    record(Out,id,e->ErrorID,last);
  }
  void OnRspQryMulticastInstrument(CThostFtdcMulticastInstrumentField* row,Info* e,
                                    int id,bool last) override {
    if (row) {
      assert(row->TopicID == 1 && row->InstrumentNo > 0);
      assert(row->VolumeMultiple == 1 && row->PriceTick == 1 && row->CodePrice > 0);
    }
    record(QueryRow,id,e->ErrorID,last,row ? row->InstrumentID : "");
  }
  void OnRspSubMarketData(Symbol* r,Info* e,int id,bool last) override {
    record(Sub,id,e->ErrorID,last,r->InstrumentID);
  }
  void OnRspUnSubMarketData(Symbol* r,Info* e,int id,bool last) override {
    record(Unsub,id,e->ErrorID,last,r->InstrumentID);
  }
  void OnRspSubForQuoteRsp(Symbol* r,Info* e,int id,bool last) override {
    record(QuoteSub,id,e->ErrorID,last,r->InstrumentID);
  }
  void OnRspUnSubForQuoteRsp(Symbol* r,Info* e,int id,bool last) override {
    record(QuoteUnsub,id,e->ErrorID,last,r->InstrumentID);
  }
  void OnRtnDepthMarketData(Depth* r) override {
    assert(r->LastPrice == 101 && r->BidPrice5 == 96 && r->AskVolume5 == 72);
    record(Tick,r->Volume,0,true,r->InstrumentID);
  }
  void OnRtnForQuoteRsp(Inquiry* r) override {
    assert(!std::strcmp(r->InstrumentID,"TEST99-C-100"));
    record(Quote,0,0,true,r->ForQuoteSysID);
  }
};
template<class T> T row(const char* symbol) {
  T result{};
  std::strcpy(result.TradingDay,"20261229");
  std::strcpy(result.ExchangeID,"SIM");
  std::strcpy(result.InstrumentID,symbol);
  return result;
}

void session() {
  Client c;
  assert(c.api && c.replay && *Api::GetApiVersion());
  Login login{};
  Logout logout{};
  Query query{};
  char a[] = "TEST99", b[] = "TEST99-C-100", unknown[] = "UNKNOWN";
  char* symbols[]{a,unknown,a,b};
  assert(c.api->Join() == -1 && !*c.api->GetTradingDay());
  assert(c.api->ReqUserLogin(&login,1) == -1);
  char name[] = "sim://replay", invalid[] = "tcp://invalid";
  c.api->RegisterNameServer(name);
  c.api->RegisterFront(invalid);
  CThostFtdcFensUserInfoField fens{};
  fens.LoginMode = THOST_FTDC_LM_Trade;
  c.api->RegisterFensUserInfo(&fens);
  c.api->RegisterSpi(&c);
  c.api->Init();
  c.api->Init();
  c.expect(Connected);
  assert(c.api->ReqUserLogin(nullptr,1) == -1);
  assert(c.api->SubscribeMarketData(nullptr,1) == -1);
  assert(c.api->SubscribeMarketData(symbols,501) == -1);
  char tooLong[sizeof(TThostFtdcInstrumentIDType)]{};
  std::memset(tooLong,'X',sizeof tooLong);
  char* bad[]{tooLong,nullptr};
  assert(c.api->SubscribeMarketData(bad,1) == -1);
  assert(c.api->SubscribeMarketData(bad+1,1) == -1);
  assert(c.api->SubscribeMarketData(symbols,1) == 0);
  c.expect(Sub,9001);
  assert(c.api->ReqQryMulticastInstrument(&query,11) == 0);
  assert(c.expect(QueryRow,9001).id == 11);
  login.Password[0] = 'x';
  assert(c.api->ReqUserLogin(&login,12) == 0);
  login.Password[0] = 0;
  assert(c.expect(Logged,9003).id == 12);
  assert(c.api->ReqUserLogin(&login,13) == 0);
  assert(c.expect(Logged).id == 13 && *c.api->GetTradingDay());
  assert(c.api->ReqUserLogin(&login,14) == 0);
  c.expect(Logged,9002);
  assert(c.api->ReqQryMulticastInstrument(&query,15) == 0);
  for (auto symbol : {"TEST99","TEST98","TEST99-C-100","TEST-SPD"}) {
    auto item = c.expect(QueryRow,0,!std::strcmp(symbol,"TEST-SPD"));
    assert(item.id == 15 && item.value == symbol);
  }
  query.TopicID = 2;
  assert(c.api->ReqQryMulticastInstrument(&query,16) == 0);
  assert(c.expect(QueryRow).value.empty());
  query.TopicID = 1;
  std::strcpy(query.InstrumentID,b);
  assert(c.api->ReqQryMulticastInstrument(&query,17) == 0);
  assert(c.expect(QueryRow).value == b);
  assert(c.api->SubscribeMarketData(symbols,4) == 0);
  a[0] = 'X';
  auto ack = c.expect(Sub,0,false);
  assert(ack.id > 0 && ack.value == "TEST99");
  assert(c.expect(Sub,9004,false).id == ack.id);
  assert(c.expect(Sub,0,false).id == ack.id);
  assert(c.expect(Sub).id == ack.id);
  a[0] = 'T';
  assert(c.api->SubscribeForQuoteRsp(symbols+3,1) == 0);
  c.expect(QuoteSub);
  auto tick = row<Depth>(a);
  tick.Volume = 71;
  tick.LastPrice = 101;
  tick.BidPrice5 = 96;
  tick.AskVolume5 = 72;
  auto inquiry = row<Inquiry>(b);
  std::strcpy(inquiry.ForQuoteSysID,"q123");
  assert(c.replay->ReplayRtnDepthMarketData(&tick) == 0);
  tick.Volume = 72;
  assert(c.replay->ReplayRtnForQuoteRsp(&inquiry) == 0);
  assert(c.expect(Tick).id == 71 && c.expect(Quote).value == "q123");
  tick.ExchangeID[0] = 'X';
  assert(c.replay->ReplayRtnDepthMarketData(&tick) == -1);
  tick.ExchangeID[0] = 'S';
  assert(c.api->UnSubscribeMarketData(symbols,1) == 0);
  assert(c.replay->ReplayRtnDepthMarketData(&tick) == 0);
  assert(c.replay->ReplayRtnForQuoteRsp(&inquiry) == 0);
  c.expect(Unsub);
  c.expect(Quote);
  assert(c.api->UnSubscribeForQuoteRsp(symbols+3,1) == 0);
  assert(c.replay->ReplayRtnForQuoteRsp(&inquiry) == 0);
  c.expect(QuoteUnsub);
  Info error{};
  error.ErrorID = 78;
  assert(c.replay->ReplayRspError(&error,29,false) == 0);
  assert(c.expect(Error,78,false).id == 29);
  assert(c.replay->ReplayHeartBeatWarning(9) == 0);
  assert(c.expect(Heartbeat).id == 9);
  assert(c.replay->ReplayFrontDisconnected(0x1001) == 0);
  assert(c.expect(Disconnected).id == 0x1001);
  c.expect(Connected);
  assert(!*c.api->GetTradingDay());
  assert(c.api->ReqUserLogin(&login,30) == 0);
  c.expect(Logged);
  std::strcpy(tick.InstrumentID,b);
  assert(c.replay->ReplayRtnDepthMarketData(&tick) == 0);
  assert(c.api->SubscribeMarketData(symbols+3,1) == 0);
  c.expect(Sub);
  assert(c.api->ReqUserLogout(&logout,31) == 0);
  c.expect(Out);
  assert(!*c.api->GetTradingDay());
  assert(c.api->ReqUserLogin(&login,32) == 0);
  c.expect(Logged);
  assert(c.replay->ReplayRtnDepthMarketData(&tick) == 0);
  assert(c.api->ReqUserLogout(&logout,33) == 0);
  assert(c.expect(Out).id == 33);
}

void rejectedFront() {
  Client c;
  char valid[] = "sim://offline", invalid[] = "tcp://invalid";
  c.api->RegisterFront(valid);
  c.api->RegisterNameServer(invalid);
  c.api->RegisterSpi(&c);
  c.api->Init();
  assert(c.api->Join() == 0);
  assert(c.expect(Disconnected).id == 0x1001);
}

// A common client calls Join immediately after Init. Block the front callback
// so Join is already waiting when the worker first goes idle. Each subsequent
// request must wake the worker even when a joiner shares the condition variable.
struct JoinClient final : CThostFtdcMdSpi {
  std::promise<void> connected, proceed, logged, delivered;
  bool seen{};
  void OnFrontConnected() override {
    connected.set_value();
    assert(proceed.get_future().wait_for(5s) == std::future_status::ready);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row,Info* e,int,bool) override {
    assert(row && !e->ErrorID);
    logged.set_value();
  }
  void OnRtnForQuoteRsp(Inquiry* r) override {
    assert(!std::strcmp(r->InstrumentID,"TEST99-C-100") && r->ForQuoteSysID[0]);
    if (!seen) delivered.set_value();
    seen = true;
  }
};
void joinDuringTraffic() {
  JoinClient c;
  auto* api = Api::CreateFtdcMdApi();
  char front[] = "sim://offline";
  api->RegisterFront(front);
  api->RegisterSpi(&c);
  api->Init();
  assert(c.connected.get_future().wait_for(5s) == std::future_status::ready);
  std::promise<void> entering;
  auto joined = std::async(std::launch::async,[&] {
    entering.set_value();
    return api->Join();
  });
  entering.get_future().wait();
  assert(joined.wait_for(100ms) == std::future_status::timeout);
  c.proceed.set_value();
  std::this_thread::sleep_for(50ms);
  Login login{};
  assert(api->ReqUserLogin(&login,42) == 0);
  assert(c.logged.get_future().wait_for(5s) == std::future_status::ready);
  char option[] = "TEST99-C-100";
  char* ids[]{option};
  assert(api->SubscribeForQuoteRsp(ids,1) == 0);
  assert(c.delivered.get_future().wait_for(5s) == std::future_status::ready);
  api->RegisterSpi(nullptr);
  api->Release();
  assert(joined.get() == 0);
}

struct Detach final : CThostFtdcMdSpi, std::enable_shared_from_this<Detach> {
  Api* api = Api::CreateFtdcMdApi();
  std::promise<void> released;
  int rows{};
  void OnFrontConnected() override {
    assert(api->Join() == -1);
    Login login{};
    assert(api->ReqUserLogin(&login,10) == 0);
    // No worker progress until this callback returns. The queue is bounded.
    Query q{};
    for (int i=1;i<128;++i) assert(api->ReqQryMulticastInstrument(&q,i) == 0);
    assert(api->ReqQryMulticastInstrument(&q,129) == -2);
  }
  void OnRspQryMulticastInstrument(CThostFtdcMulticastInstrumentField*,Info* e,int id,bool last) override {
    assert(++rows == 1 && !e->ErrorID && !last && id == 1);
    api->RegisterSpi(nullptr);
    api->RegisterSpi(this);
    // Reusing the same SPI address must not resurrect this batch or queued work.
    Logout logout{};
    assert(api->ReqUserLogout(&logout,11) == 0);
  }
  void OnRspUserLogout(Logout*,Info* e,int,bool) override {
    assert(!e->ErrorID && rows == 1);
    // Keep the SPI alive until we return, without relying on EXE-local
    // C++ runtime thread-exit hooks on a worker owned by a DLL.
    const auto keepAlive = shared_from_this();
    api->Release();
    released.set_value();
  }
};
void detachInCallback() {
  auto d = std::make_shared<Detach>();
  auto finished = d->released.get_future();
  char front[] = "sim://offline";
  d->api->RegisterSpi(d.get());
  d->api->RegisterFront(front);
  d->api->Init();
  assert(finished.wait_for(5s) == std::future_status::ready);
}
} // namespace
int main() {
  rejectedFront();
  session();
  joinDuringTraffic();
  detachInCallback();
}
