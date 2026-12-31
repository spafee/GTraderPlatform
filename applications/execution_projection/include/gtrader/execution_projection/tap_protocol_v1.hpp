#pragma once
#include <gtrader/execution_projection/counter_native_events_v1.hpp>
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <algorithm>
#include <cstring>
#include <iTapTradeAPIDataType.h>
#include <TapQuoteAPIDataType.h>

namespace gtrader::execution_projection::counter {

// A TAP query returns a new SDK sessionID through an output parameter.
// This table belongs to the account driver and is discarded on reconnect.
// The four account snapshots subscribe to subsequent notifications. Only
// the consumer of a successful final page may acknowledge the snapshot.
class TapQueryMapV1 {
  enum class Status { Empty,Collecting,Last,Complete,Failed };
  struct Entry {
    Request request{};
    ITapTrade::TAPIUINT32 native{};
    Status status{};
  };
  std::array<Entry,5> entries_{};
  const U connection_;
  const Id user_,account_;
  const U tenant_,account_id_,day_;
  runtime::FixedIndexV1<1> seen_;
  U last_request_{};
  static bool supported(Query kind) {
    return kind>=Query::Instrument && kind<=Query::Trade;
  }
public:
  TapQueryMapV1(const Binding& b,U connection,std::size_t budget=5)
      :connection_(b.vendor==Vendor::Tap && b.valid() ? connection : 0),
       user_(b.user),account_(b.investor),tenant_(b.scope.tenant_id),account_id_(b.scope.account_id),
       day_(b.scope.trading_day),seen_(budget) {}
  bool bound(const Binding& b,U connection) const {
    return connection_ && connection==connection_ && b.vendor==Vendor::Tap && b.user==user_ &&
           b.investor==account_ && b.cash_account==account_ && b.scope.tenant_id==tenant_ &&
           b.scope.account_id==account_id_ && b.scope.trading_day==day_;
  }
  bool record(Request r,ITapTrade::TAPIUINT32 native) {
    if (!connection_ || r.connection!=connection_ || !native || r.id<=last_request_ ||
        !supported(r.kind)) return false;
    auto& entry=entries_[std::size_t(r.kind)];
    if (entry.status!=Status::Empty &&
        (r.kind!=Query::Instrument || entry.status==Status::Collecting ||
         entry.status==Status::Last)) return false;
    for (const auto& previous:entries_)
      if (previous.status==Status::Collecting || previous.status==Status::Last) return false;
    if (!seen_.insert({native},std::size_t(r.kind))) return false;
    entry={r,native,Status::Collecting};
    last_request_=r.id;
    return true;
  }
  Page response(Query kind,U connection,ITapTrade::TAPIUINT32 native,
                ITapTrade::TAPIYNFLAG last,ITapTrade::TAPIINT32 error) {
    if (!supported(kind) || connection!=connection_) return {{kind,connection,0},false,-1};
    auto& entry=entries_[std::size_t(kind)];
    if (entry.status!=Status::Collecting || entry.native!=native)
      return {{kind,connection,0},false,-1};
    // 'N' and 'Y' are both nonzero. Invalid flags never complete a batch.
    if (last!=ITapTrade::APIYNFLAG_YES && last!=ITapTrade::APIYNFLAG_NO) error=-1;
    if (error) entry.status=Status::Failed;
    else if (last==ITapTrade::APIYNFLAG_YES) entry.status=Status::Last;
    return {entry.request,entry.status==Status::Last,error};
  }
  bool confirm(Page delivered) {
    if (!delivered.last || delivered.error || !supported(delivered.request.kind)) return false;
    auto& entry=entries_[std::size_t(delivered.request.kind)];
    if (entry.status!=Status::Last || entry.request!=delivered.request) return false;
    entry.status=Status::Complete;
    return true;
  }
  bool subscribed(U connection,Query kind) const {
    return connection==connection_ && supported(kind) && kind!=Query::Instrument &&
           entries_[std::size_t(kind)].status==Status::Complete;
  }
};

// The offline owner pins an independent, contract-level authority at login.
// A bare exchange/commodity notification cannot supply this evidence.
struct TapQuoteAuthorityV1 {
  Id source;
  U max_age_ns{};
};

struct TapQuoteStateV1 {
  Id authority;
  Scope scope{};
  contracts::TradingDayV1 day{};
  Id exchange,product,contract,quote_timestamp;
  Clock quote_clock{};
  U observed_ns{},valid_until_ns{};
  char state{};
  U now_ns{};
};

// Offshore TAP uses separate trade and quote SDKs. Login identifies the
// user and trade date, not the investment account or the right to send.
struct TapProtocol {
  static constexpr Vendor vendor=Vendor::Tap;
  struct Depth: ::TapAPIQuoteWhole {
    std::optional<TapQuoteStateV1> state_evidence;
    Depth(): ::TapAPIQuoteWhole{} {}
    Depth(const ::TapAPIQuoteWhole& native): ::TapAPIQuoteWhole(native) {}
  };
  using NativeOrder=ITapTrade::TapAPIOrderInfo;
  struct NativeAmend {
    U id{}; // Owner-resolved from this connection's unique AmendOrder sessionID.
    ITapTrade::TAPIORDERACT action{};
    NativeOrder order{}; // Complete order evidence, independent of the action result.
    int error{};
  };
  using NativeTrade=ITapTrade::TapAPIFillInfo;
  using NativePosition=ITapTrade::TapAPIPositionInfo;
  using NativeFunds=ITapTrade::TapAPIFundData;
  struct NativeInstrument {
    ITapTrade::TapAPICommodityInfo commodity{};
    ITapTrade::TapAPITradeContractInfo contract{};
    // A contract type alone does not establish trading availability.
    std::optional<bool> tradable;
  };
  // Optional cold-path transcript for a preconfigured offshore simulator.
  // The driver supplies the expected market identity before dispatch, correlates
  // one calendar response and selects one unambiguous trade-side instrument.
  struct Simulator {
    Binding binding;
    U connection{};
    Id market_user;
    ITapTrade::TAPIUINT32 calendar_request{},calendar_reply{};
    std::optional<int> calendar_error;
    ITapTrade::TapAPITradingCalendarQryRsp calendar{};
    NativeInstrument instrument{};
  };
  struct Login {
    ITapTrade::TapAPITradeLoginRspInfo trader{};
    ::TapAPIQuotLoginRspInfo market{};
    ITapTrade::TapAPIAccountInfo account{};
    int trade_error{},market_error{},account_error{};
    std::optional<int> trade_ready; // OnAPIReady(errorCode)
    bool market_ready{};            // OnAPIReady()
    TapQuoteAuthorityV1 quote_authority{};
    std::optional<Simulator> simulator;
  };
  ::TapAPIContract subscription_request{};
  bool subscribed{};
  std::variant<std::monostate,ITapTrade::TapAPICommodity,ITapTrade::TapAPIFundReq,
      ITapTrade::TapAPIPositionQryReq,ITapTrade::TapAPIOrderQryReq,
      ITapTrade::TapAPIFillQryReq> query_request;
  ITapTrade::TapAPINewOrder input{};
  ITapTrade::TapAPIAmendOrder amendment{};
  ITapTrade::TapAPIOrderCancelReq action{};
  NativeActionRequest outgoing_action{};

private:
  bool ready_{};
  struct QuoteSession {
    TapQuoteAuthorityV1 authority;
    U connection{};
    Scope scope{};
    contracts::TradingDayV1 day{};
    Id exchange,product,contract;
  } quote_session_;
  std::optional<Binding> simulator_;
  static bool same_binding(const Binding& a,const Binding& b) {
    return a.vendor==b.vendor && a.scope==b.scope && a.reference==b.reference &&
        a.user==b.user && a.broker==b.broker && a.investor==b.investor &&
        a.cash_account==b.cash_account && a.currency_group==b.currency_group &&
        a.exchange==b.exchange && a.product==b.product && a.contract==b.contract;
  }
  static bool blank(const auto& field) {
    return std::all_of(std::begin(field),std::end(field),[](char v){return v==0;});
  }
  bool continuous(const Binding& b,const Depth& r,Clock c) const {
    // Only a NUL byte is missing. Never override a halt, an unknown code
    // or conflicting status from another source, even on a healthy book.
    if (r.TradingState && r.TradingState!='3') return false;
    // A stand-alone native state cannot supply the missing market day.
    if (!r.state_evidence) return !simulator_ && r.TradingState=='3';
    if (simulator_ && !same_binding(*simulator_,b)) return false;
    const auto& e=*r.state_evidence;
    const auto& s=quote_session_;
    const auto& q=e.quote_clock;
    return subscribed && b.vendor==vendor && s.authority.source && s.authority.max_age_ns &&
        e.authority==s.authority.source && e.state=='3' &&
        e.scope==s.scope && e.scope==b.scope && e.day==s.day && e.day==b.day() &&
        e.exchange==s.exchange && e.product==s.product && e.contract==s.contract &&
        e.exchange==b.exchange && e.product==b.product && e.contract==b.contract &&
        e.quote_timestamp.view()==offline::read(r.DateTimeStamp) &&
        c.connection && c.connection==s.connection && c.connection==q.connection &&
        c.sequence && c.sequence==q.sequence && c.exchange_ns==q.exchange_ns &&
        c.receive_ns==q.receive_ns && e.observed_ns && e.observed_ns<=c.exchange_ns &&
        c.exchange_ns<=c.receive_ns && c.receive_ns<=e.now_ns && e.now_ns<e.valid_until_ns &&
        e.now_ns-e.observed_ns<=s.authority.max_age_ns;
  }
  std::array<bool,5> queried_{};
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
  static bool market_login(const Binding& b,const Login& l,U connection) {
    using offline::read;
    const auto day=b.scope.trading_day;
    if (!l.simulator)
      return read(l.market.UserNo)==b.user.view() && calendar_date(read(l.market.TradeDate))==day;
    const auto& s=*l.simulator;
    const auto previous=read(s.calendar.LastSettlementDate);
    const auto settled=read(l.trader.LastSettleTime);
    return connection && s.connection==connection && same_binding(s.binding,b) &&
        l.quote_authority.source && l.quote_authority.max_age_ns &&
        s.market_user && read(l.market.UserNo)==s.market_user.view() &&
        (blank(l.market.TradeDate) || calendar_date(read(l.market.TradeDate))==day) &&
        s.calendar_request && s.calendar_request==s.calendar_reply && s.calendar_error==0 &&
        calendar_date(read(s.calendar.CurrTradeDate))==day &&
        calendar_date(previous)<day && settled.substr(0,10)==previous &&
        timestamp(b,settled,false);
  }
  static bool timestamp(const Binding& b,Text value,bool millis=true) {
    if (value.size()!=(millis ? 23U : 19U) || value[10]!=' ' || value[13]!=':' ||
        value[16]!=':' || (millis && value[19]!='.')) return false;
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
      case Offset::Net: return ITapTrade::TAPI_PositionEffect_NONE;
      case Offset::Open: return ITapTrade::TAPI_PositionEffect_OPEN;
      case Offset::Close: return ITapTrade::TAPI_PositionEffect_COVER;
      case Offset::CloseToday: return ITapTrade::TAPI_PositionEffect_COVER_TODAY;
      default: return 0;
    }
  }
  static Offset offset(char code) {
    switch (code) {
      case ITapTrade::TAPI_PositionEffect_NONE: return Offset::Net;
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
  // The trade commodity, not the account or the quote SDK, selects the
  // native effect alphabet. A non-designated order remains Net on every row.
  static bool accepts(char mode,Offset offset) {
    switch (mode) {
      case ITapTrade::TAPI_CLOSE_MODE_NONE: return offset==Offset::Net;
      case ITapTrade::TAPI_CLOSE_MODE_CLOSETODAY:
        if (offset==Offset::CloseToday) return true;
        [[fallthrough]];
      case ITapTrade::TAPI_CLOSE_MODE_OPENCOVER:
        return offset==Offset::Open || offset==Offset::Close;
      default: return false;
    }
  }
  static bool supports(const Instrument& instrument,Offset offset) {
    return instrument.tradable && accepts(instrument.native_close_mode,offset);
  }

  bool login(const Binding& b,const Login& l,U connection=0) {
    using offline::read;
    subscribed=false;
    simulator_.reset();
    quote_session_={l.quote_authority,connection,b.scope,b.day(),b.exchange,b.product,b.contract};
    queried_={};
    input={};
    amendment={};
    action={};
    query_request=std::monostate{};
    outgoing_action={};
    ready_=b.vendor==vendor && b.valid() && !l.trade_error && !l.market_error &&
        !l.account_error && l.trade_ready==0 && l.market_ready &&
        read(l.trader.UserNo)==b.user.view() && market_login(b,l,connection) &&
        calendar_date(read(l.trader.TradeDate))==b.scope.trading_day &&
        read(l.account.AccountNo)==b.investor.view() && b.cash_account==b.investor &&
        l.account.AccountState==ITapTrade::TAPI_ACCOUNT_STATE_NORMAL &&
        l.account.AccountTradeRight==ITapTrade::TAPI_ACCOUNT_TRADING_RIGHT_NORMAL;
    if (ready_ && l.simulator) {
      const auto validated=decode(b,l.simulator->instrument);
      ready_=validated && validated->tradable;
      if (ready_) simulator_=b;
    }
    return ready_;
  }
  bool subscription(const Binding& b,bool enable) {
    auto& r=subscription_request;
    if (!ready_ || (simulator_ && !same_binding(*simulator_,b)) || !address(b,r.Commodity) || !offline::put(r.ContractNo1,b.contract.view()))
      return false;
    r.CallOrPutFlag1=r.CallOrPutFlag2=::TAPI_CALLPUT_FLAG_NONE;
    subscribed=enable;
    return true;
  }
  bool request(const Binding& b,Query kind) {
    query_request=std::monostate{};
    if (!ready_ || kind<Query::Instrument || kind>Query::Trade ||
        queried_[std::size_t(kind)]) return false;
    const auto scoped=[&](auto q) {
      if (!offline::put(q.AccountNo,b.investor.view())) return false;
      query_request=q;
      queried_[std::size_t(kind)]=true;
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
private:
  static bool terms(const Binding& b,ITapTrade::TapAPINewOrder& x,const Id& ref,
                    Side direction,Offset effect,U lots,Amount price) {
    x={};
    if (!encode(effect) || lots>UINT32_MAX || price>1'000'000'000 || !address(b,x) ||
        !offline::put(x.AccountNo,b.investor.view()) || !offline::put(x.ContractNo,b.contract.view()) ||
        !offline::put(x.RefString,ref.view())) return false;
    x.OrderType=ITapTrade::TAPI_ORDER_TYPE_LIMIT;
    x.OrderSource=ITapTrade::TAPI_ORDER_SOURCE_PROGRAM;
    x.TimeInForce=ITapTrade::TAPI_ORDER_TIMEINFORCE_GFD;
    x.OrderSide=direction==Side::Buy ? ITapTrade::TAPI_SIDE_BUY : ITapTrade::TAPI_SIDE_SELL;
    x.PositionEffect=encode(effect);
    x.HedgeFlag=ITapTrade::TAPI_HEDGEFLAG_T;
    x.AddOneIsValid=ITapTrade::APIYNFLAG_NO;
    x.OrderPrice=decimal(b.reference.instrument.price_tick)*price;
    x.OrderQty=static_cast<ITapTrade::TAPIUINT32>(lots);
    return true;
  }
public:
  bool insert(const Binding& b,const Submit& s) {
    outgoing_action={};
    input={};
    const auto& p=s.command.plan;
    if (!ready_ || s.command.kind!=MemoryRouteKindV1::Submit ||
        !valid_memory_route_fact_v1(s.command,b.scope,0,0) ||
        !terms(b,input,s.reference,p.side,s.offset,p.lots,p.limit_price_ticks)) return false;
    outgoing_action=NativeActionRequest::issued(b,s.command,s.reference,s.offset);
    return true;
  }
  bool amend(const Binding& b,const AmendCommand& c) {
    return amend_if(b,c,[]{return true;});
  }
  template<class Commit>
  bool amend_if(const Binding& b,const AmendCommand& c,Commit commit) {
    amendment={};
    outgoing_action={};
    const auto& o=c.current;
    ITapTrade::TapAPIAmendOrder change{};
    if (!ready_ || b.vendor!=vendor || b.cash_account!=b.investor || !valid_amend_command(c) ||
        !o.server || c.reference!=o.reference || o.lots>UINT32_MAX ||
        !offline::put(change.OrderNo,o.system.view()) ||
        !terms(b,change.ReqData,o.reference,o.side,o.offset,c.lots,c.limit_ticks) ||
        ticks(b,change.ReqData.OrderPrice)!=c.limit_ticks) return false;
    change.ServerFlag=o.server;
    if (!commit()) return false;
    amendment=change;
    return true;
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    outgoing_action={};
    auto& x=action;
    x={};
    if (!ready_ || c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0) || !o.server ||
        !offline::put(x.OrderNo,o.system.view()) || !offline::put(x.RefString,o.reference.view()))
      return false;
    x.ServerFlag=o.server;
    outgoing_action=NativeActionRequest::issued(b,c.command,o.reference,o.offset,o.system,o.server);
    return true;
  }
  // OnRspOrderAction may provide only sessionID and errorCode. Reject
  // conflicting identity evidence even if the session alone would match.
  static std::optional<NativeActionError> action_error(const NativeActionMapV1& map,
      U connection,ITapTrade::TAPIUINT32 session,ITapTrade::TAPIINT32 error,
      const ITapTrade::TapAPIOrderActionRsp* response) {
    using offline::read;
    const auto* req=map.find(connection,session);
    if (!req || req->vendor!=vendor || !error) return {};
    if (response) {
      const bool insert=req->kind==MemoryRouteKindV1::Submit;
      if (response->ActionType!=(insert ? ITapTrade::APIORDER_INSERT :
                                         ITapTrade::APIORDER_DELETE)) return {};
      if (auto* row=response->OrderInfo) {
        const auto& b=map.binding();
        if (!account(b,*row) || read(row->RefString)!=req->reference.view() ||
            read(row->OrderInsertUserNo)!=b.user.view() || row->ContractNo2[0] ||
            side(row->OrderSide)!=req->side || offset(row->PositionEffect)!=req->offset ||
            row->OrderQty!=req->lots || ticks(b,row->OrderPrice)!=req->limit_ticks ||
            (row->ErrorCode && (error<0 || row->ErrorCode!=ITapTrade::TAPIUINT32(error)))) return {};
        if (!insert && (row->ServerFlag!=req->server || read(row->OrderNo)!=req->system.view()))
          return {};
      }
    }
    return req->failure(connection,error);
  }
  // Called only after continuous() validated the quote. Bound the
  // remaining lifetime before adding it, even for an unlimited max age.
  U submit_through(const TapQuoteStateV1& e) const {
    const auto remaining=quote_session_.authority.max_age_ns-(e.now_ns-e.observed_ns);
    return e.now_ns+std::min(remaining,e.valid_until_ns-e.now_ns-1);
  }
  // The receive-time proof alone cannot authorize a delayed evaluation.
  static bool quote_time_valid(const Depth& r,U now) {
    return !r.state_evidence || r.state_evidence->now_ns==now;
  }
  std::optional<Book> decode(const Binding& b,const Depth& r,Clock c={}) const {
    // DateTimeStamp is wall time, not a trading-day key for overnight sessions.
    if (!ready_ || !product(b,r.Contract.Commodity) || !single(b,r.Contract) ||
        (offline::read(r.CurrencyNo)!=b.reference.currency.code &&
         !(simulator_ && blank(r.CurrencyNo))) || !continuous(b,r,c) ||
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
        (p.OpenCloseMode!=ITapTrade::TAPI_CLOSE_MODE_NONE &&
         p.OpenCloseMode!=ITapTrade::TAPI_CLOSE_MODE_OPENCOVER &&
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
  // Funds and positions are account-wide. The driver selects the binding
  // for each row before paging, delivering the final marker to every
  // destination even when its own result is empty. Unknown identities
  // invalidate the batch. Another currency or contract is not corruption.
  enum class Route { Local,OtherBinding,Invalid };
  Route route(const Binding& b,const NativeFunds& r) const {
    using offline::read;
    if (!ready_ || read(r.AccountNo)!=b.investor.view() ||
        read(r.CurrencyGroupNo).empty() || read(r.CurrencyNo).empty()) return Route::Invalid;
    if (read(r.CurrencyGroupNo)!=b.currency_group.view() ||
        read(r.CurrencyNo)!=b.reference.currency.code) return Route::OtherBinding;
    return decode(b,r) ? Route::Local : Route::Invalid;
  }
  Route route(const Binding& b,const NativePosition& r) const {
    using offline::read;
    if (!ready_ || read(r.AccountNo)!=b.investor.view() || read(r.ExchangeNo).empty() ||
        !r.CommodityType || read(r.CommodityNo).empty() || read(r.ContractNo).empty())
      return Route::Invalid;
    if (!product(b,r) || read(r.ContractNo)!=b.contract.view()) return Route::OtherBinding;
    return decode(b,r) ? Route::Local : Route::Invalid;
  }
  // Notifications never carry a synthetic request or final flag. If
  // interleaved with the initial snapshot, retain for reconciliation.
  std::optional<Funds> update(const TapQueryMapV1& ids,const Binding& b,U connection,
                              const NativeFunds& r) const {
    if (!ids.bound(b,connection) || !ids.subscribed(connection,Query::Funds)) return {};
    return decode(b,r);
  }
  std::optional<Position> update(const TapQueryMapV1& ids,const Binding& b,U connection,
                                 const NativePosition& r) const {
    if (!ids.bound(b,connection) || !ids.subscribed(connection,Query::Position)) return {};
    return decode(b,r);
  }
private:
  std::optional<Order> order(const Binding& b,const NativeOrder& r,bool modifying) const {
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
    const auto status=modifying && r.OrderState==ITapTrade::TAPI_ORDER_STATE_MODIFYING &&
        !r.ErrorCode && r.OrderMatchQty<r.OrderQty ? State::Pending : state(r);
    const auto sys=read(r.OrderNo);
    if (status==State::Unknown || (!sys.empty() && !r.ServerFlag) ||
        (sys.empty() && (r.OrderNo[0] || (status!=State::Pending && status!=State::Rejected))))
      return {};
    return Order{Id(read(r.RefString)),Id(sys),r.ServerFlag,*dir,effect,status,*limit,
                 r.OrderQty,r.OrderMatchQty,0,0,r.OrderState,0};
  }
public:
  std::optional<Order> decode(const Binding& b,const NativeOrder& r) const {
    return order(b,r,false);
  }
  std::optional<AmendReport> decode_amend(const Binding& b,const NativeAmend& r) const {
    if (!r.id || b.vendor!=vendor || r.action!=ITapTrade::APIORDER_MODIFY) return {};
    const auto o=order(b,r.order,true);
    if (!o || !o->system || !o->server) return {};
    const bool working=o->state==State::Working || o->state==State::Partial;
    AmendState status{};
    if (r.error) {
      if (!working) return {};
      status=AmendState::Rejected;
    } else if (r.order.OrderState==ITapTrade::TAPI_ORDER_STATE_MODIFYING)
      status=AmendState::Pending;
    else if (working || o->state==State::Filled) status=AmendState::Accepted;
    else return {};
    return AmendReport{r.id,o->reference,o->reference,o->system,o->server,status,
                       o->lots,o->filled,o->limit_ticks,r.error,{},o->side,o->offset};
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
