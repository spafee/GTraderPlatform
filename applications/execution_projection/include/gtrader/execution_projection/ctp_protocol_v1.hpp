#pragma once
#include <gtrader/execution_projection/counter_native_events_v1.hpp>
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <ThostFtdcUserApiStruct.h>
#include <charconv>
#include <type_traits>

namespace gtrader::execution_projection::counter {

// Value-only CTP protocol for an isolated, bound futures account. Never
// instantiates a trader/market API or acquires the right to send an order.
struct CtpProtocol {
  static constexpr Vendor vendor=Vendor::Ctp;
  using Depth=CThostFtdcDepthMarketDataField;
  using NativeOrder=CThostFtdcOrderField;
  struct NativeAmend {
    // OrderActionRef from the driver's exact ReqOrderAction correlation.
    // A plain OnRtnOrder or its original insert RequestID is insufficient.
    int action_ref{};
    NativeOrder order{};
    int error{};
  };
  using NativeTrade=CThostFtdcTradeField;
  using NativePosition=CThostFtdcInvestorPositionField;
  using NativeFunds=CThostFtdcTradingAccountField;
  using NativeInstrument=CThostFtdcInstrumentField;
  using NativeSettlement=CThostFtdcSettlementInfoConfirmField;

  // Only a single-instrument, same-account simulator profile can correlate
  // missing market and order fields. Retain raw responses without rewriting.
  struct BoundMarket {
    Scope scope;
    Id user,exchange,product,contract;
    contracts::MarketReferenceV1 reference;
    bool matches(const Binding& b) const {
      return b.vendor==vendor && b.broker.view()=="9999" && b.scope==scope &&
          b.user==user && b.investor==user && b.cash_account==user &&
          b.reference.currency.code=="CNY" && b.exchange==exchange &&
          b.product==product && b.contract==contract && b.reference==reference;
    }
  };
  // Explicit offline SimNow profile. Own the requests and SDK rows separately.
  // The SDK does not echo the front/session on either query. The callback owner
  // must retain those values and the connection generation from dispatch.
  class SimNowQueries {
    template<class Row> struct Reply {
      int request{};
      std::optional<Row> row;
      bool complete{};
    };
    Scope scope_;
    contracts::CurrencyV1 currency_;
    Id user_,account_;
    U connection_;
    int front_,session_;
    CThostFtdcQrySettlementInfoConfirmField settlement_query_{};
    CThostFtdcQryTradingAccountField funds_query_{};
    Reply<NativeSettlement> settlement_{};
    Reply<NativeFunds> funds_{};
    bool failed_{};
    BoundMarket requested_;
    bool market_verified_{};

