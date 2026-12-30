#include "offline_desk.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <gtrader/execution_projection/tap_protocol_v1.hpp>
#include <charconv>

namespace gtrader::execution_projection::counter {
namespace {
using Risk=CounterPositionRiskV1;
using Trader=TapTraderModeV1;
using Bridge=ContinuousCounterV1<TapProtocol>;
using Rule=Risk::CloseRule;

using Product=TapOfflineDeskV1::InstrumentInfo;

// These are scenario inputs. No account's close priority is inferred from N.
constexpr std::array<Product,3> products{{
    {"NX",'N',{0,0,0,4,Rule::NetYesterdayFirst}},
    {"CX",'C',{0,0,0,4,Rule::YesterdayFirst}},
    {"TX",'T',{0,0,4,0,Rule::YesterdayFirst}}
}};
constexpr U lane_count=2*products.size(),capacity=32;
constexpr U connection=11,day=20241128;

std::optional<std::size_t> lane_index(char mode,Side side) {
  if (side!=Side::Buy && side!=Side::Sell) return {};
  for (std::size_t i=0;i<products.size();++i)
    if (products[i].mode==mode) return 2*i+(side==Side::Sell);
  return {};
}

Binding binding(U tenant,U lane) {
  const U instrument=99+lane/2;
  return {Vendor::Tap,{tenant,10,7,instrument,31,90,7+lane,42,day,300,20,3+lane,7},
      {{1,1,"USD",2},{2,1,"America/Chicago"},{tenant,10,300,1},
       {7,instrument,1,1,2,{25,2},{1,0},{50,0}}},
      {},Id("offline"),Id("demo"),Id("demo"),Id("CME"),Id(products[lane/2].symbol),
      Id("2412"),Id("USD")};
}

bool commodity(auto& row,Text symbol) {
  row.CommodityType=ITapTrade::TAPI_COMMODITY_TYPE_FUTURES;
  return offline::put(row.ExchangeNo,"CME") && offline::put(row.CommodityNo,symbol);
}

bool contract(auto& row) {
  row.CallOrPutFlag1=row.CallOrPutFlag2=ITapTrade::TAPI_CALLPUT_FLAG_NONE;
  return offline::put(row.ContractNo1,"2412");
}

bool activate(Bridge& bridge,const Scope& scope,U lane,TapProtocol::Depth& depth) {
  const auto& product=products[lane/2];
  TapProtocol::Login login{};
  if (!offline::put(login.trader.UserNo,"offline") || !offline::put(login.market.UserNo,"offline") ||
      !offline::put(login.trader.TradeDate,"2024-11-28") ||
      !offline::put(login.market.TradeDate,"2024-11-28") ||
      !offline::put(login.account.AccountNo,"demo")) return false;
  login.account.AccountState=ITapTrade::TAPI_ACCOUNT_STATE_NORMAL;
  login.account.AccountTradeRight=ITapTrade::TAPI_ACCOUNT_TRADING_RIGHT_NORMAL;
  login.market_ready=true;
  login.trade_ready=0;

  TapProtocol::NativeInstrument instrument{};
  auto& c=instrument.commodity;
  if (!commodity(c,product.symbol) || !commodity(instrument.contract,product.symbol) ||
      !contract(instrument.contract) || !offline::put(c.CurrencyGroupNo,"USD") ||
      !offline::put(c.TradeCurrency,"USD")) return false;
  c.ContractSize=50;
  c.CommodityTickSize=0.25;
  c.OpenCloseMode=product.mode;
  instrument.contract.ContractType=ITapTrade::TAPI_CONTRACT_TYPE_TRADEQUOTE;
  instrument.tradable=true;

  if (!commodity(depth.Contract.Commodity,product.symbol) || !contract(depth.Contract) ||
      !offline::put(depth.CurrencyNo,"USD") ||
      !offline::put(depth.DateTimeStamp,"2024-11-28 09:30:00.100")) return false;
  depth.TradingState='3';
  depth.QBidPrice[0]=24.5;
  depth.QAskPrice[0]=24.75;
  depth.QBidQty[0]=depth.QAskQty[0]=4;
  const Request request{Query::Instrument,connection,1};
  return bridge.connect(connection) && bridge.login(connection,login) &&
      bridge.query(request) && bridge.page({request,true,0},&instrument) &&
      bridge.activate({scope,7,connection,701+lane*4*capacity,true}) && bridge.subscribe();
}
}

struct TapOfflineDeskV1::Impl {
  std::unique_ptr<CounterRoutesV1> group;
  std::array<Bridge*,lane_count> lanes{};
  std::array<TapProtocol::Depth,lane_count> depth{};
  std::array<U,lane_count> sequence{};
  U now{105},reference{};
  bool available{};

