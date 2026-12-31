#pragma once
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <charconv>
#include <span>

namespace gtrader::execution_projection::counter {

// A single TWS client, futures contract and net account. These are
// projections of callbacks, not a socket protocol or an IB login.
struct IbkrProtocol {
  static constexpr Vendor vendor=Vendor::Ibkr;
  struct Contract {
    int con_id{};
    Id sec_type,symbol,exchange,currency,local_symbol;
    bool operator==(const Contract&) const=default;
  };
  struct Login {
    Id user,managed_account;
    int client_id{},next_valid_id{};
    Contract contract;
    U trading_day{};
    // Independent evidence supplied before this simulation. A TWS account
    // name or nextValidId alone says nothing about the starting position.
    bool connected{},exclusive_flat_start{};
    Side opening_side{};
  };
  struct Depth {
    int ticker{};
    double bid{},ask{};
    U bid_size{},ask_size{};
    bool bid_past_low{},ask_past_high{};
  };
  struct NativeInstrument {
    Contract contract;
    double min_tick{},multiplier{};
    bool tradable{};
  };
  struct NativeFunds {
    Id account,currency,tag,value;
  };
  struct NativePosition {
    Contract contract;
    Id account;
    Amount signed_lots{};
  };
  struct PlaceOrder {
    Contract contract;
    Id account,order_ref,action,order_type,tif;
    int client_id{},order_id{};
    U total{};
    double limit{};
  };
  struct NativeOrder {
    PlaceOrder terms; // openOrder for this specific revision
    Id status;
    U filled{},remaining{};
    std::int64_t perm_id{};
    int error{};
  };
  // The TWS orderId stays fixed. Only the owner can attest that these
  // openOrder/orderStatus facts belong to this precise modification.
  struct NativeAmend {
    U id{};
    NativeOrder order{};
    int modify_error{};
  };
  struct NativeTrade {
    Contract contract;
    Id account,order_ref,execution,side,exchange;
    int client_id{},order_id{};
    std::int64_t perm_id{};
    U lots{};
    double price{};
    bool liquidation{};
  };
  struct CancelOrder { int order_id{}; };
  struct Subscription { Contract contract; int ticker{}; bool subscribe{}; };
  enum class Method { ContractDetails,AccountSummary,Positions,OpenAndCompletedOrders,Executions };
  struct QueryRequest {
    Request correlation{};
    Method method{};
    Contract contract;
    Id account,tag;
  };

