// Private offline market. The pipe has no order, quote or funding commands.
// Only this process's simulation owner holds an active counter channel.
#include "simulation_v1.hpp"
#include "market_snapshot.hpp"
#include <array>
#include <deque>
#include <functional>
#include <sstream>
#include <sys/stat.h>

namespace {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
using Counter=FencedCounterV1;
constexpr U opening=100000000, margin=100, fee=2, mark=99, consumer=18;
constexpr U pending_limit=3, capacity=1536, budget=(1ULL<<20)+(capacity<<15);
// Each pending day may seal two segments. A published day can also
// leave a post-cutoff tail awaiting the next cutoff. Keep a live slot.
constexpr U slots=2*pending_limit+2;
using namespace market_source;
using Terms=std::optional<Snapshot>;
using I=std::int64_t;

// Validate the same exact minor-unit bound as marketwire before any
// activation. In particular, a sub-minor tick cannot enter a live ledger.
bool tradable(const Snapshot& s) {
  auto r=initial().partitions.front().reference;
  s.set_units(r);
  const auto unit=R::turnover(1,r.instrument,r.currency);
  return unit && *unit && std::max(s.tariff.fill_ticks,s.mark_ticks)<=UINT64_MAX/capacity/ *unit;
}

Config layout(U day,std::string_view market,const Terms& tariff) {
  // Bind the full validated 24-character market code to every replay and
  // receipt, even across independent directories. Each 12-digit base-40
  // chunk fits one uint64. Zero is reserved and no character maps to zero.
  auto encode=[](std::string_view chunk) {
    U n=0;
    for (auto ch:chunk) n=40*n+alphabet.find(ch)+1;
    return n+1;
  };
  Config c=initial();
  c.group.tenant=encode(market.substr(0,12));
  c.group.partition=market.size()>12?encode(market.substr(12)):1;
  c.group.generation=day*100;
  c.coalesce_archive=true;
  c.memory_budget_bytes=budget;
  c.generation_orders=capacity;
  auto& p=c.partitions.front();
  p.scope.tenant_id=p.reference.book.tenant_id=p.strategy.source.tenant=c.group.tenant;
  p.scope.partition_key=c.group.partition;
  p.scope.trading_day=day;
  p.order_capacity=p.strategy.max_sequence=capacity;
  if (tariff) {
    const auto& f=*tariff;
    p.scope.account_id=p.reference.book.account_id=p.strategy.account=f.tariff.account;
    auto& i=p.reference.instrument;
    const std::string_view contract=f.contract;
    c.price.instrument_id=i.instrument_id=p.scope.instrument_id=p.strategy.instrument=
        encode(contract.substr(0,12));
    i.revision=contract.size()>12?encode(contract.substr(12)):1;
    f.set_units(p.reference);
    c.price.price_ticks=p.strategy.threshold_ticks=I(f.tariff.fill_ticks);
    // Separate, bounded synthetic receivers for the two sides. Preserve
    // the same total slot budget and never turn an intended close into a short.
    p.order_capacity=p.strategy.max_sequence=capacity*2/3;
    auto sell=p;
    sell.order_capacity=sell.strategy.max_sequence=capacity/3;
    sell.strategy.side=contracts::Side::Sell;
    sell.strategy.intent_id_base+=capacity;
    sell.scope.venue_session_id+=3;
    sell.scope.producer_id=101;
    sell.correction_producer=102;
    sell.strategy.source.feed=++sell.scope.feed_id;
    ++sell.order;
    ++sell.plan;
    ++sell.reservation;
    c.partitions.push_back(std::move(sell));
  }
  return c;
}

R::Funding funding(const Config& config,const Terms& terms) {
  const auto& p=config.partitions.front();
  if (!terms) return {config.group,10,p.reference.currency,opening,margin,fee};
  const auto& t=terms->tariff;
  return {config.group,t.account,p.reference.currency,terms->initial,t.risk_margin,t.reserve_fee()};
}

struct Lane {
  Counter venue;
  std::optional<Counter::Channel> channel;
  U count{};
  explicit Lane(const BusinessPartitionV1& p):venue(p.scope,p.limit,p.order_capacity,p.order_capacity*8) {}
};

struct Segment {
  Config config;
  S::Permit permit;
  Terms terms;
  std::vector<std::unique_ptr<Lane>> lanes;
  U count{};
  std::optional<S::Source> source;

