#pragma once

#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <span>

namespace gtrader::execution_projection::counter {

// Bounded output for the WebAPI_2.ClientMsg subset used below. The test
// with CQG's descriptor parses these exact bytes with the official schema.
class CqgMessage {
  std::array<std::uint8_t,512> bytes_{};
  std::size_t used_{};
  bool valid_{true};
  void byte(std::uint8_t v) {
    if (used_==bytes_.size()) valid_=false;
    else bytes_[used_++]=v;
  }
  void varint(U v) {
    while (v>=128) {
      byte(static_cast<std::uint8_t>(v)|0x80);
      v>>=7;
    }
    byte(static_cast<std::uint8_t>(v));
  }
public:
  std::span<const std::uint8_t> data() const {
    return {bytes_.data(),valid_ ? used_ : 0};
  }
  void number(unsigned field,U v) { varint(field*8); varint(v); }
  void positive_signed(unsigned field,U v) { number(field,v*2); }
  void text(unsigned field,Text value) {
    varint(field*8+2);
    varint(value.size());
    for (unsigned char c:value) byte(c);
  }
  void message(unsigned field,const CqgMessage& child) {
    if (!child.valid_) valid_=false;
    varint(field*8+2);
    varint(child.used_);
    for (auto c:child.data()) byte(c);
  }
  void packed_account(std::uint32_t account_id) {
    CqgMessage values;
    values.varint(account_id);
    message(4,values);
  }
};

// Offline WebAPI v2.303. Inbound values are projections of complete
// records, never unmerged incremental updates. One owner per session.
struct CqgProtocol {
  static constexpr Vendor vendor=Vendor::Cqg;
  using Number=std::uint32_t;
  struct Decimal { Amount significand{}; int exponent{}; };

  // Identity/authorization and resolved metadata are supplied independently
  // of LogonResult. The synthetic clock has no connection to wall time.
  struct Login {
    int result_code{-1};
    Number major{},minor{};
    Id broker,user,account,symbol;
    Number account_id{},contract_id{};
    U day{},fixture_utc_seconds{};
    double correct_price_scale{};
    bool authorized{},orders_snapshot_complete{};
  };
  struct Depth {
    Number contract_id{};
    Amount bid_scaled{},ask_scaled{};
    Decimal bid_volume,ask_volume;
    bool complete{};
  };
  struct NativeInstrument {
    Number contract_id{};
    Id contract_symbol,mic,group,currency;
    double correct_price_scale{},tick_size{},tick_value{};
    Number open_close_type{};
    bool futures{},fixed_tick{},tradable{};
  };
  struct NativeFunds {
    Number account_id{};
    Id currency;
    std::optional<double> current_balance,purchasing_power,position_margin;
    bool complete{};
  };
  // A single OpenPosition row with its PositionStatus parent identity.
  struct NativePosition {
    Number account_id{},contract_id{};
    Id position_id;
    Decimal qty;
    bool is_short{};
    std::optional<bool> is_yesterday;
  };
  struct NativeOrder {
    Number account_id{},contract_id{};
    Id cl_order_id,order_id,chain_order_id,orig_cl_order_id;
    Number status{},order_type{},duration{},side{},open_close_instruction{};
    Amount scaled_limit_price{};
    Decimal qty;
    std::optional<Decimal> fill_qty;
    bool modified_or_corrected{}; // Unclassified changes or corrections are never accepted.
  };
  // Complete OrderStatus plus exactly one identified modify transaction.
  // The request's cl_order_id becomes the order's ID only after ACK_MODIFY.
  struct NativeAmend {
    NativeOrder order{};
    Number transaction_status{};
    Id orig_cl_order_id,cl_order_id;
    Number reject_code{};
    U trans_id{};
  };
  struct NativeTrade {
    Number account_id{},contract_id{};
    Id cl_order_id,order_id,chain_order_id,trade_id;
    Number transaction_status{},side{},open_close_effect{};
    Decimal qty;
    Amount scaled_price{};
    double price_correct{};
  };

