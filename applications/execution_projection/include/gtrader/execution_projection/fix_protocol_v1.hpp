#pragma once
#include <gtrader/execution_projection/fix_session_v1.hpp>

namespace gtrader::execution_projection::counter {

// Narrow FIX 4.4 futures profile. A complete, borrowed frame is valid
// for one callback. Never queue a view of a reused network buffer.
class FixProtocol final:private fix::Session {
  using View=fix::View;
  using Frame=fix::Frame;
  U md_id_{};
  bool subscribed_{};
  Request request_{};

  static bool instrument(const Binding& b,Frame& f) {
    return f.add(55,b.contract.view()) && f.add(167,"FUT") && f.add(207,b.exchange.view());
  }
  static bool symbol(const Binding& b,const View& v) {
    return v.get(55)==b.contract.view() && v.get(167)=="FUT" && v.get(207)==b.exchange.view();
  }
  static bool account(const Binding& b,const View& v) {
    return v.get(1)==b.investor.view() && v.get(15)==b.reference.currency.code;
  }
  static std::optional<Side> direction(Text value) {
    if (value=="1") return Side::Buy;
    if (value=="2") return Side::Sell;
    return {};
  }
  static bool id(Text value) {
    return !value.empty() && value.size()<=80 && value!="NONE" &&
        value.find_first_not_of(' ')!=Text::npos;
  }
  static bool reference(Text value) {
    // 'C' is reserved for the independent cancel ClOrdID namespace.
    return id(value) && value.size()<=50 && !value.starts_with('C');
  }
  // Request IDs are FIX strings. The wire echo must match the exact
  // unpadded decimal value encoded by this session.
  static bool echo(Text value,U expected) {
    return expected && !value.starts_with('0') && fix::number(value)==expected;
  }
  bool query_frame(Page p,const View& v,Query expected,Text type,unsigned tag) {
    return !p.error && p.request==request_ && request_.kind==expected &&
        inbound(v,type) && echo(v.get(tag),request_.id);
  }
  struct Terms {
    Side side;
    Amount price;
    U lots,done,left;
  };
  // Status and replace reports describe the whole order chain, never a
  // fill. A matching cumulative quantity is not evidence of a new trade.
  static std::optional<Terms> terms(const Binding& b,const View& v) {
    auto dir=direction(v.get(54));
    auto px=fix::price(b,v.get(44));
    auto qty=fix::number(v.get(38)),done=fix::number(v.get(14)),left=fix::number(v.get(151));
    auto avg=fix::scaled(v.get(6),9);
    if (!symbol(b,v) || !account(b,v) || fix::number(v.get(75))!=b.scope.trading_day ||
        v.get(40)!="2" || v.get(59)!="0" || v.get(77)!="O" || !id(v.get(17)) ||
        !dir || !px || !qty || !*qty || *qty>INT32_MAX || !done || *done>*qty || !left ||
        !avg || (*done ? *avg<=0 : *avg!=0) || v.count(32) || v.count(31) || v.count(19))
      return {};
    return Terms{*dir,*px,*qty,*done,*left};
  }
  static std::optional<Order> report(const Binding& b,const View& v,bool snapshot) {
    auto t=terms(b,v);
    Text exec=v.get(150),status=v.get(39);
    if (!t || (snapshot ? exec!="I" : exec!=status)) return {};
    const auto [dir,px,qty,done,left]=*t;
    State state{};
    if (status=="A" && !done) state=State::Pending;
    else if (status=="0" && !done) state=State::Working;
    else if (status=="6" && done<qty) state=State::CancelPending;
    else if (status=="4" && done<qty) state=State::Cancelled;
    else if (status=="8" && !done) state=State::Rejected;
    else if (snapshot && status=="1" && done && done<qty) state=State::Partial;
    else if (snapshot && status=="2" && done==qty) state=State::Filled;
    else return {};
    const bool cancel=state==State::Cancelled || state==State::CancelPending;
    const bool closed=state==State::Cancelled || state==State::Rejected;
    if (left!=(closed ? 0 : qty-done)) return {};
    Text ref=v.get(11);
    U cancellation{};
    if (cancel) {
      if (!ref.starts_with('C') || ref.starts_with("C0")) return {};
      cancellation=fix::number(ref.substr(1)).value_or(0);
      if (!cancellation) return {};
      ref=v.get(41);
    } else if (v.count(41)) return {};
    Text sys=v.get(37);
    if (!reference(ref) || sys.empty()) return {};
    if (sys=="NONE" && (state==State::Pending || state==State::Rejected)) sys={};
    else if (!id(sys)) return {};
    return Order{Id(ref),Id(sys),0,dir,Offset::Open,state,px,qty,done,
                 0,0,status.front(),exec.front(),cancellation,Id(v.get(17))};
  }
  inline static const auto amend_tags_=[] {
    std::bitset<fix::detail::first_group_tag> mask;
    for (auto tag:{49,56,34,52,1,37,11,41,39,58,60,17,150,55,167,207,54,
                  77,38,40,44,59,15,75,14,151,6}) mask.set(tag);
    return mask;
  }();
  // Do not accept a mix of rejection, execution, fill or query fields
  // as proof of a replacement. Extensions require a new peer profile.
  static bool amend_fields(const View& v,const fix::detail::Body& body,Text type) {
    // Header and trailer are fixed by View. Use the existing duplicate
    // bitmap for execution reports, without another walk over all tags.
    if (type=="8") {
      return body.only(amend_tags_);
    }
    // OrderCancelReject requires high tag 434. Check the full dictionary.
    if (type!="9") return false;
    for (std::size_t i=0;i<v.size();++i) {
      switch (v.at(i).tag) {
        case 8: case 9: case 35: case 49: case 56: case 34: case 52: case 10:
        case 1: case 37: case 11: case 41: case 39: case 58: case 60:
        case 434: case 102: break;
        default: return false;
      }
    }
    return true;
  }
  static std::optional<int> replace_rejection(const View& v) {
    if (v.get(434)!="2" || (v.get(39)!="0" && v.get(39)!="1")) return {};
    auto reason=fix::number(v.get(102));
    if (!reason || (*reason!=0 && *reason!=2 && *reason!=3 && *reason!=5 &&
                    *reason!=6 && *reason!=99)) return {};
    return *reason ? int(*reason) : -1; // 0 is FIX Too Late, not success.
  }

public:
  static constexpr Vendor vendor=Vendor::Fix;
  // No standalone end marker in this profile. The last row carries
  // completion evidence or is the sole accepted security/position response.
  static constexpr bool last_row_required=true;
  using Login=fix::Login;
  using Session::warm_output;
  using Session::outbound;
  using Session::expected_inbound;
  struct Depth { Text bytes; };
  struct NativeOrder { Text bytes; };
  struct NativeAmend { Text bytes; };
  struct NativeTrade { Text bytes; };
  struct NativeInstrument { Text bytes; };
  struct NativeFunds { Text bytes; };
  struct NativePosition { Text bytes; };