    template<class Row>
    bool accept(Reply<Row>& reply,U connection,int front,int session,int request,
                const Row* row,const CThostFtdcRspInfoField* info,bool last) {
      if (failed_ || connection!=connection_ || front!=front_ || session!=session_ ||
          request!=reply.request || (info && info->ErrorID) || reply.complete ||
          (row && reply.row) || (!row && (!last || !reply.row))) {
        failed_=true;
        return false;
      }
      if (row) reply.row=*row;
      reply.complete=last;
      return true;
    }
  public:
    SimNowQueries(const Binding& b,const CThostFtdcRspUserLoginField& trader,
                  U connection,int settlement_request,int funds_request,bool futures_only=false)
        :scope_(b.scope),currency_(b.reference.currency),user_(b.user),account_(b.cash_account),
         connection_(connection),front_(trader.FrontID),session_(trader.SessionID),
         requested_{b.scope,b.user,b.exchange,b.product,b.contract,b.reference} {
      // An account/currency-filtered query cannot establish uniqueness.
      if (futures_only) funds_query_.BizType=THOST_FTDC_BZTP_Future;
      settlement_.request=settlement_request;
      funds_.request=funds_request;
      failed_=!b.valid() || b.vendor!=vendor || b.reference.currency.code!="CNY" ||
          !connection || !front_ || !session_ || settlement_request<=0 || funds_request<=0 ||
          settlement_request==funds_request || !day(b,offline::read(trader.TradingDay)) ||
          offline::read(trader.UserID)!=user_.view() || offline::read(trader.BrokerID)!=b.broker.view() ||
          !owner(b,settlement_query_) || !owner(b,funds_query_);
    }
    // Called once by the session owner after a successful market login,
    // unique instrument query and subscription acknowledgement.
    bool market(const Binding& b,U connection,Id broker,Id user,const NativeInstrument& instrument,
                const CThostFtdcSpecificInstrumentField& ack) {
      const auto product=CtpProtocol{}.decode(b,instrument);
      if (failed_ || market_verified_ || connection!=connection_ || !requested_.matches(b) ||
          !settlement_.complete || !funds_.complete || !product || !product->tradable ||
          broker!=b.broker || user!=user_ || offline::read(ack.InstrumentID)!=b.contract.view() ||
          funds_query_.BizType!=THOST_FTDC_BZTP_Future) {
        failed_=true;
        return false;
      }
      market_verified_=true;
      return true;
    }
    const BoundMarket* bound_market() const { return market_verified_ && !failed_ ? &requested_ : nullptr; }
    const auto& settlement_query() const { return settlement_query_; }
    const auto& funds_query() const { return funds_query_; }
    bool settlement(U connection,int front,int session,int request,const NativeSettlement* row,
                    const CThostFtdcRspInfoField* info,bool last) {
      return accept(settlement_,connection,front,session,request,row,info,last);
    }
    bool funds(U connection,int front,int session,int request,const NativeFunds* row,
               const CThostFtdcRspInfoField* info,bool last) {
      return accept(funds_,connection,front,session,request,row,info,last);
    }
    const NativeSettlement* confirmation() const {
      return settlement_.row ? &*settlement_.row : nullptr;
    }
    bool matches(const Binding& b,const CThostFtdcRspUserLoginField& trader,U connection) const {
      return !failed_ && (!market_verified_ || requested_.matches(b)) && connection==connection_ && trader.FrontID==front_ &&
          trader.SessionID==session_ && b.scope==scope_ && b.user==user_ &&
          b.cash_account==account_ && b.reference.currency==currency_ &&
          offline::read(funds_query_.BrokerID)==b.broker.view() &&
          offline::read(funds_query_.InvestorID)==b.investor.view() &&
          settlement_.complete && settlement_.row && funds_.complete && funds_.row;
    }
    const NativeFunds* account() const { return funds_.row ? &*funds_.row : nullptr; }
  };
  struct Login {
    CThostFtdcRspAuthenticateField authentication{};
    CThostFtdcRspUserLoginField trader{},market{};
    NativeSettlement settlement{};
    CThostFtdcRspInfoField auth_error{},trade_error{},market_error{},settlement_error{};
    std::optional<SimNowQueries> simnow;
  };
  CThostFtdcSpecificInstrumentField subscription_request{};
  bool subscribed{};
  std::variant<std::monostate,CThostFtdcQryInstrumentField,CThostFtdcQryTradingAccountField,
      CThostFtdcQryInvestorPositionField,CThostFtdcQryOrderField,CThostFtdcQryTradeField> query_request;
  CThostFtdcInputOrderField input{};
  CThostFtdcInputOrderActionField action{};
  CThostFtdcInputOrderActionField amendment{};
  NativeActionRequest outgoing_action{};

private:
  int front_{},session_{},action_sequence_{};
  std::optional<BoundMarket> bound_;
  static bool blank(const auto& field) {
    return std::all_of(std::begin(field),std::end(field),[](char c){return c==0;});
  }
  U maximum_{};
  static bool day(const Binding& b,Text d) {
    char buf[21]{};
    std::to_chars(buf,buf+20,b.scope.trading_day);
    return d.size()==8 && d==buf;
  }
  static bool time_valid(Text t) {
    return t.size()==8 && t[2]==':' && t[5]==':' &&
        t[0]>='0' && t[0]<='2' && t[1]>='0' && t[1]<=(t[0]=='2' ? '3' : '9') &&
        t[3]>='0' && t[3]<='5' && t[4]>='0' && t[4]<='9' &&
        t[6]>='0' && t[6]<='5' && t[7]>='0' && t[7]<='9';
  }
  static std::optional<U> reference(Text value) {
    U n{};
    if (value.empty() || value.size()>12) return {};
    auto end=value.data()+value.size();
    const auto parsed=std::from_chars(value.data(),end,n);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end) return {};
    return n;
  }
  static char encode(Offset offset) {
    switch (offset) {
      case Offset::Open: return THOST_FTDC_OF_Open;
      case Offset::Close: return THOST_FTDC_OF_Close;
      case Offset::CloseToday: return THOST_FTDC_OF_CloseToday;
      case Offset::CloseYesterday: return THOST_FTDC_OF_CloseYesterday;
      default: return 0;
    }
  }
  static Offset offset(char code) {
    switch (code) {
      case THOST_FTDC_OF_Open: return Offset::Open;
      case THOST_FTDC_OF_Close: return Offset::Close;
      case THOST_FTDC_OF_CloseToday: return Offset::CloseToday;
      case THOST_FTDC_OF_CloseYesterday: return Offset::CloseYesterday;
      default: return Offset::Unknown;
    }
  }
  static std::optional<Side> side(char code) {
    if (code==THOST_FTDC_D_Buy) return Side::Buy;
    if (code==THOST_FTDC_D_Sell) return Side::Sell;
    return {};
  }
  static bool contract(const Binding& b,const auto& row) {
    return offline::read(row.ExchangeID)==b.exchange.view() &&
        offline::read(row.InstrumentID)==b.contract.view();
  }
  static bool account(const Binding& b,const auto& row) {
    return day(b,offline::read(row.TradingDay)) && contract(b,row) &&
        offline::read(row.BrokerID)==b.broker.view() &&
        offline::read(row.InvestorID)==b.investor.view() && !row.InvestUnitID[0];
  }
  static bool address(const Binding& b,auto& row) {
    return offline::put(row.ExchangeID,b.exchange.view()) &&
        offline::put(row.InstrumentID,b.contract.view());
  }
  static bool owner(const Binding& b,auto& row) {
    return offline::put(row.BrokerID,b.broker.view()) &&
        offline::put(row.InvestorID,b.investor.view());
  }
  static State state(const NativeOrder& r,bool modifying) {
    const auto status=r.OrderStatus;
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_InsertRejected)
      return status==THOST_FTDC_OST_Canceled && !r.VolumeTraded ? State::Rejected : State::Unknown;
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_InsertSubmitted)
      return status==THOST_FTDC_OST_Unknown && !r.VolumeTraded ? State::Pending : State::Unknown;
    if (!modifying && r.OrderSubmitStatus!=THOST_FTDC_OSS_Accepted &&
        r.OrderSubmitStatus!=THOST_FTDC_OSS_CancelSubmitted) return State::Unknown;
    const auto remaining=r.VolumeTotalOriginal-r.VolumeTraded;
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_Accepted && status==THOST_FTDC_OST_Canceled)
      return remaining && (r.VolumeTotal==remaining || !r.VolumeTotal) ?
          State::Cancelled : State::Unknown;
    if (r.VolumeTotal!=remaining) return State::Unknown;
    if ((status==THOST_FTDC_OST_NoTradeQueueing && !r.VolumeTraded) ||
        (status==THOST_FTDC_OST_PartTradedQueueing && r.VolumeTraded && remaining)) {
      if (r.OrderSubmitStatus==THOST_FTDC_OSS_CancelSubmitted) return State::CancelPending;
      return r.VolumeTraded ? State::Partial : State::Working;
    }
    if (status==THOST_FTDC_OST_AllTraded && !remaining &&
        r.OrderSubmitStatus==THOST_FTDC_OSS_Accepted) return State::Filled;
    return State::Unknown;
  }

