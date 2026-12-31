// Test driver. No live transport, feed, real account or wall-clock day.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "interactive.hpp"
#include "../ctp_protocol_fixture_v1.hpp"
#include "../tap_protocol_fixture_v1.hpp"
#include "../counter_audit_fixture_v1.hpp"
#include <fstream>
#include <iostream>
#include <cstring>

namespace uat {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using offline::read;
using Path=std::filesystem::path;
using Native=CThostFtdcOrderField;
using Risk=CounterPositionRiskV1;
using Step=BusinessStepV1;
using Funding=MemoryBusinessGroupV1::Replay::Funding;
void exercise(Front&,bool,Native (&)[2]);

struct Row {
  Id symbol,ref,sys;
  Amount price;
  U lots,filled,day;
  State state;
  bool operator==(const Row&) const=default;
};

struct ReportFiles {
  std::ofstream client,platform,counter;
  std::string run;
  ReportFiles(const Path& dir,std::string batch):run(std::move(batch)) {
    auto open=[&](auto& file,Text source) {
      file.exceptions(std::ios::failbit|std::ios::badbit);
      file.open(dir/(std::string(source)+".tsv"));
      file<<"source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled\n";
    };
    open(client,"client");
    open(platform,"platform");
    open(counter,"counter");
  }
  void append(std::ostream& out,Text src,Text vendor,const Row& r) {
    assert(r.state==State::Working || r.state==State::Cancelled);
    out<<src<<'\t'<<run<<'\t'<<vendor<<'\t'<<r.day<<'\t'<<r.symbol.view()<<'\t'
       <<r.ref.view()<<'\t'<<r.sys.view()<<"\tBUY\t"<<r.price<<'\t'<<r.lots<<'\t'
       <<(r.state==State::Working?"WORKING":"CANCELED")<<'\t'<<r.filled<<'\n';
  }
  void finish() { client.close(); platform.close(); counter.close(); }
};

// Mirror only notices accepted by the original asynchronous journal. No I/O
// or allocation on the owner thread. The SPI promise hands off each row.
struct Notices final : ICounterEvidenceV1 {
  std::shared_ptr<CounterJournalV1> log;
  CounterEventV1 rows[2]{};
  unsigned count{};
  explicit Notices(std::shared_ptr<CounterJournalV1> journal):log(std::move(journal)) {}
  void warm_next() const noexcept override { log->warm_next(); }
  bool failed() const noexcept override { return log->failed(); }
  bool writable() const noexcept override { return log->writable(); }
  bool can_admit() const noexcept override { return log->can_admit(); }
  bool can_checkpoint(U n) const noexcept override { return log->can_checkpoint(n); }
  bool append(const CounterEventV1& e,const CounterViewV1& v,U now) noexcept override {
    if (!log->append(e,v,now)) return false;
    if (e.action==CounterActionV1::OrderNotice) {
      if (count>=2) return false;
      rows[count++]=e;
    }
    return true;
  }
};

// One fixed risk partition per independent simulated currency/account.
// All trading and protocol callbacks are serialized on the API worker.
template<class F> class Session final : public Front {
  using P=typename F::Protocol;
  static constexpr bool tap=P::vendor==Vendor::Tap;
  using Bridge=ContinuousCounterV1<P>;
  static constexpr Text vendor=tap?"TAP":"CTP";
  static constexpr Text symbol=tap?"ES2412":"rb2501";
  const Binding b=F::binding();
  const Path dir;
  BusinessGroupConfigV1 cfg{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  Funding funds{cfg.group,10,b.reference.currency,90000,100,2};
  CounterRoutesV1::Route route{b,4,0};
  std::unique_ptr<CounterAuditFixtureV1> audit;
  std::unique_ptr<Bridge> g;
  std::shared_ptr<Notices> notices;
  bool desk{},missing{};
  Ticket ticket{};
  typename P::NativeOrder native{};
  Native current{};
  Row counter[2]{};
  enum Phase { LoggedOut,Ready,Working,Cancelled,Finished } phase=LoggedOut;

  bool login(const char* broker,const char* user,CThostFtdcRspUserLoginField& out) override {
    if (phase!=LoggedOut || Text(broker)!="9999" || Text(user)!=b.user.view()) return false;
    cfg.active_slots=2;
    cfg.partitions.push_back({b.scope,{{1,20,3,7},10,300,7,99,Side::Buy,100,1,99,2,10},
                              b.reference,902,1,802,602,8,91,43,1,{},2});
    auto instrument=F::instrument();
    auto l=F::login();
    if constexpr (tap) {
      instrument.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_NONE;
      route.offset=Offset::Net;
      route.initial.close_rule=Risk::CloseRule::NetYesterdayFirst;
      auto trader=std::make_shared<TapTraderModeV1>(b.scope.tenant_id,b.user);
      assert(trader->select(b.scope.tenant_id,b.user,TapTraderModeV1::Mode::OpenClose));
      route.trader=trader;
      l=F::simulator_login(b,instrument);
    } else l=F::simnow_login(11);
    audit=std::make_unique<CounterAuditFixtureV1>(cfg.group,dir);
    notices=std::make_shared<Notices>(audit->journal);
    g=Bridge::start(b,cfg,{cfg.group,b.scope.trading_day,1,90},{4,1ULL<<30,18,100},
                    funds,dir/"owner",4,0,route.offset,route.initial,notices,{},route.trader);
    assert(g && g->connect(11) && g->login(11,l));
    counter::Request q{Query::Instrument,11,1};
    assert(g->query(q) && g->page({q,true,0},&instrument));
    auto f=F::funds();
    q={Query::Funds,11,2};
    assert(g->query(q) && g->page({q,true,0},&f) && g->rows(q) &&
           std::get<Funds>(g->rows(q)->front()).available==funds.opening_balance);
    assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
    F::set(out.BrokerID,broker);
    F::set(out.UserID,user);
    F::set(out.TradingDay,std::to_string(b.scope.trading_day));
    out.FrontID=3;
    out.SessionID=4;
    if constexpr (tap) {
      if (missing) {
        auto q=F::depth();
        q.TradingState=0;
        q.state_evidence.reset();
        assert(g->depth({11,1,103,104},q,105,105,ticket,Offset::Open)==Step::Refused);
        assert(g->restriction()==Restriction::MarketData && ticket==Ticket{} &&
               !g->owner().exposure(10)->held && notices->count==0);
      }
    }
    phase=Ready;
    return true;
  }
  bool scope(const auto& r) const {
    return read(r.BrokerID)=="9999" && read(r.InvestorID)==b.investor.view() &&
           read(r.ExchangeID)==b.exchange.view() && read(r.InstrumentID)==symbol;
  }
  // The simulated counter receives only the actual encoded native request.
  // A cancel needs the native system ID returned by the preceding insert.
  Row receive(bool cancel) {
    const auto& x=g->protocol().input;
    const auto& a=g->protocol().action;
    const auto state=cancel?State::Cancelled:State::Working;
    if constexpr (tap) {
      assert(read(x.AccountNo)==b.investor.view() && read(x.ExchangeNo)==b.exchange.view() &&
             read(x.CommodityNo)==b.product.view() && read(x.ContractNo)==b.contract.view() &&
             x.OrderSide==ITapTrade::TAPI_SIDE_BUY && x.PositionEffect==ITapTrade::TAPI_PositionEffect_NONE);
      if (cancel) assert(read(a.OrderNo)==read(native.OrderNo) && a.ServerFlag==native.ServerFlag &&
                         read(a.RefString)==read(native.RefString));
      native=F::order(read(x.RefString),"T042",state,0);
      native.PositionEffect=x.PositionEffect;
      native.OrderPrice=x.OrderPrice;
      native.OrderQty=x.OrderQty;
      assert(native.OrderSide==ITapTrade::TAPI_SIDE_BUY);
      return {Id(std::string(read(native.CommodityNo))+std::string(read(native.ContractNo))),
              Id(read(native.RefString)),Id(read(native.OrderNo)),ticks(b,native.OrderPrice).value(),
              native.OrderQty,native.OrderMatchQty,b.scope.trading_day,
              native.OrderState==ITapTrade::TAPI_ORDER_STATE_QUEUED?State::Working:State::Cancelled};
    } else {
      assert(read(x.InvestorID)==b.investor.view() && read(x.InstrumentID)==symbol &&
             x.Direction==THOST_FTDC_D_Buy && x.CombOffsetFlag[0]==THOST_FTDC_OF_Open);
      if (cancel) assert(read(a.OrderSysID)==read(native.OrderSysID) && read(a.OrderRef)==read(native.OrderRef)
                         && a.FrontID==native.FrontID && a.SessionID==native.SessionID &&
                         a.ActionFlag==THOST_FTDC_AF_Delete);
      native=F::order(read(x.OrderRef),"C042",state,0);
      native.LimitPrice=x.LimitPrice;
      native.VolumeTotalOriginal=native.VolumeTotal=x.VolumeTotalOriginal;
      return from_ctp(native);
    }
  }
  Row from_ctp(const Native& o) const {
    assert(o.Direction==THOST_FTDC_D_Buy && (o.OrderStatus==THOST_FTDC_OST_NoTradeQueueing ||
           o.OrderStatus==THOST_FTDC_OST_Canceled));
    return {Id(read(o.InstrumentID)),Id(read(o.OrderRef)),Id(read(o.OrderSysID)),ticks(b,o.LimitPrice).value(),
            U(o.VolumeTotalOriginal),U(o.VolumeTraded),std::stoull(std::string(read(o.TradingDay))),
            o.OrderStatus==THOST_FTDC_OST_NoTradeQueueing?State::Working:State::Cancelled};
  }
  void deliver(bool cancel) {
    counter[cancel]=receive(cancel);
    assert(g->order(11,native,cancel?109:107)==Outcome::Applied);
    assert(g->owner().exposure(10)->held==1 && !g->owner().exposure(10)->filled);
    auto order=g->protocol().decode(b,native);
    assert(order && order->side==Side::Buy && order->offset==route.offset &&
           order->state==(cancel?State::Cancelled:State::Working));
    current={};
    F::set(current.BrokerID,"9999");
    F::set(current.InvestorID,b.investor.view());
    F::set(current.InstrumentID,symbol);
    F::set(current.ExchangeID,b.exchange.view());
    F::set(current.OrderRef,order->reference.view());
    F::set(current.OrderSysID,order->system.view());
    F::set(current.TradingDay,std::to_string(b.scope.trading_day));
    current.FrontID=3;
    current.SessionID=4;
    current.Direction=THOST_FTDC_D_Buy;
    current.CombOffsetFlag[0]=THOST_FTDC_OF_Open; // original client intent
    current.LimitPrice=decimal(b.reference.instrument.price_tick)*order->limit_ticks;
    current.VolumeTotalOriginal=int(order->lots);
    current.VolumeTraded=int(order->filled);
    current.VolumeTotal=int(order->lots-order->filled);
    current.OrderSubmitStatus=THOST_FTDC_OSS_Accepted;
    current.OrderStatus=cancel?THOST_FTDC_OST_Canceled:THOST_FTDC_OST_NoTradeQueueing;
    phase=cancel?Cancelled:Working;
  }
  int handle(const CThostFtdcInputOrderField& r) {
    const auto ref=read(r.OrderRef);
    if (phase!=Ready || !scope(r) || ref.size()!=6 || ref=="000000" ||
        ref.find_first_not_of("0123456789")!=Text::npos || r.Direction!=THOST_FTDC_D_Buy ||
        r.CombOffsetFlag[0]!=THOST_FTDC_OF_Open || read(r.CombOffsetFlag).size()!=1 ||
        r.CombHedgeFlag[0]!=THOST_FTDC_HF_Speculation || read(r.CombHedgeFlag).size()!=1 ||
        r.VolumeTotalOriginal!=1 ||
        r.OrderPriceType!=THOST_FTDC_OPT_LimitPrice || ticks(b,r.LimitPrice)!=100 ||
        r.TimeCondition!=THOST_FTDC_TC_GFD || r.VolumeCondition!=THOST_FTDC_VC_AV ||
        r.ContingentCondition!=THOST_FTDC_CC_Immediately || r.MinVolume!=1 ||
        r.ForceCloseReason!=THOST_FTDC_FCC_NotForceClose || r.IsAutoSuspend || r.UserForceClose ||
        r.IsSwapOrder || r.AccountID[0] || r.CurrencyID[0] || r.UserID[0]) {
      return 9004;
    }
    const Clock clock{11,1,103,104};
    auto q=F::depth();
    if constexpr (tap) {
      q.TradingState=0;
      std::memset(q.CurrencyNo,0,sizeof q.CurrencyNo);
      q.state_evidence=TapQuoteStateV1{Id("sim-status"),b.scope,b.day(),b.exchange,b.product,
        b.contract,Id(read(q.DateTimeStamp)),clock,103,107,'3',105};
    }
    assert(g->depth(clock,q,105,105,ticket,tap?Offset::Open:Offset::Unknown)==Step::Reserved);
    assert(g->submit(ticket,Id(read(r.OrderRef)),106)==Step::Submitted);
    deliver(false);
    return 0;
  }
  int handle(const CThostFtdcInputOrderActionField& r) {
    if (phase!=Working || !scope(r) || read(r.OrderRef)!=read(current.OrderRef) ||
        read(r.OrderSysID)!=read(current.OrderSysID) || r.FrontID!=current.FrontID ||
        r.SessionID!=current.SessionID || r.ActionFlag!=THOST_FTDC_AF_Delete) {
      return 9007;
    }
    assert(g->cancel(ticket,801,108)==Step::CancelRequested);
    deliver(true);
    return 0;
  }
  int handle(const CThostFtdcQryOrderField& r) {
    if (phase!=Cancelled || !scope(r) || read(r.OrderSysID)!=read(current.OrderSysID)) {
      return 9007;
    }
    counter::Request q{Query::Order,11,3};
    assert(g->query(q) && g->page({q,true,0},&native) && g->rows(q) && g->rows(q)->size()==1);
    const auto o=std::get<Order>(g->rows(q)->front());
    assert(o.system.view()==read(current.OrderSysID) && o.reference.view()==read(current.OrderRef) &&
           o.state==State::Cancelled && !o.filled && o.lots==1 && o.limit_ticks==100);
    phase=Finished;
    return 0;
  }
  int dispatch(const Request& req,Native& out) override {
    const int error=std::visit([&](const auto& r){return handle(r);},req);
    if (!error) out=current;
    return error;
  }
  std::optional<gtrader::runtime::ReplaySealV1> verified;
  void quiesced() override {
    if (desk && phase!=Finished) return; // EOF or unknown: never synthesize a cancel.
    assert(phase==Finished);
    verified=audit->verify(g->owner(),{&cfg,1},{&route,1},{&funds,1},0);
  }
public:
  explicit Session(const Path& root):dir(root/vendor) { assert(std::filesystem::create_directory(dir)); }
  Row observed(const CounterEventV1& e) const {
    assert(e.vendor==P::vendor && e.scope==b.scope && e.side==Side::Buy && e.offset==route.offset);
    return {Id(symbol),e.reference,e.system,e.ticks,e.lots,e.cumulative,e.scope.trading_day,State(e.state)};
  }
  void publish(ReportFiles& files,const Native& spi,unsigned index) const {
    assert(notices->count==index+1);
    const auto platform=observed(notices->rows[index]);
    const auto received=from_ctp(spi);
    assert(received==platform && platform==counter[index]);
    files.append(std::cout,"client",vendor,received);
    files.append(std::cout,"platform",vendor,platform);
    files.append(std::cout,"counter",vendor,counter[index]);
    std::cout<<(index?"CANCELED":"WORKING")<<std::endl;
  }
  bool run(ReportFiles& files,bool manual=false,bool blocked=false) {
    missing=blocked;
    Native client[2]{};
    desk=manual;
    if (manual) {
      if (!interactive(*this,tap,client,[&](const Native& o){ publish(files,o,0); },missing)) return missing && phase==Ready;
    } else exercise(*this,tap,client);
    assert(phase==Finished);
    assert(verified);
    using Source=gtrader::runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
    const auto archive=Source::load(audit->path,*verified,CounterCodecV1{});
    assert(archive);
    unsigned n=0;
    for (const auto& record:archive->records()) {
      const auto& e=record.input;
      if (e.action!=CounterActionV1::OrderNotice) continue;
      assert(n<2 && n<notices->count && e==notices->rows[n]);
      const auto platform=observed(e);
      const auto received=from_ctp(client[n]);
      assert(received==platform && platform==counter[n]);
      files.append(files.client,"client",vendor,received);
      files.append(files.platform,"platform",vendor,platform);
      files.append(files.counter,"counter",vendor,counter[n++]);
    }
    assert(n==2);
    if (manual) publish(files,client[1],1);
    return true;
  }
};
} // namespace uat

int main(int argc,char** argv) {
  const bool missing=argc==5 && std::string_view(argv[3])=="--missing-state" &&
                      std::string_view(argv[4])=="TAP";
  const bool desk=missing || (argc==5 && std::string_view(argv[3])=="--qt");
  if (argc!=3 && !desk) return 2;
  const std::string_view vendor=desk?argv[4]:"";
  if (desk && vendor!="CTP" && vendor!="TAP") return 2;
  const std::string batch=argv[2];
  if (batch.empty() || batch.size()>32 ||
      batch.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
    return 2;
  const std::filesystem::path dir(argv[1]);
  if (!std::filesystem::create_directory(dir)) return 2;
  uat::ReportFiles out(dir,batch);
  using namespace gtrader::execution_projection::counter;
  if ((!desk || vendor=="CTP") && !uat::Session<CtpFixture>(dir).run(out,desk)) return 3;
  if ((!desk || vendor=="TAP") && !uat::Session<TapFixture>(dir).run(out,desk,missing)) return 3;
  out.finish();
  if (!desk) std::cout<<"offline CTP + TAP matched run="<<batch<<"\n";
}