  bool login(const Binding& b,const Login& l) {
    md_id_=0;
    subscribed_=false;
    request_={};
    return open(b,l);
  }
  SessionEvent admin(Text bytes) {
    View v(bytes);
    auto type=v.get(35);
    if (!inbound(v,type)) return SessionEvent::Invalid;
    if (type=="0" && !v.count(112)) return SessionEvent::Heartbeat;
    if (type=="1" && id(v.get(112)) &&
        build("0",[&](Frame& f,Text){return f.add(112,v.get(112));})) return SessionEvent::Reply;
    if (type=="5" && build("5",[](Frame&,Text){return true;})) return SessionEvent::Logout;
    // Session resets, gaps, requests to retransmit, rejects and unknown
    // administrative commands are for reconciliation, never for replay.
    return SessionEvent::Invalid;
  }
  bool subscription(const Binding& b,bool enable) {
    if (enable==subscribed_ || md_id_==UINT64_MAX) return false;
    const U next=enable ? md_id_+1 : md_id_;
    if (!build("V",[&](Frame& f,Text) {
          return fix::add(f,262,next) && f.add(263,enable ? "1" : "2") &&
            f.add(264,"1") && f.add(265,"0") && f.add(267,"2") && f.add(269,"0") &&
            f.add(269,"1") && f.add(146,"1") && instrument(b,f);
        })) return false;
    md_id_=next;
    subscribed_=enable;
    return true;
  }
  bool request(const Binding& b,Request r) {
    if (!r.id || !r.connection || r.kind<Query::Instrument || r.kind>Query::Trade) return false;
    constexpr Text types[]={"c","BB","AN","AF","AD"};
    const bool ok=build(types[std::size_t(r.kind)],[&](Frame& f,Text now) {
      switch (r.kind) {
        case Query::Instrument:
          return fix::add(f,320,r.id) && f.add(321,"0") && instrument(b,f) &&
                 f.add(15,b.reference.currency.code);
        case Query::Funds:
          return fix::add(f,909,r.id) && f.add(263,"0") && f.add(1,b.cash_account.view()) &&
                 f.add(15,b.reference.currency.code);
        case Query::Position:
          return fix::add(f,710,r.id) && f.add(724,"0") && f.add(263,"0") &&
                 f.add(453,"1") && f.add(448,b.user.view()) && f.add(447,"D") && f.add(452,"3") &&
                 f.add(1,b.investor.view()) && f.add(581,"1") && instrument(b,f) &&
                 f.add(15,b.reference.currency.code) && fix::add(f,715,b.scope.trading_day) &&
                 f.add(60,now);
        case Query::Order:
          return fix::add(f,584,r.id) && f.add(585,"1") && f.add(1,b.investor.view()) &&
                 instrument(b,f);
        case Query::Trade:
          return fix::add(f,568,r.id) && f.add(569,"1") && f.add(263,"0") &&
                 instrument(b,f) && fix::add(f,715,b.scope.trading_day);
      }
      return false;
    });
    if (ok) request_=r;
    return ok;
  }
  static bool valid_reference(const Id& ref) {
    return reference(ref.view()) && std::ranges::all_of(ref.view(),[](unsigned char c){
      return c>=32 && c<=126;
    });
  }
  bool insert(const Binding& b,const Submit& s) {
    const auto& p=s.command.plan;
    if (s.offset!=Offset::Open || !reference(s.reference.view()) ||
        s.command.kind!=MemoryRouteKindV1::Submit || p.lots>INT32_MAX ||
        !valid_memory_route_fact_v1(s.command,b.scope,0,0)) return false;
    return build("D",[&](Frame& f,Text now) {
      return f.add(11,s.reference.view()) && f.add(1,b.investor.view()) && instrument(b,f) &&
             f.add(54,p.side==Side::Buy ? "1" : "2") && f.add(60,now) &&
             fix::add(f,38,p.lots) && f.add(40,"2") && fix::add_price(f,b,p.limit_price_ticks) &&
             f.add(15,b.reference.currency.code) && f.add(59,"0") && f.add(77,"O");
    });
  }
  bool withdraw(const Binding& b,const Cancel& c,const Order& o) {
    if (c.command.kind!=MemoryRouteKindV1::CancelRequest ||
        !valid_memory_route_fact_v1(c.command,b.scope,0,0) ||
        !reference(o.reference.view()) || !id(o.system.view()) ||
        o.side!=c.command.plan.side || !o.lots || o.lots>c.command.plan.lots ||
        o.lots>INT32_MAX || o.offset!=Offset::Open) return false;
    return build("F",[&](Frame& f,Text now) {
      return f.add(41,o.reference.view()) && f.add(37,o.system.view()) &&
        fix::add(f,11,c.command.cancel_request_id,"C") && f.add(1,b.investor.view()) &&
        instrument(b,f) && f.add(54,o.side==Side::Buy ? "1" : "2") &&
        f.add(60,now) && fix::add(f,38,o.lots);
    });
  }
  bool amend(const Binding& b,const AmendCommand& c) {
    return amend_if(b,c,[]{return true;});
  }
  template<class Commit>
  bool amend_if(const Binding& b,const AmendCommand& c,Commit commit) {
    const auto& o=c.current;
    if (!valid_amend_command(c) || o.offset!=Offset::Open || o.server ||
        !valid_reference(o.reference) || !valid_reference(c.reference) ||
        c.reference==o.reference || !id(o.system.view()) || o.lots>INT32_MAX ||
        o.limit_ticks>1'000'000'000) return false;
    return build("G",[&](Frame& f,Text now) {
      return f.add(41,o.reference.view()) && f.add(37,o.system.view()) &&
             f.add(11,c.reference.view()) && f.add(1,b.investor.view()) && instrument(b,f) &&
             f.add(54,o.side==Side::Buy ? "1" : "2") && f.add(60,now) &&
             fix::add(f,38,c.lots) && f.add(40,"2") && fix::add_price(f,b,c.limit_ticks) &&
             f.add(15,b.reference.currency.code) && f.add(59,"0") && f.add(77,"O");
    },commit);
  }
  std::optional<AmendReport> decode_amend(const Binding& b,const NativeAmend& row) {
    fix::detail::Body body;
    View v(row.bytes,body);
    const Text type=v.get(35),prev=v.get(41),next=v.get(11),system=v.get(37);
    if (!inbound(v,type) || !amend_fields(v,body,type) ||
        !reference(prev) || !reference(next) || prev==next ||
        !id(system) || v.get(1)!=b.investor.view() ||
        (v.count(60) && !fix::timestamp(v.get(60)))) return {};
    // ClOrdID is a string. The gateway joins the exact old/new pair,
    // OrderID and connection to the pending command, never parses an ID.
    if (type=="9") {
      auto reason=replace_rejection(v);
      if (!reason) return {};
      AmendReport r{0,Id(prev),Id(next),Id(system),0,AmendState::Rejected,0,0,0,*reason};
      r.partial=v.get(39)=="1";
      return r;
    }
    auto t=terms(b,v);
    if (!t || !t->left || t->left!=t->lots-t->done) return {};
    const bool pending=v.get(150)=="E" && v.get(39)=="E";
    const bool accepted=v.get(150)=="5" && v.get(39)==(t->done ? "1" : "0");
    if (!pending && !accepted) return {};
    return AmendReport{0,Id(prev),Id(next),Id(system),0,
        pending ? AmendState::Pending : AmendState::Accepted,
        t->lots,t->done,t->price,0,Id(v.get(17)),t->side,Offset::Open};
  }

  // FIX prices are already exact tick counts after decimal/grid validation.
  // Keep them integral through admission, and project only for Book callers.
  std::optional<TickBook> decode_ticks(const Binding& b,const Depth& d) {
    View v(d.bytes);
    if (!subscribed_ || !inbound(v,"W") || !symbol(b,v) ||
        !echo(v.get(262),md_id_) || v.get(268)!="2") return {};
    // Body validation requires the two groups to be contiguous immediately
    // after 268, with distinct sides and the 269/270/271 field order.
    const auto start=v.first_index(268);
    if (start==v.size() || v.size()-start<7) return {};
    TickBook book{};
    for (std::size_t i=start+1;i<start+7;i+=3) {
      const auto side=v.at(i),px_field=v.at(i+1),qty_field=v.at(i+2);
      if (side.tag!=269 || px_field.tag!=270 || qty_field.tag!=271) return {};
      auto px=fix::price(b,px_field.value);
      auto qty=fix::number(qty_field.value);
      if (!px || !qty || !*qty) return {};
      if (side.value=="0") { book.bid=*px; book.bid_lots=*qty; }
      else if (side.value=="1") { book.ask=*px; book.ask_lots=*qty; }
      else return {};
    }
    if (!book.bid_lots || !book.ask_lots || book.bid>=book.ask) return {};
    return book;
  }
  std::optional<Book> decode(const Binding& b,const Depth& d) {
    const auto ticks=decode_ticks(b,d);
    if (!ticks) return {};
    const auto tick=decimal(b.reference.instrument.price_tick);
    return Book{tick*ticks->bid,tick*ticks->ask,ticks->bid_lots,ticks->ask_lots};
  }
  std::optional<Order> decode(const Binding& b,const NativeOrder& row) {
    View v(row.bytes);
    if (!inbound(v,"8") || v.count(584) || v.count(790)) return {};
    return report(b,v,false);
  }
  std::optional<Trade> decode(const Binding& b,const NativeTrade& row) {
    View v(row.bytes);
    if (!inbound(v,"8") || v.count(584) || v.count(790) || !symbol(b,v) || !account(b,v) ||
        v.get(150)!="F" || v.get(40)!="2" || v.get(59)!="0" || v.get(77)!="O" ||
        !reference(v.get(11)) || !id(v.get(37)) || !id(v.get(17)) ||
        fix::number(v.get(75))!=b.scope.trading_day || v.count(19) || v.count(41)) return {};
    auto dir=direction(v.get(54));
    auto lots=fix::number(v.get(32)),total=fix::number(v.get(38));
    auto done=fix::number(v.get(14)),left=fix::number(v.get(151));
    auto px=fix::price(b,v.get(31)),limit=fix::price(b,v.get(44));
    if (!dir || !lots || !*lots || !total || *total>INT32_MAX || !px || !limit ||
        !done || *done<*lots || *done>*total || !left || *left!=*total-*done ||
        v.get(39)!=(*left ? "1" : "2") || fix::scaled(v.get(6),9).value_or(0)<=0) return {};
    return Trade{Id(v.get(11)),Id(v.get(37)),Id(v.get(17)),0,*dir,Offset::Open,*px,*lots,
                 Trade::Terms{*total,*done,*limit}};
  }
  std::optional<Instrument> decode_query(const Binding& b,Page p,const NativeInstrument& r) {
    View v(r.bytes);
    const auto& i=b.reference.instrument;
    if (!query_frame(p,v,Query::Instrument,"d",320) || !p.last || !symbol(b,v) ||
        !id(v.get(322)) || v.get(323)!="1" || v.get(15)!=b.reference.currency.code ||
        fix::price(b,v.get(tick_tag_))!=1 ||
        fix::scaled(v.get(231),i.contract_multiplier.scale)!=i.contract_multiplier.coefficient ||
        (v.get(tradable_tag_)!="Y" && v.get(tradable_tag_)!="N")) return {};
    return Instrument{i.price_tick,i.contract_multiplier,v.get(tradable_tag_)=="Y",0};
  }
  std::optional<Funds> decode_query(const Binding& b,Page p,const NativeFunds& r) {
    View v(r.bytes);
    if (!query_frame(p,v,Query::Funds,"BA",909) || !account(b,v) || !id(v.get(908)) ||
        v.get(910)!="3" || v.get(912)!=(p.last ? "Y" : "N") ||
        fix::number(v.get(715))!=b.scope.trading_day) return {};
    Funds f{};
    f.currency=Id(v.get(15));
    f.net_value=fix::scaled(v.get(900),b.reference.currency.minor_units);
    f.margin_excess=fix::scaled(v.get(899),b.reference.currency.minor_units);
    if (!f.net_value || !f.margin_excess) return {};
    return f;
  }
  std::optional<Position> decode_query(const Binding& b,Page p,const NativePosition& r) {
    View v(r.bytes);
    if (!query_frame(p,v,Query::Position,"AP",710) || !p.last || !symbol(b,v) ||
        !account(b,v) || !id(v.get(721)) || v.get(728)!="0" || v.get(727)!="1" ||
        v.get(581)!="1" || v.get(453)!="1" || v.get(448)!=b.user.view() ||
        v.get(447)!="D" || v.get(452)!="3" || fix::number(v.get(715))!=b.scope.trading_day ||
        v.get(702)!="1" || v.get(703)!="SOD" || !fix::price(b,v.get(730)) ||
        v.get(731)!="1" || !fix::price(b,v.get(734)) || v.get(753)!="1" ||
        v.get(707)!="CASH" || !fix::scaled(v.get(708),b.reference.currency.minor_units)) return {};
    auto longs=fix::number(v.get(704)),shorts=fix::number(v.get(705));
    if (!longs || !shorts || (*longs && *shorts)) return {};
    const U lots=*longs+*shorts;
    return Position{*shorts ? Direction::Short : Direction::Long,lots,{},lots,{},{},Id(v.get(721)),0};
  }
  std::optional<Order> decode_query(const Binding& b,Page p,const NativeOrder& r) {
    View v(r.bytes);
    if (!query_frame(p,v,Query::Order,"8",584) || v.get(912)!=(p.last ? "Y" : "N"))
      return {};
    return report(b,v,true);
  }
  std::optional<Trade> decode_query(const Binding& b,Page p,const NativeTrade& r) {
    View v(r.bytes);
    if (!query_frame(p,v,Query::Trade,"AE",568) || v.get(912)!=(p.last ? "Y" : "N") ||
        !symbol(b,v) || !id(v.get(571)) || !id(v.get(17)) || !id(v.get(37)) ||
        v.get(1)!=b.investor.view() || v.get(552)!="1" || v.get(570)!="Y" ||
        v.get(77)!="O" || !fix::timestamp(v.get(60)) || v.count(487) ||
        (v.count(150) && v.get(150)!="F") || v.count(572) || v.count(881) ||
        v.count(856) || v.count(19) ||
        fix::number(v.get(75))!=b.scope.trading_day || !reference(v.get(11))) return {};
    auto dir=direction(v.get(54));
    auto lots=fix::number(v.get(32));
    auto px=fix::price(b,v.get(31));
    if (!dir || !lots || !*lots || !px) return {};
    return Trade{Id(v.get(11)),Id(v.get(37)),Id(v.get(17)),0,*dir,Offset::Open,*px,*lots};
  }
};
}
