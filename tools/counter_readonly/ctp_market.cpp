// CTP 6.7.13 MdApi only. The launcher selects a verified simulation site,
// supplies a private flow directory and forwards only fd 3 status records.
#include <ThostFtdcMdApi.h>
#include <gtrader/execution_projection/readonly_market_v1.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <optional>
#include <unistd.h>

namespace {
using namespace gtrader::execution_projection::counter;
using namespace std::chrono;
using Info=CThostFtdcRspInfoField;

void record(const char* stage,int code=0,unsigned rows=0) {
  ::dprintf(3,"ctp_md=%s code=%d rows=%u\n",stage,code,rows);
}

template<std::size_t N>
bool field(char (&value)[N],bool optional=false) {
  if (!std::cin.getline(value,N) || (!optional && !value[0])) return false;
  return std::strlen(value)+1==static_cast<std::size_t>(std::cin.gcount()) &&
         !std::strchr(value,'\r');
}

struct Input {
  bool bound{};
  char front[256]{};
  CThostFtdcReqUserLoginField login{};
  char contracts[2][7]{};
  bool read() {
    if (!field(front) || std::strncmp(front,"tcp://",6) || !field(login.BrokerID) ||
        !field(login.UserID) || !field(login.Password) || !field(login.UserProductInfo,true)) return false;
    for (int k=0;k<2;++k) {
      auto& id=contracts[k];
      if (!field(id) || (std::strncmp(id,"cu",2) && std::strncmp(id,"rb",2) && std::strncmp(id,"ag",2)) ||
          std::strspn(id+2,"0123456789")!=4) return false;
      const int month=(id[4]-'0')*10+(id[5]-'0');
      if (!month || month>12) return false;
    }
    return std::strcmp(contracts[0],contracts[1])!=0;
  }
};

U wall_ns() {
  return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

class Probe final:public CThostFtdcMdSpi {
  Input& input_;
  const U epoch_=wall_ns();
  std::array<std::optional<ReadOnlyMarketV1>,2> feeds_;
  std::mutex mutex_;
  std::condition_variable wake_;
  enum Phase { connecting,connected,login,ready,streaming,closed };
  Phase phase_=connecting;
  int error_{};
  const char* reason_{};
  unsigned subscribed_{},pushes_{},valid_[2]{};
  std::uint32_t day_{};
  std::array<unsigned,8> drops_{};

  bool stopped() const { return phase_==closed || error_; }
  void fail(const char* reason,int code=-1) {
    if (stopped()) return;
    reason_=reason;
    error_=code ? code : -1;
    for (auto& feed:feeds_) if (feed) feed->disconnect();
    wake_.notify_all();
  }
  int index(const TThostFtdcInstrumentIDType& id) const {
    for (int k=0;k<2;++k)
      if (!std::strncmp(id,input_.contracts[k],sizeof(id))) return k;
    return -1;
  }

  void OnFrontConnected() override {
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (phase_!=connecting) return fail("reconnect");
    phase_=connected;
    wake_.notify_all();
  }
  void OnFrontDisconnected(int code) override {
    std::lock_guard lock(mutex_);
    fail("disconnected",code);
  }
  void OnRspError(Info* e,int,bool) override {
    std::lock_guard lock(mutex_);
    fail("error",e ? e->ErrorID : -1);
  }
  void OnRspUserLogout(CThostFtdcUserLogoutField*,Info* e,int,bool) override {
    std::lock_guard lock(mutex_);
    fail("logged_out",e ? e->ErrorID : -1);
  }
  void OnRspUnSubMarketData(CThostFtdcSpecificInstrumentField*,Info* e,int,bool) override {
    std::lock_guard lock(mutex_);
    fail("unsubscribed",e ? e->ErrorID : -1);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r,Info* e,int id,bool last) override {
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (e && e->ErrorID) return fail("login_error",e->ErrorID);
    // Some simulation fronts use zero for their sole MD login and omit both
    // identity fields. A partial identity or a conflicting reply is fatal.
    if (phase_!=login || !last || !r || (id!=0 && id!=1)) return fail("login_reply");
    const bool blank=input_.bound && e && market_detail::blank(r->UserID) &&
                     market_detail::blank(r->BrokerID);
    if (!blank && (std::strncmp(r->UserID,input_.login.UserID,sizeof(r->UserID)) ||
                   std::strncmp(r->BrokerID,input_.login.BrokerID,sizeof(r->BrokerID))))
      return fail("login_identity");
    const auto end=r->TradingDay+8;
    const auto parsed=std::from_chars(r->TradingDay,end,day_);
    if (*end || parsed.ptr!=end || parsed.ec!=std::errc{} || day_<10000101 ||
        !gtrader::contracts::TradingDayV1{1,1,day_}.valid()) return fail("login_day");
    if (blank) record("identity_absent",0,1);
    phase_=ready;
    wake_.notify_all();
  }
  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* r,Info* e,int,bool last) override {
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (e && e->ErrorID) return fail("subscribe_error",e->ErrorID);
    // SubscribeMarketData has no caller-supplied request ID. Only one
    // batch exists and each requested symbol must be acknowledged once.
    const int k=r ? index(r->InstrumentID) : -1;
    if (phase_!=streaming || k<0 || feeds_[k] || (subscribed_==1 && !last))
      return fail("subscribe_reply");
    const U lane=k+1;
    const Text product(input_.contracts[k],2);
    auto& feed=feeds_[k].emplace(MarketKeyV1{
        Vendor::Ctp,{1,1,lane,epoch_},1,lane,Id("SHFE"),Id(product),
        Id(input_.contracts[k]),{product=="cu" ? 10 : 1,0},{1,1,day_},input_.bound,{}});
    IMarketDataGateway& view=feed;
    if (!view.subscribe()) return fail("bind");
    ++subscribed_;
  }
  void OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* r) override {
    const U received=wall_ns();
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    const int k=r ? index(r->InstrumentID) : -1;
    if (phase_!=streaming || k<0 || !feeds_[k]) return fail("unexpected_quote");
    auto& feed=*feeds_[k];
    const IMarketDataGateway& view=feed;
    ++pushes_;
    const bool accepted=feed.ctp(*r,epoch_,received);
    const Quote* q=view.latest();
    if (!accepted) {
      ++drops_[static_cast<unsigned>(feed.reason())];
      if (q) fail("stale_quote");
      if (feed.reason()==MarketDropV1::Identity) fail("quote_identity");
      return;
    }
    const U lane=k+1;
    if (!q || q->instrument!=lane || q->venue!=1 || q->source.partition!=lane ||
        q->source.epoch!=epoch_ || q->receive_time_ns!=received || q->trading_day.yyyymmdd!=day_ ||
        q->bid_ticks<=0 || q->ask_ticks<=q->bid_ticks || !q->bid_lots || !q->ask_lots)
      return fail("readback");
    ++valid_[k];
    if (valid_[0]>=2 && valid_[1]>=2) wake_.notify_all();
  }

public:
  explicit Probe(Input& input):input_(input) {}
  bool run(CThostFtdcMdApi& api) {
    api.RegisterSpi(this);
    api.RegisterFront(input_.front);
    api.Init();
    std::unique_lock lock(mutex_);
    // SDK operations may call back synchronously. Never hold mutex_ over
    // a send, API shutdown or callback detachment.
    if (!wake_.wait_for(lock,20s,[&]{return stopped() || phase_==connected;})) fail("connect_timeout");
    if (!error_) {
      record("connect",0,1);
      phase_=login;
      lock.unlock();
      const int rc=api.ReqUserLogin(&input_.login,1);
      lock.lock();
      if (rc) fail("login_send",rc);
      if (!wake_.wait_for(lock,10s,[&]{return stopped() || phase_==ready;})) fail("login_timeout");
    }
    if (!error_) {
      record("login",0,1);
      phase_=streaming;
      char* ids[]={input_.contracts[0],input_.contracts[1]};
      lock.unlock();
      const int rc=api.SubscribeMarketData(ids,2);
      lock.lock();
      if (rc) fail("subscribe_send",rc);
      if (!wake_.wait_for(lock,150s,[&]{return stopped() || (valid_[0]>=2 && valid_[1]>=2);}))
        fail("quote_timeout");
    }
    unsigned cleared=0;
    for (auto& feed:feeds_) if (feed) {
      IMarketDataGateway& view=*feed;
      if (!error_ && !view.unsubscribe()) fail("unsubscribe");
      feed->disconnect();
      if (!view.latest()) ++cleared;
      else fail("stale_close");
    }
    phase_=closed;
    lock.unlock();
    api.RegisterSpi(nullptr);
    api.Release();
    record("subscriptions",0,subscribed_);
    record("pushes",0,pushes_);
    record("accepted",0,valid_[0]+valid_[1]);
    record("rejected",0,pushes_-valid_[0]-valid_[1]);
    record("first_valid",0,valid_[0]);
    record("second_valid",0,valid_[1]);
    constexpr const char* reasons[]={"none","identity","time","empty_book","price","quantity","spread","off_grid"};
    for (unsigned i=2;i<drops_.size();++i) record(reasons[i],0,drops_[i]);
    record("cleared",0,cleared);
    record(error_ ? reason_ : "passed",error_);
    return !error_;
  }
};
} // namespace

int main(int argc,char** argv) {
  Input input;
  input.bound=argc==3 && !std::strcmp(argv[2],"--bound-md");
  if ((argc!=2 && !input.bound) || std::strcmp(argv[1],"--simulation") || ::isatty(0) ||
      ::fcntl(3,F_GETFD)<0 || !input.read()) return 2;
  // The production API version is required by the selected test fronts.
  // The caller independently verifies that the site is a simulator.
  auto* api=CThostFtdcMdApi::CreateFtdcMdApi("./",false,false,true);
  if (!api) { record("create",-1); return 1; }
  return !Probe(input).run(*api);
}