  Segment(Config c,U term,Terms snapshot):config(std::move(c)),
      permit{config.group,config.partitions.front().scope.trading_day,term,term*1000000},
      terms(std::move(snapshot)) {
    for (const auto& p:config.partitions) lanes.push_back(std::make_unique<Lane>(p));
  }

  bool full() const { return lanes[0]->count==config.partitions[0].order_capacity; }

  bool fill(S& live,U binding) {
    const auto& p=config.partitions[binding];
    auto& lane=*lanes[binding];
    if (lane.count==p.order_capacity) return false;
    runtime::HotPathIoScopeV1 hot;
    if (terms) {
      const auto& f=terms->tariff;
      const auto cost=f.risk_margin+f.reserve_fee();
      const auto cash=live.exposure(f.account);
      require(bool(cash),"simulation exposure");
      // An unaffordable synthetic order leaves both the owner and the
      // quote sequence available for the next settlement or parameter change.
      if (cash->available<cost || count>=terms->initial/cost) return false;
    }
    const U seq=lane.count+1, t=permit.valid_from_ns+(count+1)*10;
    const I ticks=terms?I(terms->tariff.fill_ticks):I(mark);
    const I bid=ticks-(binding==0);
    strategy_sim::NormalizedTopOfBookV1 q{p.strategy.source,seq,p.scope.venue_id,p.scope.instrument_id,
        t+1,t+2,{2,1,std::uint32_t(permit.day)},bid,bid+1,2,4};
    S::Handle handle{};
    MemoryRouteFactV1 submit{};
    require(live.quote(binding,q,t+3,t+3,handle)==B::Reserved &&
            live.submit(handle,t+4,submit)==B::Submitted,"simulation admission");
    require(lane.venue.try_command(*lane.channel,permit.term,p.scope,submit,
            {t+1,t+2,t+3,p.strategy.max_age_ns},t+4)==CounterDispatchV1::Applied,"venue admission");
    const auto& plan=submit.plan;
    MemoryRouteFactV1 trade{0,MemoryRouteKindV1::Fill,plan,seq,seq+1,plan.order_id,plan.order_id,0,1,ticks};
    require(lane.venue.try_report(p.scope,trade)==CounterDispatchV1::Applied &&
            live.report(handle,p.scope,trade,t+5)==B::Reported,"simulation fill");
    ++lane.count;
    ++count;
    return true;
  }
};

using Part=std::unique_ptr<Segment>;
struct State { U day{},fills{}; bool full{}; U version{},available{}; };

// A single producer transfers one bounded control turn at a time. Only the
// pipe side waits for acknowledgement. It also owns all heavy destruction.
class Owner {
  std::unique_ptr<S> live_;
  Part active_;
  U fills_{},settled_{},net_{},overnight_{},day_fills_{};
  std::function<void()> command_;
  std::exception_ptr failure_;
  std::atomic<bool> busy_{},stop_{},failed_{};
  Clock::time_point due{};
  std::thread worker_;

  void trade() {
    bool close=false;
    if (active_->terms && net_) {
      const auto& t=active_->terms->tariff;
      // FIFO. First cover yesterday's inventory, then exercise occasional
      // same-day closes. Never use the opening rate for a missing close rate.
      close=overnight_?t.close_yesterday.has_value():
                       (t.close_today.has_value() && day_fills_%3==2);
      if (close && active_->lanes[1]->count==active_->config.partitions[1].order_capacity)
        close=false;
    }
    if (!active_->fill(*live_,close?1:0)) return;
    if (close) {
      if (overnight_) --overnight_;
      --net_;
    } else ++net_;
    ++day_fills_;
    ++fills_;
  }

  void run() noexcept try {
    while (!stop_.load()) {
      if (busy_.load()) {
        command_();
        busy_.store(false);
      }
      if (live_ && Clock::now()>=due) {
        const auto now=std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
        live_->poll_drains();
        const auto m=live_->sample(0,1,now);
        require(m && !m->state.isolated,"simulation isolated");
        due=Clock::now()+100ms;
        if (!active_->full() && live_->admission_room(3)) {
          trade();
          // Burst for interactive checks, then pace the bounded synthetic
          // stream so each generation has over a week of headroom.
          if (active_->count>=480) due=Clock::now()+600s;
          else if (active_->count>=120) due=Clock::now()+10s;
        }
      }
      std::this_thread::sleep_for(1ms);
    }
  } catch (...) {
    failure_=std::current_exception();
    failed_.store(true);
  }