public:
  std::array<U,4> number_scope(U account) const {
    return {U(vendor),account,U(front_),U(session_)};
  }
  U last_number() const { return maximum_; }
  U candidate_number(const Id& ref) const {
    const auto id=reference(ref.view());
    return id && *id>maximum_ ? *id : 0;
  }
  bool login(const Binding& b,const Login& l,U connection=0) {
    using offline::read;
    front_=session_=action_sequence_=0;
    bound_.reset();
    input={};
    action={};
    amendment={};
    query_request=std::monostate{};
    outgoing_action={};
    subscribed=false;
    const auto& a=l.authentication;
    const auto& t=l.trader;
    const auto identity=[&](const auto& r) {
      return read(r.BrokerID)==b.broker.view() && read(r.UserID)==b.user.view();
    };
    const auto max=reference(read(t.MaxOrderRef));
    const bool bound=l.simnow && l.simnow->bound_market();
    const bool missing_market=bound && blank(l.market.UserID) && blank(l.market.BrokerID);
    if (b.vendor!=vendor || !b.valid() || l.auth_error.ErrorID || l.trade_error.ErrorID ||
        l.market_error.ErrorID || l.settlement_error.ErrorID || !identity(a) ||
        read(a.AppID).empty() || a.AppType!=THOST_FTDC_APP_TYPE_Investor ||
        !identity(t) || (!missing_market && !identity(l.market)) || !day(b,read(t.TradingDay)) ||
        !day(b,read(l.market.TradingDay)) || !t.FrontID || !t.SessionID || !max) return false;
    const auto& direct=l.settlement;
    if (l.simnow) {
      // Never let query evidence override a second, conflicting record.
      if (direct.SettlementID || !blank(direct.BrokerID) || !blank(direct.InvestorID) ||
          !blank(direct.AccountID) || !blank(direct.CurrencyID) || !blank(direct.ConfirmDate) ||
          !blank(direct.ConfirmTime) || !l.simnow->matches(b,t,connection) ||
          !decode_funds(b,*l.simnow->account(),bound)) return false;
    }
    const auto& s=l.simnow ? *l.simnow->confirmation() : direct;
    if (read(s.BrokerID)!=b.broker.view() || read(s.InvestorID)!=b.investor.view() ||
        !day(b,read(s.ConfirmDate)) || !time_valid(read(s.ConfirmTime))) return false;
    const bool omitted=l.simnow && blank(s.AccountID) && blank(s.CurrencyID);
    if (!omitted && (read(s.AccountID)!=b.cash_account.view() ||
                     read(s.CurrencyID)!=b.reference.currency.code)) return false;
    front_=t.FrontID;
    session_=t.SessionID;
    if (bound) bound_=*l.simnow->bound_market();
    maximum_=*max;
    return true;
  }
  bool subscription(const Binding& b,bool enable) {
    if (!front_ || !offline::put(subscription_request.InstrumentID,b.contract.view())) return false;
    subscribed=enable;
    return true;
  }
  // Request kind and connection are retained by the request owner.
  // The SDK echoes the request number separately from the row.
  static Page response(Query kind,U connection,int request,bool last,
                       const CThostFtdcRspInfoField* info) {
    return {{kind,connection,request>0 ? U(request) : 0},last,info ? info->ErrorID : 0};
  }
  bool request(const Binding& b,Query kind) {
    query_request=std::monostate{};
    if (!front_) return false;
    const auto scoped=[&](auto q) {
      if (!address(b,q) || !owner(b,q)) return false;
      query_request=q;
      return true;
    };
    switch (kind) {
      case Query::Instrument: {
        CThostFtdcQryInstrumentField q{};
        if (!address(b,q) || !offline::put(q.ProductID,b.product.view())) return false;
        query_request=q;
        return true;
      }
      case Query::Funds: {
        CThostFtdcQryTradingAccountField q{};
        if (!owner(b,q) || !offline::put(q.AccountID,b.cash_account.view()) ||
            !offline::put(q.CurrencyID,b.reference.currency.code)) return false;
        q.BizType=THOST_FTDC_BZTP_Future;
        query_request=q;
        return true;
      }
      case Query::Position: return scoped(CThostFtdcQryInvestorPositionField{});
      case Query::Order: return scoped(CThostFtdcQryOrderField{});
      case Query::Trade: return scoped(CThostFtdcQryTradeField{});
    }
    return false;
  }
  bool insert(const Binding& b,const Submit& s) {
    using offline::put;
    outgoing_action={};
    auto& x=input;
    x={};
    auto ref=reference(s.reference.view());
    const auto& p=s.command.plan;
    if (!front_ || action_sequence_==INT32_MAX || !ref || *ref<=maximum_ || !encode(s.offset) ||
        s.command.kind!=MemoryRouteKindV1::Submit ||
        !valid_memory_route_fact_v1(s.command,b.scope,0,0) || p.lots>INT32_MAX ||
        p.limit_price_ticks>1'000'000'000 || !address(b,x) || !owner(b,x) ||
        !put(x.UserID,b.user.view()) || !put(x.AccountID,b.cash_account.view()) ||
        !put(x.CurrencyID,b.reference.currency.code) || !put(x.OrderRef,s.reference.view())) return false;
    x.OrderPriceType=THOST_FTDC_OPT_LimitPrice;
    x.Direction=p.side==Side::Buy ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell;
    x.CombOffsetFlag[0]=encode(s.offset);
    x.CombHedgeFlag[0]=THOST_FTDC_HF_Speculation;
    x.LimitPrice=decimal(b.reference.instrument.price_tick)*p.limit_price_ticks;
    x.VolumeTotalOriginal=static_cast<int>(p.lots);
    x.TimeCondition=THOST_FTDC_TC_GFD;
    x.VolumeCondition=THOST_FTDC_VC_AV;
    x.MinVolume=1;
    x.ContingentCondition=THOST_FTDC_CC_Immediately;
    x.ForceCloseReason=THOST_FTDC_FCC_NotForceClose;
    // The driver passes this same RequestID to ReqOrderInsert. It is
    // independent of both the platform event and the textual OrderRef.
    x.RequestID=++action_sequence_;
    outgoing_action=NativeActionRequest::issued(b,s.command,s.reference,s.offset,
                                               {},0,front_,session_,U(x.RequestID));
    maximum_=*ref;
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
    const auto ref=reference(o.reference.view());
    CThostFtdcInputOrderActionField change{};
    if (!front_ || b.vendor!=vendor || action_sequence_==INT32_MAX || !valid_amend_command(c) ||
        c.id>INT32_MAX || o.front!=front_ || o.session!=session_ || o.server || !encode(o.offset) ||
        !ref || !*ref || *ref>maximum_ || c.reference!=o.reference || o.lots>INT32_MAX ||
        !address(b,change) || !owner(b,change) || !offline::put(change.UserID,b.user.view()) ||
        !offline::put(change.OrderRef,o.reference.view()) ||
        !offline::put(change.OrderSysID,o.system.view())) return false;
    change.LimitPrice=decimal(b.reference.instrument.price_tick)*c.limit_ticks;
    if (ticks(b,change.LimitPrice)!=c.limit_ticks) return false;
    change.FrontID=front_;
    change.SessionID=session_;
    change.ActionFlag=THOST_FTDC_AF_Modify;
    change.OrderActionRef=static_cast<int>(c.id);
    // Signed difference of the requested and effective totals, not leaves.
    change.VolumeChange=static_cast<int>(c.lots)-static_cast<int>(o.lots);
    if (!commit()) return false;
    change.RequestID=++action_sequence_;
    amendment=change;
    return true;
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    outgoing_action={};
    auto& x=action;
    x={};
    if (!front_ || action_sequence_==INT32_MAX || c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0) || c.command.cancel_request_id>INT32_MAX ||
        o.front!=front_ || o.session!=session_ || !address(b,x) || !owner(b,x) ||
        !offline::put(x.UserID,b.user.view()) || !offline::put(x.OrderRef,o.reference.view()) ||
        !offline::put(x.OrderSysID,o.system.view())) return false;
    x.FrontID=o.front;
    x.SessionID=o.session;
    x.OrderActionRef=static_cast<int>(c.command.cancel_request_id);
    x.ActionFlag=THOST_FTDC_AF_Delete;
    x.RequestID=++action_sequence_;
    outgoing_action=NativeActionRequest::issued(b,c.command,o.reference,o.offset,
                                               o.system,0,front_,session_,U(x.RequestID));
    return true;
  }
  // OnRspOrderInsert and OnRspOrderAction pass the separate request ID.
  // OnErrRtnOrderInsert and OnErrRtnOrderAction have no such argument;
  // only the original request copied into the callback can supply it.
  template<class Row>
  static std::optional<NativeActionError> action_error(const NativeActionMapV1& map,
      U connection,const Row* row,const CThostFtdcRspInfoField* info,
      std::optional<int> request_id={}) {
    constexpr bool insert=std::is_same_v<Row,CThostFtdcInputOrderField>;
    static_assert(insert || std::is_same_v<Row,CThostFtdcInputOrderActionField> ||
                  std::is_same_v<Row,CThostFtdcOrderActionField>);
    using offline::read;
    if (!info || !info->ErrorID) return {};
    const int id=request_id.value_or(row ? row->RequestID : 0);
    if (id<=0 || (row && row->RequestID && row->RequestID!=id)) return {};
    const auto* req=map.find(connection,U(id));
    const auto kind=insert ? MemoryRouteKindV1::Submit : MemoryRouteKindV1::CancelRequest;
    if (!req || req->vendor!=vendor || req->kind!=kind) return {};
    if (row) {
      const auto& b=map.binding();
      if (!contract(b,*row) || read(row->BrokerID)!=b.broker.view() ||
          read(row->InvestorID)!=b.investor.view() || read(row->UserID)!=b.user.view() ||
          row->InvestUnitID[0] || read(row->OrderRef)!=req->reference.view()) return {};
      if constexpr (insert) {
        if (read(row->AccountID)!=b.cash_account.view() ||
            read(row->CurrencyID)!=b.reference.currency.code ||
            side(row->Direction)!=req->side || offset(row->CombOffsetFlag[0])!=req->offset ||
            row->CombOffsetFlag[1] || row->CombHedgeFlag[0]!=THOST_FTDC_HF_Speculation ||
            row->OrderPriceType!=THOST_FTDC_OPT_LimitPrice ||
            ticks(b,row->LimitPrice)!=req->limit_ticks || row->VolumeTotalOriginal<=0 ||
            U(row->VolumeTotalOriginal)!=req->lots) return {};
      } else {
        if (row->FrontID!=req->front || row->SessionID!=req->session ||
            row->ActionFlag!=THOST_FTDC_AF_Delete || row->OrderActionRef<=0 ||
            U(row->OrderActionRef)!=req->request_id ||
            read(row->OrderSysID)!=req->system.view()) return {};
      }
    }
    return req->failure(connection,info->ErrorID);
  }
  std::optional<Book> decode(const Binding& b,const Depth& r) const {
    const bool missing_exchange=bound_ && bound_->matches(b) && subscribed &&
        blank(r.ExchangeID) && offline::read(r.InstrumentID)==b.contract.view();
    if ((!contract(b,r) && !missing_exchange) || !day(b,offline::read(r.TradingDay)) || r.BidVolume1<=0 ||
        r.AskVolume1<=0 || !ticks(b,r.BidPrice1) || !ticks(b,r.AskPrice1) ||
        r.BidPrice1>=r.AskPrice1 || !time_valid(offline::read(r.UpdateTime)) ||
        r.UpdateMillisec<0 || r.UpdateMillisec>=1000) return {};
    return Book{r.BidPrice1,r.AskPrice1,U(r.BidVolume1),U(r.AskVolume1)};
  }
  std::optional<Instrument> decode(const Binding& b,const NativeInstrument& r) const {
    const auto& i=b.reference.instrument;
    if (!contract(b,r) || offline::read(r.ProductID)!=b.product.view() ||
        r.ProductClass!=THOST_FTDC_PC_Futures || (r.IsTrading!=0 && r.IsTrading!=1) ||
        r.PriceTick!=decimal(i.price_tick) || r.VolumeMultiple!=decimal(i.contract_multiplier) ||
        (r.PositionDateType!=THOST_FTDC_PDT_UseHistory &&
         r.PositionDateType!=THOST_FTDC_PDT_NoUseHistory)) return {};
    return Instrument{i.price_tick,i.contract_multiplier,r.IsTrading==1,r.PositionDateType};
  }
  std::optional<Funds> decode(const Binding& b,const NativeFunds& r) const {
    return decode_funds(b,r,false);
  }