  bool start(const std::shared_ptr<const Trader>& trader,const std::filesystem::path& archive) {
    std::error_code error;
    if (!trader || !trader->tenant() || !trader->id() || archive.empty() ||
        std::filesystem::exists(archive,error) || error) return false;
    const auto tenant=trader->tenant();
    BusinessGroupConfigV1 config{{tenant,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
    config.active_slots=capacity*lane_count;
    std::array<CounterRoutesV1::Route,lane_count> routes{};
    for (U i=0;i<lane_count;++i) {
      const auto& product=products[i/2];
      const bool buy=i%2==0;
      routes[i]={binding(tenant,i),4,capacity,product.mode=='N' ? Offset::Net : Offset::Open,
                 product.opening,{},trader};
      const auto& b=routes[i].binding;
      const auto& s=b.scope;
      config.partitions.push_back({s,{{tenant,s.feed_id,s.feed_partition,s.feed_epoch},
          s.account_id,s.book_id,s.venue_id,s.instrument_id,buy ? Side::Buy : Side::Sell,
          buy ? 100 : 98,1,100+i*capacity,capacity,10},b.reference,
          902+i,1,802+i,602+i,config.active_slots,91,43,1,{},capacity});
    }
    const MemoryBusinessGroupV1::Replay::Funding cash{
        config.group,10,routes.front().binding.reference.currency,90000,100,2};
    group=CounterRoutesV1::start(config,{config.group,day,1,90},{3,1ULL<<30,18,100},
                                 {&cash,1},archive,routes,1);
    if (!group) return false;
    for (U i=0;i<lane_count;++i) {
      lanes[i]=group->attach<TapProtocol>(i);
      if (!lanes[i] || !activate(*lanes[i],routes[i].binding.scope,i,depth[i])) return false;
    }
    return true;
  }
};

TapOfflineDeskV1::TapOfflineDeskV1(std::shared_ptr<const Trader> trader,std::filesystem::path archive)
    :impl_(std::make_unique<Impl>()) {
  impl_->available=impl_->start(trader,archive);
}

TapOfflineDeskV1::~TapOfflineDeskV1()=default;

std::span<const TapOfflineDeskV1::InstrumentInfo> TapOfflineDeskV1::instruments() {
  return products;
}

bool TapOfflineDeskV1::ready() const { return impl_->available; }

Trader::Decision TapOfflineDeskV1::preview(char product,Side side,Offset intent) const {
  if (!ready()) return {};
  const auto lane=lane_index(product,side);
  if (!lane) return {Trader::Reason::Unsupported};
  return impl_->lanes[*lane]->tap_preview(intent);
}

char TapOfflineDeskV1::submit(char product,Side side,Offset intent) {
  const auto lane=lane_index(product,side);
  if (!lane || preview(product,side,intent).reason!=Trader::Reason::Allowed) return 0;
  const auto i=*lane;
  auto& bridge=*impl_->lanes[i];
  auto& now=impl_->now;
  now+=3;
  Ticket ticket{};
  const auto step=bridge.depth({connection,++impl_->sequence[i],now-2,now-1},impl_->depth[i],
                               now,now,ticket,intent);
  if (step!=BusinessStepV1::Reserved) return 0;
  char text[24]{};
  const auto end=std::to_chars(text,text+sizeof(text),++impl_->reference).ptr;
  const Id ref(Text(text,static_cast<std::size_t>(end-text)));
  const auto sent=bridge.submit(ticket,ref,++now);
  if (sent!=BusinessStepV1::Submitted) {
    // Only an explicitly local order can be released. Keep uncertain orders frozen.
    if (sent==BusinessStepV1::Refused) bridge.withdraw_unsent(ticket,++now);
    return 0;
  }
  return bridge.protocol().input.PositionEffect;
}
}