  void turn(std::function<void()> f) {
    command_=std::move(f);
    busy_.store(true);
    while (busy_.load()) {
      if (failed_.load()) std::rethrow_exception(failure_);
      std::this_thread::sleep_for(100us);
    }
    command_={};
  }

  void begin() {
    for (auto& lane:active_->lanes) {
      auto& end=lane->venue;
      lane->channel.emplace(end.activate(end.cut().value(),active_->permit.term,0,1).value());
    }
    trade();
    due=Clock::now()+100ms;
  }

public:
  Owner():worker_([this]{run();}) {}
  ~Owner() { stop_.store(true); worker_.join(); }

  void start(const Config& c,const Path& primary,const Terms& snapshot) {
    auto first=std::make_unique<Segment>(c,1,snapshot);
    const auto terms=funding(c,snapshot);
    const S::Limits limits{slots,slots*budget,consumer,capacity*slots};
    turn([&] {
      active_=std::move(first);
      live_=snapshot?S::start_daily(c,active_->permit,limits,terms,snapshot->tariff,primary):
                     S::start(c,active_->permit,limits,{&terms,1},primary);
      require(bool(live_),"market start");
      begin();
    });
  }

  State state() {
    State result;
    turn([&] {
      result={active_->permit.day,fills_,active_->full()};
      if (active_->terms) {
        result.version=active_->terms->tariff.version;
        result.available=live_->exposure(active_->terms->tariff.account).value().available;
      }
    });
    return result;
  }

  Part rotate(Part next,S::Prepared& standby) {
    bool ready=false;
    turn([&] {
      const auto* tariff=next->terms?&next->terms->tariff:nullptr;
      if (!live_->admission_room(3) || !live_->arm(standby,tariff)) return;
      require(live_->advance(next->permit.valid_from_ns),"switch");
      if (tariff && tariff->day!=active_->terms->tariff.day) {
        overnight_=net_;
        day_fills_=0;
      }
      active_.swap(next);
      for (auto& lane:next->lanes) require(lane->venue.revoke(*lane->channel),"seal venue");
      next->source=live_->source(next->config.group.generation).value();
      begin();
      ready=true;
    });
    if (!ready) return {};
    return next;
  }

  std::unique_ptr<S::Retirement> capture(U through) {
    std::unique_ptr<S::Retirement> ticket;
    turn([&]{
      ticket=live_->capture_retirement(through);
      due=std::min(due,Clock::now()+100ms);
    });
    return ticket;
  }

