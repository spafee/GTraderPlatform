// Single, explicitly selected futures contract on a TAP quote simulator.
// Neither a trading login nor a trading API is part of this executable.
#include "tap_quote_input.hpp"
#include <gtrader/execution_projection/readonly_market_v1.hpp>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <unistd.h>

namespace {
using namespace gtrader::execution_projection::counter;
using namespace std::chrono;
using namespace tap_quote_input;

U now_ns() {
  return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

// Convert the SDK's double to a decimal only if it round-trips. No guessed
// product defaults and no rounding to a different ladder.
gtrader::contracts::DecimalV1 tick_size(double value) {
  if (!std::isfinite(value) || value<=0) return {};
  double scale=1;
  for (unsigned char n=0;n<=9;++n,scale*=10) {
    const auto v=integral(value*scale,9007199254740991.);
    if (v && *v>0 && double(*v)/scale==value) return {*v,n};
  }
  return {};
}

class Market final: public ITapQuoteAPINotify {
  const Input& input_;
  MarketKeyV1 key_;
  std::mutex mutex_;
  std::condition_variable changed_;
  enum class Phase { Login,Ready,Commodity,Contract,Subscribe,Streaming,Closed };
  Phase phase_=Phase::Login;
  bool logged_{},failed_{},complete_{},found_{};
  std::optional<TAPIUINT32> session_;
  TapAPICommodity commodity_{};
  TapAPIContract contract_{};
  std::optional<ReadOnlyMarketV1> feed_;
  bool empty_snapshot_{};
  unsigned snapshots_{},valid_snapshots_{},pushes_{},accepted_{},unknown_state_{};
  std::array<unsigned,8> drops_{};

  bool stopped() const { return failed_ || phase_==Phase::Closed; }
  void fail(const char* stage,int code=-1) {
    if (stopped()) return;
    failed_=true;
    if (feed_) feed_->disconnect();
    report(stage,code ? code : -1);
    changed_.notify_all();
  }
  bool matches(const TapAPICommodity& c) const {
    return c.CommodityType==TAPI_COMMODITY_TYPE_FUTURES &&
           market_detail::text(c.ExchangeNo)==key_.exchange.view() &&
           market_detail::text(c.CommodityNo)==key_.product.view();
  }
  // A response may arrive synchronously before the SDK returns the ID.
  // Verify both the complete response sequence and the returned request ID.
  template<class Call>
  bool request(std::unique_lock<std::mutex>& lock,Phase phase,Call call) {
    phase_=phase;
    session_.reset();
    complete_=found_=false;
    TAPIUINT32 id{};
    lock.unlock();
    const int rc=call(&id);
    lock.lock();
    if (rc) fail("request",rc);
    if (!changed_.wait_for(lock,6s,[&]{return failed_ || complete_;})) fail("request_timeout");
    if (session_!=id) fail("session_mismatch");
    if (!found_) fail("not_found");
    return !failed_;
  }
  bool reply(Phase expected,TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last) {
    if (stopped()) return false;
    if (code) fail("response",code);
    if (expected!=phase_ || complete_ || (session_ && *session_!=id) ||
        (last!=APIYNFLAG_NO && last!=APIYNFLAG_YES)) fail("reply_order");
    if (failed_) return false;
    session_=id;
    complete_=last==APIYNFLAG_YES;
    if (complete_) changed_.notify_all();
    return true;
  }

  void OnRspLogin(TAPIINT32 code,const TapAPIQuotLoginRspInfo* info) override {
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (code) return fail("login_error",code);
    if (!info || logged_ || phase_!=Phase::Login ||
        market_detail::text(info->UserNo)!=input_.login.UserNo) return fail("login_identity");
    if (!market_detail::blank(info->TradeDate)) {
      const auto day=market_detail::date(market_detail::text(info->TradeDate));
      if (!day) return fail("login_day");
      key_.day={2,1,day};
    }
    logged_=true;
  }
  void OnAPIReady() override {
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (phase_!=Phase::Login || !logged_) return fail("ready_order");
    phase_=Phase::Ready;
    changed_.notify_all();
  }
  void OnDisconnect(TAPIINT32 code) override {
    std::lock_guard lock(mutex_);
    fail("disconnected",code);
  }
  void OnRspQryCommodity(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,
                         const TapAPIQuoteCommodityInfo* info) override {
    std::lock_guard lock(mutex_);
    if (!reply(Phase::Commodity,id,code,last)) return;
    if (!info) { if (!complete_) fail("missing_product");return; }
    if (!matches(info->Commodity)) return;
    if (found_) return fail("duplicate_product");
    commodity_=info->Commodity;
    key_.tick=tick_size(info->CommodityTickSize);
    if (!key_.tick.positive()) return fail("invalid_tick");
    found_=true;
  }
  void OnRspQryContract(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,
                        const TapAPIQuoteContractInfo* info) override {
    std::lock_guard lock(mutex_);
    if (!reply(Phase::Contract,id,code,last)) return;
    if (!info) { if (!complete_) fail("missing_contract");return; }
    const auto& c=info->Contract;
    if (!matches(c.Commodity) || market_detail::text(c.ContractNo1)!=key_.contract.view()) return;
    if (found_ || !market_detail::blank(c.ContractNo2) || !market_detail::blank(c.StrikePrice1) ||
        !market_detail::blank(c.StrikePrice2) || c.CallOrPutFlag1!=TAPI_CALLPUT_FLAG_NONE ||
        c.CallOrPutFlag2!=TAPI_CALLPUT_FLAG_NONE) return fail("ambiguous_contract");
    contract_=c;
    found_=true;
  }
  void observe(const TapAPIQuoteWhole& r,bool snapshot,U receive) {
    const IMarketDataGateway& view=*feed_;
    if (snapshot) ++snapshots_; else ++pushes_;
    if (!feed_->tap(r,key_.source.epoch,receive)) {
      if (view.latest()) return fail("stale_quote");
      const auto reason=feed_->reason();
      if (reason==MarketDropV1::Identity) return fail("quote_identity");
      if (snapshot) {
        if (reason!=MarketDropV1::EmptyBook) return fail("invalid_snapshot");
        empty_snapshot_=true;
      } else ++drops_[static_cast<unsigned>(reason)];
      return;
    }
    const Quote* q=view.latest();
    if (!q || q->source!=key_.source || q->venue!=key_.venue || q->instrument!=key_.instrument ||
        q->sequence!=snapshots_+pushes_ || q->trading_day!=key_.day || q->receive_time_ns!=receive ||
        q->bid_ticks<=0 || q->ask_ticks<=q->bid_ticks || q->bid_lots!=r.QBidQty[0] ||
        q->ask_lots!=r.QAskQty[0]) return fail("readback");
    if (snapshot) ++valid_snapshots_;
    else {
      unknown_state_+=!feed_->stamp()->state;
      if (++accepted_>=2) changed_.notify_all();
    }
  }
  void OnRspSubscribeQuote(TAPIUINT32 id,TAPIINT32 code,TAPIYNFLAG last,const TapAPIQuoteWhole* info) override {
    const U receive=now_ns();
    std::lock_guard lock(mutex_);
    if (!reply(Phase::Subscribe,id,code,last)) return;
    if (!complete_ || !info) return fail("subscription_reply");
    IMarketDataGateway& view=feed_.emplace(key_);
    if (!view.subscribe()) return fail("bind");
    phase_=Phase::Streaming;
    found_=true;
    observe(*info,true,receive);
  }
  void OnRtnQuote(const TapAPIQuoteWhole* info) override {
    const U receive=now_ns();
    std::lock_guard lock(mutex_);
    if (stopped()) return;
    if (!info || phase_!=Phase::Streaming) return fail("unexpected_quote");
    observe(*info,false,receive);
  }
  void OnRspUnSubscribeQuote(TAPIUINT32,TAPIINT32,TAPIYNFLAG,const TapAPIContract*) override {
    std::lock_guard lock(mutex_);
    fail("unsubscribed");
  }

public:
  Market(const Input& input,Id exchange,Id product,Id contract)
      :input_(input),key_{Vendor::Tap,{1,2,1,now_ns()},2,1,exchange,product,contract} {}

  bool run(ITapQuoteAPI& api) {
    if (const int rc=api.SetAPINotify(this)) {report("notify",rc);return false;}
    if (const int rc=api.SetHostAddress(input_.host,input_.port)) {report("host",rc);return false;}
    const int rc=api.Login(&input_.login);
    std::unique_lock lock(mutex_);
    if (rc) fail("login_request",rc);
    if (!changed_.wait_for(lock,15s,[&]{return failed_ || phase_==Phase::Ready;})) fail("ready_timeout");
    bool verified=false;
    if (!failed_) {
      report("login",0,1);
      report("day_known",0,key_.day.valid());
      if (request(lock,Phase::Commodity,[&](auto* id){return api.QryCommodity(id);}) &&
          request(lock,Phase::Contract,[&](auto* id){return api.QryContract(id,&commodity_);}) &&
          request(lock,Phase::Subscribe,[&](auto* id){return api.SubscribeQuote(id,&contract_);})) {
        verified=true;
        if (!changed_.wait_for(lock,12s,[&]{return failed_ || accepted_>=2;})) fail("quote_timeout");
      }
    }
    bool cleared=false;
    if (feed_) {
      IMarketDataGateway& view=*feed_;
      if (!failed_ && !view.unsubscribe()) fail("unsubscribe");
      feed_->disconnect();
      cleared=!view.latest();
      if (!cleared) fail("stale_close");
    }
    phase_=Phase::Closed;
    lock.unlock();
    api.Disconnect();
    report("cleared",0,cleared);
    // Synchronous SPI callbacks can precede the returned subscription ID.
    // Never report provisional callback counts for an unverified request.
    if (!verified) return false;
    report("subscriptions",0,snapshots_);
    report("valid_snapshots",0,valid_snapshots_);
    report("empty_snapshot",0,empty_snapshot_);
    report("pushes",0,pushes_);
    report("accepted",0,accepted_);
    report("state_missing",0,unknown_state_);
    report("rejected",0,pushes_-accepted_);
    constexpr const char* reasons[]={"none","identity","time","empty_book","price","quantity","spread","off_grid"};
    for (unsigned i=2;i<drops_.size();++i) report(reasons[i],0,drops_[i]);
    return !failed_;
  }
};
} // namespace

int main(int argc,char** argv) {
  if (argc!=5 || std::strcmp(argv[1],"--simulation") || ::isatty(0) || ::fcntl(3,F_GETFD)<0) return 2;
  for (int i=2;i<=4;++i)
    if (!*argv[i] || std::strlen(argv[i])>10 || std::strspn(argv[i],"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")!=std::strlen(argv[i]))
      return 2;
  Input input;
  if (!input.read()) { report("input",-1);return 2; }
  if (auto rc=SetTapQuoteAPILogLevel(APILOGLEVEL_NONE)) { report("log_level",rc);return 1; }
  if (auto rc=SetTapQuoteAPIDataPath("./")) { report("log_path",rc);return 1; }
  Market market(input,Id(argv[2]),Id(argv[3]),Id(argv[4]));
  TAPIINT32 code{};
  std::unique_ptr<ITapQuoteAPI,decltype(&FreeTapQuoteAPI)> api(CreateTapQuoteAPI(&input.app,code),FreeTapQuoteAPI);
  if (!api || code) {report("create",code);return 1;}
  const bool result=market.run(*api);
  api.reset();
  if (!result) return 1;
  report("passed");
}