  CqgMessage outgoing;
private:
  Login session_{};
  Number order_sequence_{};
  static std::optional<U> lots(Decimal d) {
    if (d.significand<0 || d.exponent< -18 || d.exponent>18) return {};
    U n=static_cast<U>(d.significand);
    while (d.exponent<0) {
      if (n%10) return {};
      n/=10;
      ++d.exponent;
    }
    while (d.exponent>0) {
      if (n>INT32_MAX/10) return {};
      n*=10;
      --d.exponent;
    }
    if (n>INT32_MAX) return {};
    return n;
  }
  static bool plain(const Id& id) {
    return id && std::all_of(id.view().begin(),id.view().end(),[](unsigned char c){
      return c>=32 && c<=126;
    });
  }
  bool bound(const Binding& b) const {
    return session_.authorized && session_.account==b.investor && b.investor==b.cash_account &&
           session_.symbol==b.contract && session_.day==b.scope.trading_day &&
           session_.user==b.user && session_.broker==b.broker && b.vendor==vendor;
  }
  static std::optional<Side> direction(Number n) {
    if (n==1) return Side::Buy;
    if (n==2) return Side::Sell;
    return {};
  }
  static Number subscription_scope(Query kind) {
    switch (kind) {
      case Query::Order:
      case Query::Trade: return 1;
      case Query::Position: return 2;
      case Query::Funds: return 4;
      default: return 0;
    }
  }
  std::optional<Amount> price(const Binding& b,Amount scaled) const {
    if (scaled<=0 || scaled>9007199254740991LL) return {};
    return ticks(b,double(scaled)*session_.correct_price_scale);
  }
  static Id cancel_ref(const Id& original) {
    if (!valid_reference(original)) return {};
    std::array<char,52> buf{'C','-'};
    std::copy(original.view().begin(),original.view().end(),buf.begin()+2);
    return Id(Text(buf.data(),2+original.view().size()));
  }
  bool publish(unsigned field,const CqgMessage& m) {
    outgoing={};
    outgoing.message(field,m);
    return !outgoing.data().empty();
  }
  bool prepare_request(unsigned field,const CqgMessage& operation,CqgMessage& next) const {
    if (order_sequence_==UINT32_MAX) return false;
    CqgMessage r;
    r.number(1,order_sequence_+1);
    r.message(field,operation);
    r.number(23,1); // is_automated
    next.message(3,r);
    return !next.data().empty();
  }
  bool order_request(unsigned field,const CqgMessage& operation) {
    if (!prepare_request(field,operation,outgoing)) return false;
    ++order_sequence_;
    return true;
  }
public:
  bool login(const Binding& b,const Login& l) {
    *this={};
    if (!b.valid() || b.vendor!=vendor || l.result_code || l.major!=2 || l.minor!=303 ||
        !l.authorized || !l.orders_snapshot_complete || l.account!=b.investor ||
        b.cash_account!=l.account || l.broker!=b.broker || l.user!=b.user ||
        l.day!=b.scope.trading_day || l.symbol!=b.contract || !plain(l.symbol) ||
        !l.account_id || l.account_id>INT32_MAX || !l.contract_id ||
        !l.fixture_utc_seconds || l.fixture_utc_seconds>253402300799ULL ||
        !std::isfinite(l.correct_price_scale) || l.correct_price_scale<=0) return false;
    session_=l;
    return true;
  }
  bool subscription(const Binding& b,bool enable) {
    outgoing={};
    if (!bound(b)) return false;
    CqgMessage md;
    md.number(1,session_.contract_id);
    md.number(2,enable ? 3 : 0); // LEVEL_TRADES_BBA_VOLUMES or LEVEL_NONE
    return publish(4,md);
  }
  bool request(const Binding& b,Request r) {
    outgoing={};
    if (!bound(b) || !r.id || r.id>UINT32_MAX) return false;
    CqgMessage req;
    req.number(1,r.id);
    if (r.kind==Query::Instrument) {
      CqgMessage symbol;
      symbol.text(1,b.contract.view());
      symbol.text(2,"F");
      req.number(2,1);
      req.message(4,symbol);
      return publish(1,req);
    }
    // Trades are nested in OrderStatus.transaction_statuses[].trades[].
    // There is no independent WebAPI trade snapshot scope.
    const auto scope=subscription_scope(r.kind);
    if (!scope) return false;
    req.number(2,scope);
    if (r.kind==Query::Funds) {
      CqgMessage params;
      for (auto field:{7,8,15}) params.number(1,field);
      req.message(17,params);
    }
    req.number(3,1); // PUBLICATION_TYPE_ACCOUNTS
    req.packed_account(session_.account_id);
    req.number(7,1);
    return publish(2,req);
  }
  // Call after the other statuses from the same ServerMsg have been consumed.
  static std::optional<Page> snapshot_end(Request r,Number subscription_id,
                                          std::span<const Number> completed_scopes) {
    const auto scope=subscription_scope(r.kind);
    if (!scope || !subscription_id || r.id!=subscription_id ||
        std::count(completed_scopes.begin(),completed_scopes.end(),scope)!=1) return {};
    return Page{r,true,0};
  }
  static bool valid_reference(const Id& ref) {
    return plain(ref) && ref.view().size()<=50 && !ref.view().starts_with("C-");
  }
  bool insert(const Binding& b,const Submit& s) {
    outgoing={};
    const auto& f=s.command;
    if (!bound(b) || s.offset!=Offset::Open || !cancel_ref(s.reference) ||
        f.kind!=MemoryRouteKindV1::Submit || !valid_memory_route_fact_v1(f,b.scope,0,0) ||
        f.lots>INT32_MAX || f.plan.limit_price_ticks>1'000'000'000) return false;
    auto px=integral(decimal(b.reference.instrument.price_tick)*f.plan.limit_price_ticks/
                     session_.correct_price_scale,9007199254740991.);
    if (!px || *px<=0 || price(b,*px)!=f.plan.limit_price_ticks) return false;
    CqgMessage order,stamp,quantity,place;
    order.positive_signed(1,session_.account_id);
    order.number(3,session_.contract_id);
    order.text(4,s.reference.view());
    order.number(5,2); // ORDER_TYPE_LMT
    order.number(7,1); // DURATION_DAY
    order.number(9,f.plan.side==Side::Buy ? 1 : 2);
    order.positive_signed(10,*px);
    stamp.number(1,session_.fixture_utc_seconds);
    order.message(27,stamp);
    order.number(31,1); // OPEN_CLOSE_INSTRUCTION_OPEN
    quantity.positive_signed(1,f.lots);
    order.message(34,quantity);
    place.message(1,order);
    return order_request(2,place);
  }
  bool amend(const Binding& b,const AmendCommand& c) {
    return amend_if(b,c,[]{return true;});
  }
  template<class Commit>
  bool amend_if(const Binding& b,const AmendCommand& c,Commit commit) {
    outgoing={};
    const auto& o=c.current;
    const auto& current=o.native_system ? o.native_system : o.system;
    if (!bound(b) || !valid_amend_command(c) || o.offset!=Offset::Open || o.server ||
        !plain(o.system) || !plain(current) || (c.revision==1)!=(current==o.system) ||
        !valid_reference(o.reference) || !valid_reference(c.reference) ||
        c.reference==o.reference || o.lots>INT32_MAX || c.lots>INT32_MAX) return false;
    const auto px=integral(decimal(b.reference.instrument.price_tick)*c.limit_ticks/
                           session_.correct_price_scale,9007199254740991.);
    if (!px || price(b,*px)!=c.limit_ticks) return false;
    CqgMessage change,stamp;
    change.text(1,current.view());
    change.positive_signed(2,session_.account_id);
    change.text(3,o.reference.view());
    change.text(4,c.reference.view());
    // ModifyOrder carries only changed terms. qty means total, not leaves.
    if (c.limit_ticks!=o.limit_ticks) change.positive_signed(9,*px);
    stamp.number(1,session_.fixture_utc_seconds);
    change.message(18,stamp);
    if (c.lots!=o.lots) {
      CqgMessage quantity;
      quantity.positive_signed(1,c.lots);
      change.message(23,quantity);
    }
    CqgMessage next;
    if (!prepare_request(3,change,next) || !commit()) return false;
    ++order_sequence_;
    outgoing=next;
    return true;
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    outgoing={};
    auto ref=cancel_ref(o.reference);
    const auto& current=o.native_system ? o.native_system : o.system;
    if (!bound(b) || !ref || !plain(o.system) || !plain(current) ||
        c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0)) return false;
    CqgMessage cancel,stamp;
    cancel.text(1,current.view());
    cancel.positive_signed(2,session_.account_id);
    cancel.text(3,o.reference.view());
    cancel.text(4,ref.view());
    stamp.number(1,session_.fixture_utc_seconds);
    cancel.message(6,stamp);
    return order_request(4,cancel);
  }
  std::optional<Book> decode(const Binding& b,const Depth& r) const {
    auto bid=lots(r.bid_volume),ask=lots(r.ask_volume);
    if (!bound(b) || !r.complete || r.contract_id!=session_.contract_id ||
        !bid || !ask || !*bid || !*ask || r.bid_scaled>=r.ask_scaled ||
        !price(b,r.bid_scaled) || !price(b,r.ask_scaled)) return {};
    return Book{r.bid_scaled*session_.correct_price_scale,r.ask_scaled*session_.correct_price_scale,*bid,*ask};
  }
  std::optional<Instrument> decode(const Binding& b,const NativeInstrument& r) const {
    const auto& i=b.reference.instrument;
    if (!bound(b) || r.contract_id!=session_.contract_id || r.contract_symbol!=b.contract ||
        r.group!=b.product || r.mic!=b.exchange || r.currency.view()!=b.reference.currency.code ||
        !r.futures || !r.fixed_tick || r.correct_price_scale!=session_.correct_price_scale ||
        r.tick_size!=decimal(i.price_tick) || !money(b,r.tick_value) ||
        money(b,r.tick_value)!=money(b,r.tick_size*decimal(i.contract_multiplier)) ||
        (r.open_close_type!=1 && r.open_close_type!=2)) return {};
    return Instrument{i.price_tick,i.contract_multiplier,r.tradable,static_cast<char>(r.open_close_type)};
  }
  std::optional<Funds> decode(const Binding& b,const NativeFunds& r) const {
    if (!bound(b) || !r.complete || r.account_id!=session_.account_id ||
        r.currency.view()!=b.reference.currency.code || !r.current_balance || !r.purchasing_power) return {};
    Funds f{};
    f.currency=r.currency;
    f.balance=money(b,*r.current_balance);
    f.purchasing_power=money(b,*r.purchasing_power);
    if (!f.balance || !f.purchasing_power) return {};
    if (r.position_margin) {
      f.margin=money(b,*r.position_margin);
      if (!f.margin || *f.margin<0) return {};
    }
    return f;
  }
  std::optional<Position> decode(const Binding& b,const NativePosition& r) const {
    auto n=lots(r.qty);
    if (!bound(b) || r.account_id!=session_.account_id || r.contract_id!=session_.contract_id ||
        !r.position_id || !n || !*n) return {};
    Position p{};
    p.detail=r.position_id;
    p.direction=r.is_short ? Direction::Short : Direction::Long;
    p.lots=*n;
    if (r.is_yesterday) p.today=*r.is_yesterday ? 0 : *n;
    return p;
  }
private:
  std::optional<Order> order(const Binding& b,const NativeOrder& r,bool modifying) const {
    if (!r.fill_qty) return {};
    auto n=lots(r.qty),filled=lots(*r.fill_qty);
    auto side=direction(r.side);
    auto limit=price(b,r.scaled_limit_price);
    if (!bound(b) || r.account_id!=session_.account_id || r.contract_id!=session_.contract_id ||
        r.modified_or_corrected || !plain(r.cl_order_id) ||
        r.order_type!=2 || r.duration!=1 || !n || !*n || !filled || *filled>*n ||
        !side || !limit || r.open_close_instruction!=1) return {};
    State state{};
    switch (r.status) {
      case 1: if (*filled) return {}; state=State::Pending; break;
      case 2: if (*filled) return {}; state=State::Rejected; break;
      case 3: if (*filled==*n) return {}; state=*filled ? State::Partial : State::Working; break;
      case 5: if (*filled==*n) return {}; state=State::CancelPending; break;
      case 6: if (!modifying || *filled==*n) return {}; state=State::Pending; break;
      case 7: if (*filled==*n) return {}; state=State::Cancelled; break;
      case 8: if (*filled!=*n) return {}; state=State::Filled; break;
      default: return {};
    }
    if (!plain(r.order_id) && (r.order_id || (state!=State::Pending && state!=State::Rejected))) return {};
    // A completed modification assigns a new order_id. Preserve the original
    // chain identity and require prior revision evidence on ordinary snapshots.
    const bool revised=r.order_id!=r.chain_order_id;
    if (revised && (!plain(r.order_id) || !plain(r.chain_order_id) ||
        (state==State::Pending && !modifying) || state==State::Rejected ||
        (!modifying && (!valid_reference(r.orig_cl_order_id) ||
                        r.orig_cl_order_id==r.cl_order_id)))) return {};
    auto ref=r.cl_order_id;
    if (ref.view().starts_with("C-")) {
      if ((state!=State::Cancelled && state!=State::CancelPending) ||
          cancel_ref(r.orig_cl_order_id)!=ref) return {};
      ref=r.orig_cl_order_id;
    }
    if (!cancel_ref(ref)) return {};
    Order result{ref,r.chain_order_id,0,*side,Offset::Open,state,*limit,*n,*filled,0,0,
                 static_cast<char>(r.status),0};
    if (revised) result.native_system=r.order_id;
    return result;
  }
public:
  std::optional<Order> decode(const Binding& b,const NativeOrder& r) const {
    return order(b,r,false);
  }
  std::optional<AmendReport> decode_amend(const Binding& b,const NativeAmend& r) const {
    if (!r.trans_id || !valid_reference(r.orig_cl_order_id) || !valid_reference(r.cl_order_id) ||
        r.cl_order_id==r.orig_cl_order_id || r.reject_code>INT32_MAX ||
        (r.transaction_status==9 && r.order.orig_cl_order_id &&
         r.order.orig_cl_order_id!=r.orig_cl_order_id)) return {};
    const auto o=order(b,r.order,true);
    if (!o || !o->system) return {};
    AmendState status{};
    switch (r.transaction_status) {
      case 8: // IN_MODIFY
        if (r.order.status!=6 || r.reject_code) return {};
        status=AmendState::Pending;
        break;
      case 9: // ACK_MODIFY
        if ((r.order.status!=3 && r.order.status!=8) || r.reject_code || !o->native_system)
          return {};
        status=AmendState::Accepted;
        break;
      case 10: // REJECT_MODIFY
        if (r.order.status!=3 || !r.reject_code) return {};
        status=AmendState::Rejected;
        break;
      default: return {};
    }
    if (o->reference!=(status==AmendState::Accepted ? r.cl_order_id : r.orig_cl_order_id)) return {};
    // trans_id is unique only within a chain and does not share the trade
    // ID namespace. The two client IDs identify this request to the owner.
    return AmendReport{0,r.orig_cl_order_id,r.cl_order_id,o->system,0,status,
                       o->lots,o->filled,o->limit_ticks,int(r.reject_code),{},o->side,o->offset,
                       {},o->native_system};
  }
  std::optional<Trade> decode(const Binding& b,const NativeTrade& r) const {
    auto side=direction(r.side);
    auto n=lots(r.qty);
    auto px=price(b,r.scaled_price);
    if (!bound(b) || r.account_id!=session_.account_id || r.contract_id!=session_.contract_id ||
        !cancel_ref(r.cl_order_id) || !plain(r.trade_id) || !plain(r.order_id) ||
        !plain(r.chain_order_id) || r.transaction_status!=11 || r.open_close_effect!=1 ||
        !side || !n || !*n || !px || ticks(b,r.price_correct)!=px) return {};
    Trade result{r.cl_order_id,r.chain_order_id,r.trade_id,0,*side,Offset::Open,*px,*n};
    if (r.order_id!=r.chain_order_id) result.native_system=r.order_id;
    return result;
  }
};
}