  bool publish(S::Retirement& ticket,U lots) {
    bool done=false;
    turn([&] {
      done=live_->publish_retirement(ticket);
      if (!done) return;
      due=std::min(due,Clock::now()+100ms);
      settled_+=lots;
      const auto& s=active_->config.partitions.front().scope;
      const auto risk=live_->exposure(s.account_id);
      require(risk && !risk->held && risk->filled==fills_-settled_ &&
              live_->position(s.account_id,s.venue_id,s.instrument_id)==I(net_),"carry mismatch");
      if (active_->terms) {
        const auto& x=live_->settled().accounts().at(s.account_id);
        require(x.opened_lots+x.closed_lots==settled_,"settled fills mismatch");
      } else {
        require(risk->available==opening-(fee+margin)*fills_ &&
                live_->settled().accounts().at(10).opened_lots==settled_,"carry mismatch");
      }
    });
    return done;
  }
};

// The expected cut comes exclusively from the revoked counter, independently
// of the owner's archive. Reconcile both directions, including idle lanes.
std::unique_ptr<D> reconcile(Segment& part,const Path& dir) {
  const auto& c=part.config;
  const auto& p=c.partitions.front();
  const auto& scope=p.scope;
  const U lots=part.count;
  const I ticks=part.terms?I(part.terms->tariff.fill_ticks):I(mark);
  std::vector<R::OrderCut> orders;
  std::vector<Counter::History> histories;
  std::vector<Counter*> ends;
  I net=0;
  for (U binding=0;binding<part.lanes.size();++binding) {
    auto& lane=*part.lanes[binding];
    ends.push_back(&lane.venue);
    auto& history=histories.emplace_back(lane.venue.history().value());
    const auto& cut=history.cut;
    const auto& route=c.partitions[binding];
    const I sign=binding?-1:1;
    require(cut.scope==route.scope && cut.term==part.permit.term && !cut.isolated && !cut.reserved &&
            cut.orders==lane.count && cut.position==sign*I(lane.count) && cut.facts==2*lane.count,
            "incomplete counter");
    net+=cut.position;
    for (U i=0;i<lane.count;++i) {
      const auto& command=history.facts()[2*i];
      const auto& fill=history.facts()[2*i+1];
      const auto& plan=command.plan;
      require(command.kind==MemoryRouteKindV1::Submit && command.quote_sequence==i+1 &&
              plan.account_id==scope.account_id && plan.venue_id==scope.venue_id &&
              plan.instrument_id==scope.instrument_id && plan.side==route.strategy.side && plan.lots==1 &&
              fill.kind==MemoryRouteKindV1::Fill && fill.plan==plan && fill.quote_sequence==i+1 &&
              fill.lots==1 && fill.price_ticks==ticks,"counter mismatch");
      orders.push_back({plan.account_id,plan.venue_id,plan.instrument_id,plan.order_id,
                        plan.reservation_id,plan.intent_id,{0,1,0,U(ticks),0,sign,true,false,false,false,false,0}});
    }
  }
  require(orders.size()==lots,"missing fills");
  require(std::filesystem::create_directory(dir),"private receipt directory");
  auto pin=std::make_shared<S::Source>(part.source.value());
  const U tip=pin->progress().published;
  auto origin=pin->copy(dir/"origin"),local=pin->copy(dir/"local");
  require(tip && origin && local && origin->cut.attempted==tip,"archive");
  R::BudgetPool pool(2*budget);
  auto replay=pin->verify(dir/"local",*local,tip,pool);
  require(bool(replay),"owner verification");
  replay->advance(UINT64_MAX);
  const auto terms=funding(c,part.terms);
  const U paid=terms.fee_per_lot*lots,used=terms.margin_per_lot*lots;
  R::AccountCut account{terms,{tip,lots,0,terms.opening_balance-paid,terms.opening_balance-paid-used,
                               used,0,paid,0},p.limit};
  R::PositionCut position{scope.account_id,scope.venue_id,scope.instrument_id,net};
  R::Reconciliation proof{*origin,c.group.generation,part.permit.day,{&account,1},{&position,1},
                          orders,histories};
  auto receipt=D::prepare_current(*replay,consumer,dir/"local",proof,ends,
      [origin,weak=std::weak_ptr<S::Source>(pin)] {
        auto src=weak.lock();
        return src && src->progress().published==origin->cut.attempted ? origin : std::nullopt;
      },pool,budget/8);
  require(receipt && receipt->key().ordinal==tip && receipt->status()==D::Status::Ready,
          "receipt verification");
  Sink sink(dir,budget/8+6*sizeof(U));
  auto status=receipt->submit_once(sink,dir);
  if (status==D::Status::Unknown) status=receipt->resolve(sink);
  require(status==D::Status::Confirmed,"receipt unresolved");
  return receipt;
}

struct Plan {
  U day{},next{},token{};
  Terms current,following;
  bool operator==(const Plan&) const=default;
};

struct Batch {
  Plan plan;
  U first{},through{},lots{};
  std::vector<Part> parts;
  std::unique_ptr<S::Retirement> ticket;
  std::string evidence;
  bool attempted{};