private:
  std::optional<Funds> decode_funds(const Binding& b,const NativeFunds& r,bool bound) const {
    using offline::read;
    if (!day(b,read(r.TradingDay)) || read(r.BrokerID)!=b.broker.view() ||
        read(r.AccountID)!=b.cash_account.view() || read(r.CurrencyID)!=b.reference.currency.code ||
        (r.BizType!=THOST_FTDC_BZTP_Future && !(bound && !r.BizType))) return {};
    auto balance=money(b,r.Balance),available=money(b,r.Available);
    Funds f{};
    f.margin=money(b,r.CurrMargin);
    f.frozen_margin=money(b,r.FrozenMargin);
    f.frozen_cash=money(b,r.FrozenCash);
    f.frozen_fee=money(b,r.FrozenCommission);
    f.commission=money(b,r.Commission);
    if (!balance || !available || !f.margin || !f.frozen_margin || !f.frozen_cash ||
        !f.frozen_fee || !f.commission || *f.margin<0 || *f.frozen_margin<0 ||
        *f.frozen_cash<0 || *f.frozen_fee<0) return {};
    f.currency=Id(read(r.CurrencyID));
    f.balance=*balance;
    f.available=*available;
    return f;
  }
public:
  std::optional<Position> decode(const Binding& b,const NativePosition& r) const {
    if (!account(b,r) || r.HedgeFlag!=THOST_FTDC_HF_Speculation ||
        (r.PosiDirection!=THOST_FTDC_PD_Long && r.PosiDirection!=THOST_FTDC_PD_Short) ||
        (r.PositionDate!=THOST_FTDC_PSD_Today && r.PositionDate!=THOST_FTDC_PSD_History) ||
        r.Position<0 || r.TodayPosition<0 || r.TodayPosition>r.Position || r.YdPosition<0 ||
        r.LongFrozen<0 || r.ShortFrozen<0) return {};
    return Position{r.PosiDirection==THOST_FTDC_PD_Long ? Direction::Long : Direction::Short,
        U(r.Position),U(r.TodayPosition),U(r.YdPosition),U(r.LongFrozen),U(r.ShortFrozen),
        {},r.PositionDate};
  }
  std::optional<Order> decode(const Binding& b,const NativeOrder& r) const {
    if (r.FrontID!=front_ || r.SessionID!=session_) return {};
    return decode_query(b,r);
  }
  // Historical observations retain their original front/session. The
  // stricter live callback path above cannot bind them to a new login.
  std::optional<Order> decode_query(const Binding& b,const NativeOrder& r) const {
    return order(b,r,false);
  }