  Subscription subscription_request{};
  QueryRequest query_request{};
  PlaceOrder input{};
  PlaceOrder amendment{};
  CancelOrder action{};

private:
  Login session_{};
  int last_id_{};
  static Id identifier(std::int64_t n) {
    if (n<=0) return {};
    char buf[21]{};
    const auto end=std::to_chars(buf,buf+sizeof(buf),n);
    if (end.ec!=std::errc{}) return {};
    return Id(Text(buf,end.ptr-buf));
  }
  template<class T=int>
  static T number(const Id& ref) {
    auto value=ref.view();
    T id{};
    auto end=value.data()+value.size();
    auto parsed=std::from_chars(value.data(),end,id);
    return parsed.ec==std::errc{} && parsed.ptr==end && id>0 ? id : 0;
  }
  bool matches(const Binding& b) const {
    const auto& c=session_.contract;
    return session_.connected && b.vendor==vendor &&
           b.scope.trading_day==session_.trading_day && session_.managed_account==b.investor &&
           b.investor==b.cash_account && session_.user==b.user &&
           c.sec_type.view()=="FUT" && c.symbol==b.product && c.exchange==b.exchange &&
           c.currency.view()==b.reference.currency.code && c.local_symbol==b.contract;
  }
  bool matches(const Binding& b,const Contract& c) const {
    return c==session_.contract && matches(b);
  }
  bool owns(const Binding& b,const auto& r) const {
    return matches(b,r.contract) && r.account==b.investor && r.client_id==session_.client_id &&
           r.order_id>0 && r.order_id==number(r.order_ref);
  }
  static std::optional<Side> side(Text s,bool execution) {
    if (s==(execution ? "BOT" : "BUY")) return Side::Buy;
    if (s==(execution ? "SLD" : "SELL")) return Side::Sell;
    return {};
  }
  static std::optional<State> state(const NativeOrder& r) {
    const auto code=r.status.view();
    if (r.error) {
      if (r.error==201 && code=="Inactive" && !r.filled) return State::Rejected;
      return {};
    }
    if ((code=="PendingSubmit" || code=="PreSubmitted") && !r.filled)
      return State::Pending;
    if (code=="PendingCancel" && r.remaining) return State::CancelPending;
    if (code=="Submitted" && r.remaining) return r.filled ? State::Partial : State::Working;
    if (code=="Filled" && !r.remaining) return State::Filled;
    if (code=="Cancelled" && r.filled<r.terms.total) return State::Cancelled;
    return {};
  }
  // Parse a single-currency accountSummary decimal without an intermediate
  // double. Unavailable values, overflows and excess precision are rejected.
  static std::optional<Amount> minor(Text s,unsigned scale) {
    const bool negative=s.starts_with('-');
    if (negative) s.remove_prefix(1);
    if (s.empty() || s.starts_with('.') || s.ends_with('.')) return {};
    Amount value{};
    bool dot=false;
    for (char c:s) {
      if (c=='.' && !dot) { dot=true; continue; }
      if (c<'0' || c>'9' || (dot && !scale) || value>(INT64_MAX-(c-'0'))/10) return {};
      value=10*value+(c-'0');
      if (dot) --scale;
    }
    for (;scale;--scale) {
      if (value>INT64_MAX/10) return {};
      value*=10;
    }
    return negative ? -value : value;
  }
public:
  // The idle gateway may revisit a binding only once every 16 ticks.
  // Fetch existing session data and the fixed placeOrder buffer, without
  // decoding a quote, reserving an id or changing the last native request.
  void warm_output() const noexcept {
#if defined(__GNUC__) || defined(__clang__)
    const auto warm=[]<bool write>(const auto& object) {
      const auto bytes=std::as_bytes(std::span{&object,1});
      for (std::size_t i=0;i<bytes.size();i+=64) __builtin_prefetch(bytes.data()+i,write);
      __builtin_prefetch(&bytes.back(),write);
    };
    warm.template operator()<false>(session_);
    warm.template operator()<true>(input);
#endif
  }
  std::array<U,4> number_scope(U account) const {
    return {U(vendor),account,U(session_.client_id),0};
  }
  U last_number() const { return U(last_id_); }
  U candidate_number(const Id& ref) const {
    const int id=number(ref);
    return id>last_id_ ? U(id) : 0;
  }
  bool login(const Binding& b,const Login& l) {
    session_={};
    amendment={};
    subscription_request={};
    if (!b.valid() || l.client_id<=0 || l.next_valid_id<=0 || l.contract.con_id<=0 ||
        !l.connected || !l.exclusive_flat_start ||
        (l.opening_side!=Side::Buy && l.opening_side!=Side::Sell)) return false;
    session_=l;
    if (!matches(b)) { session_={}; return false; }
    last_id_=l.next_valid_id-1;
    return true;
  }
  bool subscription(const Binding& b,bool enable) {
    auto& r=subscription_request;
    if (!matches(b) || enable==r.subscribe || (enable && r.ticker==INT32_MAX))
      return false;
    r={session_.contract,r.ticker+int(enable),enable};
    return true;
  }
  bool request(const Binding& b,Request r) {
    if (!matches(b) || !r.id || !r.connection) return false;
    QueryRequest q{r,{},session_.contract,b.investor,{}};
    switch (r.kind) {
      case Query::Instrument: q.method=Method::ContractDetails; break;
      case Query::Funds: q.method=Method::AccountSummary; q.tag=Id("AvailableFunds"); break;
      case Query::Position: q.method=Method::Positions; break;
      case Query::Order: q.method=Method::OpenAndCompletedOrders; break;
      case Query::Trade: q.method=Method::Executions; break;
      default: return false;
    }
    query_request=q;
    return true;
  }
  bool insert(const Binding& b,const Submit& s) {
    const auto& p=s.command.plan;
    int id=number(s.reference);
    if (!matches(b) || s.offset!=Offset::Open || p.side!=session_.opening_side ||
        s.command.kind!=MemoryRouteKindV1::Submit || !valid_memory_route_fact_v1(s.command,b.scope,0,0) ||
        id<=last_id_ || p.lots>INT32_MAX || p.limit_price_ticks>1'000'000'000) return false;
    input={session_.contract,b.investor,s.reference,Id(p.side==Side::Buy ? "BUY" : "SELL"),
           Id("LMT"),Id("DAY"),session_.client_id,id,p.lots,
           decimal(b.reference.instrument.price_tick)*p.limit_price_ticks};
    last_id_=id;
    return true;
  }
  bool amend(const Binding& b,const AmendCommand& c) {
    return amend_if(b,c,[]{return true;});
  }
  template<class Commit>
  bool amend_if(const Binding& b,const AmendCommand& c,Commit commit) {
    amendment={};
    const auto& o=c.current;
    const int id=number(o.reference);
    if (!matches(b) || !valid_amend_command(c) ||
        o.offset!=Offset::Open || o.side!=session_.opening_side || o.server ||
        c.reference!=o.reference || id<session_.next_valid_id || id>last_id_ ||
        identifier(number<std::int64_t>(o.system))!=o.system ||
        o.lots>INT32_MAX || c.lots>INT32_MAX) return false;
    const double px=decimal(b.reference.instrument.price_tick)*c.limit_ticks;
    if (ticks(b,px)!=c.limit_ticks || !commit()) return false;
    // Same client and same orderId. Do not allocate or advance nextValidId.
    amendment={session_.contract,b.investor,o.reference,Id(o.side==Side::Buy ? "BUY" : "SELL"),
               Id("LMT"),Id("DAY"),session_.client_id,id,c.lots,px};
    return true;
  }
  std::optional<AmendReport> decode_amend(const Binding& b,const NativeAmend& r) const {
    const auto o=decode(b,r.order);
    if (!r.id || !o || !o->system || r.order.terms.order_id<session_.next_valid_id ||
        r.order.terms.order_id>last_id_) return {};
    AmendState status{};
    const bool working=o->state==State::Working || o->state==State::Partial;
    if (r.modify_error) {
      // A specific modify refusal plus an independently observed working
      // order. Never treat a generic order error or Inactive as a refusal.
      if (r.modify_error!=105 || !working) return {};
      status=AmendState::Rejected;
    } else if (r.order.status.view()=="PendingSubmit") status=AmendState::Pending;
    else if (working || o->state==State::Filled) status=AmendState::Accepted;
    else return {};
    return AmendReport{r.id,o->reference,o->reference,o->system,0,status,
                       o->lots,o->filled,o->limit_ticks,r.modify_error,{},o->side,o->offset};
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    int id=number(o.reference);
    if (!matches(b) || !o.system || id<session_.next_valid_id || id>last_id_ ||
        c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0)) return false;
    action={id};
    return true;
  }
  std::optional<TickBook> decode_ticks(const Binding& b,const Depth& d) const {
    if (!matches(b) || !subscription_request.subscribe ||
        subscription_request.ticker!=d.ticker || d.bid_past_low || d.ask_past_high ||
        !d.bid_size || !d.ask_size || d.bid>=d.ask) return {};
    const auto bid=ticks(b,d.bid),ask=ticks(b,d.ask);
    if (!bid || !ask) return {};
    return TickBook{*bid,*ask,d.bid_size,d.ask_size};
  }
  std::optional<Book> decode(const Binding& b,const Depth& d) const {
    if (!decode_ticks(b,d)) return {};
    return Book{d.bid,d.ask,d.bid_size,d.ask_size};
  }
  std::optional<Instrument> decode(const Binding& b,const NativeInstrument& r) const {
    const auto& i=b.reference.instrument;
    if (!matches(b,r.contract) || r.min_tick!=decimal(i.price_tick) ||
        r.multiplier!=decimal(i.contract_multiplier)) return {};
    return Instrument{i.price_tick,i.contract_multiplier,r.tradable,'N'};
  }
  std::optional<Funds> decode(const Binding& b,const NativeFunds& r) const {
    if (!matches(b) || r.account!=b.cash_account ||
        r.currency.view()!=b.reference.currency.code || r.tag.view()!="AvailableFunds") return {};
    Funds result{};
    result.currency=r.currency;
    result.available=minor(r.value.view(),b.reference.currency.minor_units);
    if (!result.available) return {};
    return result;
  }
  std::optional<Position> decode(const Binding& b,const NativePosition& r) const {
    if (!matches(b,r.contract) || r.account!=b.investor || !r.signed_lots ||
        r.signed_lots==INT64_MIN) return {};
    Position result{};
    result.direction=r.signed_lots>0 ? Direction::Long : Direction::Short;
    result.lots=U(std::abs(r.signed_lots));
    return result;
  }
  std::optional<Order> decode(const Binding& b,const NativeOrder& r) const {
    const auto& t=r.terms;
    const auto dir=side(t.action.view(),false);
    const auto limit=ticks(b,t.limit);
    const auto status=state(r);
    if (!owns(b,t) || !dir || *dir!=session_.opening_side || !status || !limit ||
        t.order_type.view()!="LMT" || t.tif.view()!="DAY" || !t.total || t.total>INT32_MAX ||
        r.filled>t.total || r.perm_id<0 || (!r.perm_id && *status!=State::Pending &&
        *status!=State::Rejected) || (r.remaining!=t.total-r.filled &&
        !(!r.remaining && (*status==State::Cancelled || *status==State::Rejected)))) return {};
    return Order{t.order_ref,identifier(r.perm_id),0,*dir,Offset::Open,*status,*limit,t.total,r.filled};
  }
  std::optional<Trade> decode(const Binding& b,const NativeTrade& r) const {
    const auto dir=side(r.side.view(),true);
    const auto price=ticks(b,r.price);
    const auto id=r.execution.view();
    // A revised execId (e.g. .02) must never appear as another new fill.
    // This single-leg profile only recognizes first revisions, or simple
    // decimal IDs from the offline fixture.
    if (id.find('.')==Text::npos ? id.find_first_not_of("0123456789")!=Text::npos :
        (std::count(id.begin(),id.end(),'.')!=3 || !id.ends_with(".01") ||
         id.starts_with('.') || id.find("..")!=Text::npos)) return {};
    if (!owns(b,r) || r.perm_id<=0 || !r.execution || r.liquidation || !r.lots || !price ||
        r.exchange!=b.exchange || !dir || *dir!=session_.opening_side) return {};
    return Trade{r.order_ref,identifier(r.perm_id),r.execution,0,*dir,Offset::Open,*price,r.lots};
  }
};
}
