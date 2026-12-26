#pragma once
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <cstring>
#include <iTapTradeAPIDataType.h>
#include <TapQuoteAPIDataType.h>

namespace gtrader::execution_projection::counter {

// Offshore TAP uses separate trade and quote SDKs. Login identifies the
// user and trade date, not the investment account or the right to send.
struct TapProtocol {
  static constexpr Vendor vendor=Vendor::Tap;
  using Depth=::TapAPIQuoteWhole;
  using NativeOrder=ITapTrade::TapAPIOrderInfo;
  using NativeTrade=ITapTrade::TapAPIFillInfo;
  using NativePosition=ITapTrade::TapAPIPositionInfo;
  using NativeFunds=ITapTrade::TapAPIFundData;
  struct NativeInstrument {
    ITapTrade::TapAPICommodityInfo commodity{};
    ITapTrade::TapAPITradeContractInfo contract{};
    // A contract type alone does not establish trading availability.
    std::optional<bool> tradable;
  };
  struct Login {
    ITapTrade::TapAPITradeLoginRspInfo trader{};
    ::TapAPIQuotLoginRspInfo market{};
    ITapTrade::TapAPIAccountInfo account{};
    int trade_error{},market_error{},account_error{};
    std::optional<int> trade_ready; // OnAPIReady(errorCode)
    bool market_ready{};            // OnAPIReady()
  };
  ::TapAPIContract subscription_request{};
  bool subscribed{};
  std::variant<std::monostate,ITapTrade::TapAPICommodity,ITapTrade::TapAPIFundReq,
      ITapTrade::TapAPIPositionQryReq,ITapTrade::TapAPIOrderQryReq,
      ITapTrade::TapAPIFillQryReq> query_request;
  ITapTrade::TapAPINewOrder input{};
  ITapTrade::TapAPIOrderCancelReq action{};

private:
  bool ready_{};
  static U calendar_date(Text date) {
    if (date.size()!=10 || date[4]!='-' || date[7]!='-') return 0;
    U n{};
    for (std::size_t i=0;i<date.size();++i) {
      if (i==4 || i==7) continue;
      if (date[i]<'0' || date[i]>'9') return 0;
      n=n*10+U(date[i]-'0');
    }
    return n;
  }
  static bool timestamp(const Binding& b,Text value) {
    if (value.size()!=23 || value[10]!=' ' || value[13]!=':' ||
        value[16]!=':' || value[19]!='.') return false;
    auto date=b.day();
    date.yyyymmdd=static_cast<std::uint32_t>(calendar_date(value.substr(0,10)));
    if (!date.valid()) return false;
    for (std::size_t i=11;i<value.size();++i) {
      if (i==13 || i==16 || i==19) continue;
      if (value[i]<'0' || value[i]>'9') return false;
    }
    return value.substr(11,2)<"24" && value.substr(14,2)<"60" && value.substr(17,2)<"60";
  }
  static char encode(Offset offset) {
    switch (offset) {
      case Offset::Open: return ITapTrade::TAPI_PositionEffect_OPEN;
      case Offset::Close: return ITapTrade::TAPI_PositionEffect_COVER;
      case Offset::CloseToday: return ITapTrade::TAPI_PositionEffect_COVER_TODAY;
      default: return 0;
    }
  }
  static Offset offset(char code) {
    switch (code) {
      case ITapTrade::TAPI_PositionEffect_OPEN: return Offset::Open;
      case ITapTrade::TAPI_PositionEffect_COVER: return Offset::Close;
      case ITapTrade::TAPI_PositionEffect_COVER_TODAY: return Offset::CloseToday;
      default: return Offset::Unknown;
    }
  }
  static std::optional<Side> side(char code) {
    if (code==ITapTrade::TAPI_SIDE_BUY) return Side::Buy;
    if (code==ITapTrade::TAPI_SIDE_SELL) return Side::Sell;
    return {};
  }
  static bool address(const Binding& b,auto& r) {
    r.CommodityType=ITapTrade::TAPI_COMMODITY_TYPE_FUTURES;
    return offline::put(r.ExchangeNo,b.exchange.view()) &&
        offline::put(r.CommodityNo,b.product.view());
  }
  static bool product(const Binding& b,const auto& r) {
    return offline::read(r.ExchangeNo)==b.exchange.view() &&
        r.CommodityType==ITapTrade::TAPI_COMMODITY_TYPE_FUTURES &&
        offline::read(r.CommodityNo)==b.product.view();
  }
  static bool single(const Binding& b,const auto& r) {
    return offline::read(r.ContractNo1)==b.contract.view() && !r.ContractNo2[0] &&
        !r.StrikePrice1[0] && !r.StrikePrice2[0] &&
        r.CallOrPutFlag1==ITapTrade::TAPI_CALLPUT_FLAG_NONE &&
        r.CallOrPutFlag2==ITapTrade::TAPI_CALLPUT_FLAG_NONE;
  }
  static bool account(const Binding& b,const auto& r) {
    return product(b,r) && offline::read(r.AccountNo)==b.investor.view() &&
        offline::read(r.ContractNo)==b.contract.view() && !r.StrikePrice[0] &&
        r.CallOrPutFlag==ITapTrade::TAPI_CALLPUT_FLAG_NONE;
  }
  static State state(const NativeOrder& r) {
    const auto filled=r.OrderMatchQty;
    const auto left=r.OrderQty-filled;
    if (r.ErrorCode)
      return r.OrderState==ITapTrade::TAPI_ORDER_STATE_FAIL && !filled ?
        State::Rejected : State::Unknown;
    switch (r.OrderState) {
      case ITapTrade::TAPI_ORDER_STATE_SUBMIT:
      case ITapTrade::TAPI_ORDER_STATE_ACCEPT: return !filled ? State::Pending : State::Unknown;
      case ITapTrade::TAPI_ORDER_STATE_QUEUED: return !filled ? State::Working : State::Unknown;
      case ITapTrade::TAPI_ORDER_STATE_PARTFINISHED:
        return filled && left ? State::Partial : State::Unknown;
      case ITapTrade::TAPI_ORDER_STATE_FINISHED: return !left ? State::Filled : State::Unknown;
      case ITapTrade::TAPI_ORDER_STATE_CANCELING:
        return left ? State::CancelPending : State::Unknown;
      case ITapTrade::TAPI_ORDER_STATE_CANCELED:
      case ITapTrade::TAPI_ORDER_STATE_LEFTDELETED:
        return left ? State::Cancelled : State::Unknown;
      default: return State::Unknown;
    }
  }

public:
  bool login(const Binding& b,const Login& l) {
    using offline::read;
    subscribed=false;
    ready_=b.vendor==vendor && b.valid() && !l.trade_error && !l.market_error &&
        !l.account_error && l.trade_ready==0 && l.market_ready &&
        read(l.trader.UserNo)==b.user.view() && read(l.market.UserNo)==b.user.view() &&
        calendar_date(read(l.trader.TradeDate))==b.scope.trading_day &&
        calendar_date(read(l.market.TradeDate))==b.scope.trading_day &&
        read(l.account.AccountNo)==b.investor.view() && b.cash_account==b.investor &&
        l.account.AccountState==ITapTrade::TAPI_ACCOUNT_STATE_NORMAL &&
        l.account.AccountTradeRight==ITapTrade::TAPI_ACCOUNT_TRADING_RIGHT_NORMAL;
    return ready_;
  }
  bool subscription(const Binding& b,bool enable) {
    auto& r=subscription_request;
    if (!ready_ || !address(b,r.Commodity) || !offline::put(r.ContractNo1,b.contract.view()))
      return false;
    r.CallOrPutFlag1=r.CallOrPutFlag2=::TAPI_CALLPUT_FLAG_NONE;
    subscribed=enable;
    return true;
  }
  // Both 'N' and 'Y' are nonzero bytes. Never coerce the native flag
  // to bool. Unknown flags invalidate the batch, including an empty tail.
  static Page response(Query kind,U connection,ITapTrade::TAPIUINT32 session,
                       ITapTrade::TAPIYNFLAG last,ITapTrade::TAPIINT32 error) {
    if (last!=ITapTrade::APIYNFLAG_YES && last!=ITapTrade::APIYNFLAG_NO)
      return {{kind,connection,session},false,-1};
    return {{kind,connection,session},last==ITapTrade::APIYNFLAG_YES,error};
  }
  bool request(const Binding& b,Query kind) {
    if (!ready_) return false;
    const auto scoped=[&](auto q) {
      if (!offline::put(q.AccountNo,b.investor.view())) return false;
      query_request=q;
      return true;
    };
    switch (kind) {
      case Query::Instrument: {
        ITapTrade::TapAPICommodity q{};
        if (!address(b,q)) return false;
        query_request=q;
        return true;
      }
      case Query::Funds: return scoped(ITapTrade::TapAPIFundReq{});
      case Query::Position: return scoped(ITapTrade::TapAPIPositionQryReq{});
      case Query::Order: {
        ITapTrade::TapAPIOrderQryReq q{};
        if (!address(b,q)) return false;
        q.OrderQryType=ITapTrade::TAPI_ORDER_QRY_TYPE_ALL;
        return scoped(q);
      }
      case Query::Trade: {
        ITapTrade::TapAPIFillQryReq q{};
        if (!address(b,q) || !offline::put(q.ContractNo,b.contract.view())) return false;
        q.CallOrPutFlag=ITapTrade::TAPI_CALLPUT_FLAG_NONE;
        return scoped(q);
      }
    }
    return false;
  }
  bool insert(const Binding& b,const Submit& s) {
    auto& x=input;
    x={};
    const auto& p=s.command.plan;
    if (!ready_ || !encode(s.offset) || s.command.kind!=MemoryRouteKindV1::Submit ||
        !valid_memory_route_fact_v1(s.command,b.scope,0,0) || p.lots>UINT32_MAX ||
        p.limit_price_ticks>1'000'000'000 || !address(b,x) ||
        !offline::put(x.AccountNo,b.investor.view()) || !offline::put(x.ContractNo,b.contract.view()) ||
        !offline::put(x.RefString,s.reference.view())) return false;
    x.OrderType=ITapTrade::TAPI_ORDER_TYPE_LIMIT;
    x.OrderSource=ITapTrade::TAPI_ORDER_SOURCE_PROGRAM;
    x.TimeInForce=ITapTrade::TAPI_ORDER_TIMEINFORCE_GFD;
    x.OrderSide=p.side==Side::Buy ? ITapTrade::TAPI_SIDE_BUY : ITapTrade::TAPI_SIDE_SELL;
    x.PositionEffect=encode(s.offset);
    x.HedgeFlag=ITapTrade::TAPI_HEDGEFLAG_T;
    x.AddOneIsValid=ITapTrade::APIYNFLAG_NO;
    x.OrderPrice=decimal(b.reference.instrument.price_tick)*p.limit_price_ticks;
    x.OrderQty=static_cast<ITapTrade::TAPIUINT32>(p.lots);
    return true;
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    auto& x=action;
    x={};
    if (!ready_ || c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0) || !o.server ||
        !offline::put(x.OrderNo,o.system.view()) || !offline::put(x.RefString,o.reference.view()))
      return false;
    x.ServerFlag=o.server;
    return true;
  }
  std::optional<Book> decode(const Binding& b,const Depth& r) const {
    // DateTimeStamp is wall time, not a trading-day key for overnight sessions.
    if (!ready_ || !product(b,r.Contract.Commodity) || !single(b,r.Contract) ||
        offline::read(r.CurrencyNo)!=b.reference.currency.code || r.TradingState!='3' ||
        !timestamp(b,offline::read(r.DateTimeStamp)) || !r.QBidQty[0] || !r.QAskQty[0] ||
        !ticks(b,r.QBidPrice[0]) || !ticks(b,r.QAskPrice[0]) ||
        r.QBidPrice[0]>=r.QAskPrice[0]) return {};
    return Book{r.QBidPrice[0],r.QAskPrice[0],r.QBidQty[0],r.QAskQty[0]};
  }
  std::optional<Instrument> decode(const Binding& b,const NativeInstrument& r) const {
    const auto& i=b.reference.instrument;
    const auto& p=r.commodity;
    const auto& c=r.contract;
    if (!ready_ || !product(b,p) || !product(b,c) || !single(b,c) || !r.tradable ||
        c.ContractType!=ITapTrade::TAPI_CONTRACT_TYPE_TRADEQUOTE ||
        offline::read(p.CurrencyGroupNo)!=b.currency_group.view() ||
        offline::read(p.TradeCurrency)!=b.reference.currency.code ||
        p.CommodityTickSize!=decimal(i.price_tick) || p.ContractSize!=decimal(i.contract_multiplier) ||
        (c.ContractSize!=0 && c.ContractSize!=decimal(i.contract_multiplier)) ||
        (p.OpenCloseMode!=ITapTrade::TAPI_CLOSE_MODE_OPENCOVER &&
         p.OpenCloseMode!=ITapTrade::TAPI_CLOSE_MODE_CLOSETODAY)) return {};
    return Instrument{i.price_tick,i.contract_multiplier,*r.tradable,p.OpenCloseMode};
  }
  std::optional<Funds> decode(const Binding& b,const NativeFunds& r) const {
    using offline::read;
    if (!ready_ || read(r.AccountNo)!=b.investor.view() ||
        read(r.CurrencyGroupNo)!=b.currency_group.view() ||
        read(r.CurrencyNo)!=b.reference.currency.code) return {};
    auto balance=money(b,r.Balance),available=money(b,r.Available);
    Funds f{};
    f.equity=money(b,r.Equity);
    f.margin=money(b,r.AccountIntialMargin);
    f.frozen_margin=money(b,r.FrozenDeposit);
    f.frozen_total=money(b,r.FrozenFund);
    f.frozen_fee=money(b,r.FrozenFee);
    f.commission=money(b,r.AccountFee);
    if (!balance || !available || !f.equity || !f.margin || !f.frozen_margin ||
        !f.frozen_total || !f.frozen_fee || !f.commission || *f.margin<0 ||
        *f.frozen_margin<0 || *f.frozen_total<0 || *f.frozen_fee<0) return {};
    f.currency=Id(read(r.CurrencyNo));
    f.group=Id(read(r.CurrencyGroupNo));
    f.balance=*balance;
    f.available=*available;
    return f;
  }
  std::optional<Position> decode(const Binding& b,const NativePosition& r) const {
    using offline::read;
    auto dir=side(r.MatchSide);
    if (!ready_ || !account(b,r) || !dir || r.HedgeFlag!=ITapTrade::TAPI_HEDGEFLAG_T ||
        read(r.CommodityCurrencyGroup)!=b.currency_group.view() ||
        read(r.CommodityCurrency)!=b.reference.currency.code || read(r.PositionNo).empty() ||
        (r.IsHistory!=ITapTrade::APIYNFLAG_YES && r.IsHistory!=ITapTrade::APIYNFLAG_NO)) return {};
    // A position detail does not establish opening inventory or frozen quantities.
    return Position{*dir==Side::Buy ? Direction::Long : Direction::Short,r.PositionQty,
        r.IsHistory==ITapTrade::APIYNFLAG_YES ? 0U : r.PositionQty,{},{},{},
        Id(read(r.PositionNo)),r.IsHistory};
  }
  std::optional<Order> decode(const Binding& b,const NativeOrder& r) const {
    using offline::read;
    auto dir=side(r.OrderSide);
    auto effect=offset(r.PositionEffect);
    auto limit=ticks(b,r.OrderPrice);
    if (!ready_ || !account(b,r) || read(r.RefString).empty() ||
        read(r.OrderInsertUserNo)!=b.user.view() || !dir || !limit || effect==Offset::Unknown ||
        r.OrderType!=ITapTrade::TAPI_ORDER_TYPE_LIMIT ||
        r.OrderSource!=ITapTrade::TAPI_ORDER_SOURCE_PROGRAM ||
        r.TimeInForce!=ITapTrade::TAPI_ORDER_TIMEINFORCE_GFD ||
        r.HedgeFlag!=ITapTrade::TAPI_HEDGEFLAG_T || r.ContractNo2[0] || r.StrikePrice2[0] ||
        r.CallOrPutFlag2!=ITapTrade::TAPI_CALLPUT_FLAG_NONE ||
        r.IsDeleted!=ITapTrade::APIYNFLAG_NO || r.IsAddOne!=ITapTrade::APIYNFLAG_NO ||
        r.IsBackInput!=ITapTrade::APIYNFLAG_NO || r.AddOneIsValid!=ITapTrade::APIYNFLAG_NO ||
        !r.OrderQty || r.OrderMatchQty>r.OrderQty || r.OrderMatchQty2) return {};
    const auto status=state(r);
    const auto sys=read(r.OrderNo);
    if (status==State::Unknown || (!sys.empty() && !r.ServerFlag) ||
        (sys.empty() && (r.OrderNo[0] || (status!=State::Pending && status!=State::Rejected))))
      return {};
    return Order{Id(read(r.RefString)),Id(sys),r.ServerFlag,*dir,effect,status,*limit,
                 r.OrderQty,r.OrderMatchQty,0,0,r.OrderState,0};
  }
  std::optional<Trade> decode(const Binding& b,const NativeTrade& r) const {
    using offline::read;
    auto dir=side(r.MatchSide);
    auto effect=offset(r.PositionEffect);
    auto price=ticks(b,r.MatchPrice);
    if (!ready_ || !account(b,r) || !r.ServerFlag || read(r.OrderNo).empty() ||
        read(r.MatchNo).empty() || !dir || !price || effect==Offset::Unknown || !r.MatchQty ||
        r.MatchSource!=ITapTrade::TAPI_MATCH_SOURCE_PROGRAM ||
        r.IsDeleted!=ITapTrade::APIYNFLAG_NO || r.IsAddOne!=ITapTrade::APIYNFLAG_NO) return {};
    // Fill rows have no client reference. Match only by server and order number.
    return Trade{{},Id(read(r.OrderNo)),Id(read(r.MatchNo)),r.ServerFlag,*dir,effect,*price,r.MatchQty};
  }
};
}