private:
  std::optional<Order> order(const Binding& b,const NativeOrder& r,bool modifying) const {
    using offline::read;
    auto dir=side(r.Direction);
    auto effect=offset(r.CombOffsetFlag[0]);
    auto limit=ticks(b,r.LimitPrice);
    const bool cash_match=read(r.AccountID)==b.cash_account.view() &&
        read(r.CurrencyID)==b.reference.currency.code;
    // Even a query must name this session's encoded input. Historical orders
    // and partial field omissions never inherit a new session's authority.
    const bool omitted=bound_ && !modifying && bound_->matches(b) && blank(r.AccountID) &&
        blank(r.CurrencyID) && r.FrontID==front_ && r.SessionID==session_ &&
        read(r.UserID)==b.user.view() && input.OrderRef[0] && read(input.OrderRef)==read(r.OrderRef) &&
        read(input.AccountID)==b.cash_account.view() && read(input.CurrencyID)==b.reference.currency.code &&
        read(input.InstrumentID)==b.contract.view() && r.Direction==input.Direction &&
        r.CombOffsetFlag[0]==input.CombOffsetFlag[0] && r.LimitPrice==input.LimitPrice &&
        r.VolumeTotalOriginal==input.VolumeTotalOriginal;
    if (!front_ || !account(b,r) || (!cash_match && !omitted) || !r.FrontID || !r.SessionID ||
        !reference(read(r.OrderRef)) || !dir || !limit || effect==Offset::Unknown ||
        r.CombOffsetFlag[1] || r.CombHedgeFlag[0]!=THOST_FTDC_HF_Speculation ||
        r.CombHedgeFlag[1] || r.OrderPriceType!=THOST_FTDC_OPT_LimitPrice ||
        r.TimeCondition!=THOST_FTDC_TC_GFD || r.VolumeCondition!=THOST_FTDC_VC_AV ||
        r.ContingentCondition!=THOST_FTDC_CC_Immediately ||
        r.VolumeTotalOriginal<=0 || r.VolumeTraded<0 || r.VolumeTraded>r.VolumeTotalOriginal ||
        r.VolumeTotal<0 || r.VolumeTotal>r.VolumeTotalOriginal) return {};
    auto status=state(r,modifying);
    auto sys=read(r.OrderSysID);
    if (status==State::Unknown || (sys.empty() &&
        (r.OrderSysID[0] || (status!=State::Pending && status!=State::Rejected)))) return {};
    return Order{Id(read(r.OrderRef)),Id(sys),0,*dir,effect,status,*limit,
        U(r.VolumeTotalOriginal),U(r.VolumeTraded),r.FrontID,r.SessionID,r.OrderStatus,r.OrderSubmitStatus};
  }