  void settle(Owner& owner,const Path& root) {
    attempted=true; // No second submit after an unknown or interrupted result.
    auto captured=owner.capture(through);
    require(bool(captured),"unavailable retirement");
    std::vector<std::unique_ptr<D>> receipts;
    std::vector<const D*> refs;
    for (auto& part:parts) {
      auto r=reconcile(*part,root/("receipt-"+std::to_string(part->permit.term)));
      lots+=part->count;
      refs.push_back(r.get());
      receipts.push_back(std::move(r));
    }
    const auto& f=plan.current;
    const Book::Mark close{parts.back()->config.partitions.front().reference.instrument,
                           f?I(f->mark_ticks):I(mark)};
    std::optional<Book::DayEnd> end;
    if (f) end=Book::DayEnd{f->tariff,f->numerator,f->denominator,f->rounding};
    require(S::prepare_retirement(*captured,refs,{&close,1},end?&*end:nullptr),"unverified retirement");
    std::ostringstream summary;
    summary<<"first="<<first<<"|cutoff="<<through<<"|segments="<<parts.size()<<"|lots="<<lots;
    if (f) {
      const auto row=captured->statement().value();
      require(row.day==plan.day && row.version==f->tariff.version &&
              row.opened+row.close_today+row.close_yesterday==lots,"statement mismatch");
      summary<<"|fee_cents="<<row.commission<<"|margin_cents="<<row.used_margin
             <<"|mark_ticks="<<row.mark_ticks<<"|opening="<<row.opening
             <<"|prior_lots="<<row.prior_lots<<"|prior_ticks="<<row.prior_ticks
             <<"|opened="<<row.opened<<"|close_today="<<row.close_today
             <<"|close_yesterday="<<row.close_yesterday<<"|closed_pnl="<<row.closed_pnl
             <<"|mtm_pnl="<<row.mtm_pnl<<"|balance="<<row.balance
             <<"|settled_available="<<row.available<<"|position="<<row.position;
    } else summary<<"|fee_cents="<<lots*fee<<"|margin_cents="<<lots*margin<<"|mark_ticks="<<mark;
    evidence=summary.str();
    parts.clear(); // Release all source pins on the cold thread.
    ticket=std::move(captured);
  }
};

struct Result {
  std::string code,evidence;
  U generation;
  Result(std::string c,U g,std::string e={}):code(std::move(c)),evidence(std::move(e)),generation(g) {}
};

// A roll closes the post-cutoff tail. It belongs to the next *continuous*
// prefix even when that prefix straddles two distinct venue trading days.
class Controller {
  Path root_;
  Config config_;
  Terms active_;
  Owner owner_;
  U term_=1,last_cut_{};
  std::optional<Plan> awaiting_roll_;
  std::vector<Part> tail_;
  std::deque<Batch> pending_;

  bool rotate(U day,const Terms& terms) {
    auto config=S::successor(config_,day).value();
    if (terms) {
      config.price.price_ticks=I(terms->tariff.fill_ticks);
      for (auto& p:config.partitions) p.strategy.threshold_ticks=I(terms->tariff.fill_ticks);
    }
    auto fresh=std::make_unique<Segment>(config,term_+1,terms);
    auto standby=S::prepare(config,fresh->permit,root_/("primary-"+std::to_string(term_+1)));
    if (!standby) return false;
    auto prior=owner_.rotate(std::move(fresh),*standby);
    if (!prior) return false;
    tail_.push_back(std::move(prior));
    config_=std::move(config);
    active_=terms;
    ++term_;
    return true;
  }

public:
  Controller(Path path,U day,std::string_view market,const Terms& initial_terms):
      root_(std::move(path)),config_(layout(day,market,initial_terms)),active_(initial_terms) {
    owner_.start(config_,root_/"primary-1",active_);
  }

  State state() { return owner_.state(); }
  U last_cut() const { return last_cut_; }