public:
  std::optional<AmendReport> decode_amend(const Binding& b,const NativeAmend& r) const {
    const auto& row=r.order;
    if (b.vendor!=vendor || r.action_ref<=0 || row.FrontID!=front_ || row.SessionID!=session_ ||
        (row.UserID[0] && offline::read(row.UserID)!=b.user.view())) return {};
    AmendState status{};
    switch (row.OrderSubmitStatus) {
      case THOST_FTDC_OSS_ModifySubmitted:
        if (r.error) return {};
        status=AmendState::Pending;
        break;
      case THOST_FTDC_OSS_ModifyRejected:
        if (!r.error) return {};
        status=AmendState::Rejected;
        break;
      case THOST_FTDC_OSS_Accepted:
        if (r.error) return {};
        status=AmendState::Accepted;
        break;
      default: return {};
    }
    const auto o=order(b,row,true);
    if (!o || !o->system || (o->state!=State::Working && o->state!=State::Partial &&
        o->state!=State::Filled)) return {};
    return AmendReport{U(r.action_ref),o->reference,o->reference,o->system,0,status,
                       o->lots,o->filled,o->limit_ticks,r.error,{},o->side,o->offset};
  }
  std::optional<Trade> decode(const Binding& b,const NativeTrade& r) const {
    using offline::read;
    auto dir=side(r.Direction);
    auto effect=offset(r.OffsetFlag);
    auto price=ticks(b,r.Price);
    if (!account(b,r) || !reference(read(r.OrderRef)) || read(r.OrderSysID).empty() ||
        read(r.TradeID).empty() || !dir || !price || effect==Offset::Unknown || r.Volume<=0 ||
        r.HedgeFlag!=THOST_FTDC_HF_Speculation || r.TradeType!=THOST_FTDC_TRDT_Common) return {};
    return Trade{Id(read(r.OrderRef)),Id(read(r.OrderSysID)),Id(read(r.TradeID)),0,
        *dir,effect,*price,U(r.Volume)};
  }
};
}