  Result action(const std::string& op,Plan plan) {
    if (bool(active_)!=bool(plan.current)) return {"wrong_mode",last_cut_};
    if (op=="status") return {state().full?"capacity":"ready",last_cut_};
    const U today=config_.partitions.front().scope.trading_day;
    if (op=="cutoff") {
      if (plan.day!=today) return {"wrong_day",last_cut_};
      if (awaiting_roll_) return {"duplicate",last_cut_};
      if (pending_.size()>=pending_limit) return {"capacity",last_cut_};
      if (active_ && (!active_->same_instrument(*plan.current) ||
          active_->tariff!=plan.current->tariff)) return {"wrong_terms",last_cut_};
      if (!rotate(plan.day,plan.following)) return {"standby",last_cut_};
      auto& batch=pending_.emplace_back();
      batch.plan=plan;
      batch.parts.swap(tail_);
      batch.first=batch.parts.front()->config.group.generation;
      last_cut_=batch.through=batch.parts.back()->config.group.generation;
      awaiting_roll_=plan;
      return {"applied",last_cut_};
    }
    if (op=="roll") {
      if (!awaiting_roll_ || *awaiting_roll_!=plan || today!=plan.day)
        return {"wrong_plan",last_cut_};
      if (!rotate(plan.next,plan.following)) return {"standby",last_cut_};
      awaiting_roll_.reset();
      return {"applied",last_cut_};
    }
    if (op!="settle" && op!="publish") return {"invalid",last_cut_};
    if (pending_.empty() || pending_.front().plan!=plan) return {"wrong_prefix",last_cut_};
    auto& batch=pending_.front();
    if (op=="settle") {
      if (batch.attempted) return {"duplicate",batch.through};
      try { batch.settle(owner_,root_); }
      catch (const std::exception& e) {
        std::cerr<<"Frozen cutoff "<<batch.through<<": "<<e.what()<<'\n';
        return {"frozen",batch.through};
      }
      return {"applied",batch.through,batch.evidence};
    }
    if (!batch.ticket) return {"not_ready",batch.through};
    if (!owner_.publish(*batch.ticket,batch.lots)) return {"stale",batch.through};
    Result done{"applied",batch.through,batch.evidence};
    pending_.pop_front(); // Retired writers and FIFO layers are reclaimed here.
    return done;
  }
};

void serve(std::unique_ptr<Controller>& control,const Path& root,U start,
           const std::string& market,const std::string& line,bool legacy) {
  std::istringstream command(line);
  std::string op,name,day,next,token,current,following,extra;
  Plan p;
  Result r{"invalid",control?control->last_cut():0};
  if ((command>>op>>name>>day>>next>>token) && date(day,p.day) && date(next,p.next) &&
      numeric(token,p.token) && std::to_string(p.token)==token &&
      (op=="status" || (p.next>p.day && p.token))) {
    const bool typed=bool(command>>current);
    bool valid=!typed && legacy;
    if (!legacy && typed && (command>>following) && !(command>>extra)) {
      p.current=Snapshot::parse(current,p.day,true);
      p.following=Snapshot::parse(following,p.next,false);
      valid=p.current && p.following && p.current->same_instrument(*p.following) &&
          p.current->mark_ticks==p.following->tariff.fill_ticks &&
          p.current->tariff.version!=p.following->tariff.version &&
          tradable(*p.current) && tradable(*p.following);
    }
    if (name!=market) r.code="wrong_market";
    else if (valid) {
      if (!control && (!typed || (op=="cutoff" && p.day==start)))
        control=std::make_unique<Controller>(root,start,market,p.current);
      if (control) r=control->action(op,p);
      else r.code="wrong_plan";
    }
  }
  const auto state=control?control->state():State{start};
  std::cout<<(r.code=="applied" || r.code=="ready"?"ok":"error")
           <<' '<<(op.empty()?"invalid":op)<<' '<<market
           <<' '<<(day.empty()?"0":day)<<' '<<(token.empty()?"0":token)
           <<' '<<state.day<<' '<<state.fills<<' '<<r.generation<<' '<<r.code;
  if (p.current && p.following && state.version) {
    std::cout<<" version="<<p.current->tariff.version<<"|next_version="<<p.following->tariff.version
             <<"|active_version="<<state.version<<"|available="<<state.available;
    if (!r.evidence.empty()) std::cout<<'|'<<r.evidence;
  } else if (!r.evidence.empty()) std::cout<<' '<<r.evidence;
  std::cout<<std::endl;
}
}

int main(int argc,char** argv) try {
  // The management service never supplies this switch. Its default mode
  // cannot silently create a fixed-rate account from a truncated command.
  const bool legacy=argc==5 && std::string_view(argv[4])=="--legacy-fixture";
  require(argc==4 || legacy,"usage: manager_market_source PRIVATE_NEW_DIRECTORY MARKET YYYYMMDD");
  const std::string market=argv[2];
  U day{};
  require(code(market) && date(argv[3],day),"invalid market or day");
  umask(0077);
  require(std::filesystem::create_directory(argv[1]),"new private directory required");
  std::unique_ptr<Controller> control;
  std::string line;
  while (std::getline(std::cin,line)) serve(control,argv[1],day,market,line,legacy);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"Market source stopped: "<<e.what()<<'\n';
  return 1;
}
