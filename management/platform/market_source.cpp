#include "family_admission.hpp"
// Private offline market. The pipe has no order, quote or funding commands.
// Only this process's simulation owner holds an active counter channel.
#include "simulation_v1.hpp"
#include "market_snapshot.hpp"
#include <array>
#include <deque>
#include <functional>
#include <fstream>
#include <sstream>
#include <poll.h>
#include <cerrno>
#include <cstdlib>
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
#ifdef MANAGER_PENDING_ORDER_FIXTURE
    if (permit.term==1 && lane.count) return false; // Exactly one order on the first day.
#endif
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
#ifdef MANAGER_PENDING_ORDER_FIXTURE
    // The private counter accepted the order. Leave it open without
    // fabricating a fill or advancing the owner's completed trade count.
    if (permit.term==1) {
      ++lane.count;
      return false;
    }
#endif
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
struct Timing { U samples{},sum_ns{},max_ns{},max_late_ns{},max_turn_ns{}; };
// Captured by the trading owner at publication, formatted on the pipe thread.
struct Carry {
  I base,carried,position,tail_position;
  U settled,revision;
  S::Exposure tail;
};
struct State {
  U day{},fills{};
  bool full{};
  U version{},available{};
  Timing timing{};
  std::optional<Carry> carry{};
};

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
  Timing timing_{};
  static U nanos(Clock::duration elapsed) {
    return U(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
  }
  // Opt-in pacing for isolated stress runs. Never increase the configured
  // order capacity, bypass funding checks or suppress control turns.
  const bool stress_=[] {
    const auto* flag=std::getenv("GTRADER_MANAGER_STRESS");
    return flag && std::string_view(flag)=="1";
  }();
  std::thread worker_;

  void trade() {
    bool close=false;
    if (active_->terms && net_) {
      const auto& t=active_->terms->tariff;
      // FIFO. First cover yesterday's inventory, then exercise occasional
      // same-day closes. Never use the opening rate for a missing close rate.
      close=overnight_?t.close_yesterday.has_value() && (!stress_ || day_fills_%16==0):
                       (t.close_today.has_value() && day_fills_%3==2);
      if (close && active_->lanes[1]->count==active_->config.partitions[1].order_capacity)
        close=false;
    }
    if ((!close && net_>=U(Book::position_limit)) || !active_->fill(*live_,close?1:0)) return;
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
        const auto start=stress_?Clock::now():Clock::time_point{};
        command_();
        if (stress_) timing_.max_turn_ns=std::max(timing_.max_turn_ns,nanos(Clock::now()-start));
        busy_.store(false);
      }
      if (live_ && Clock::now()>=due) {
        const auto late=stress_?nanos(Clock::now()-due):0;
        const auto now=std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count();
        live_->poll_drains();
        const auto m=live_->sample(0,1,now);
        require(m && !m->state.isolated,"simulation isolated");
        due=Clock::now()+100ms;
        if (!active_->full() && live_->admission_room(3)) {
          const auto start=stress_?Clock::now():Clock::time_point{};
          const auto before=fills_;
          trade();
          if (stress_ && before!=fills_) {
            const U elapsed=nanos(Clock::now()-start);
            ++timing_.samples;
            timing_.sum_ns+=elapsed;
            timing_.max_ns=std::max(timing_.max_ns,elapsed);
            timing_.max_late_ns=std::max(timing_.max_late_ns,late);
          }
          // Burst for interactive checks, then pace the bounded synthetic
          // stream so each generation has over a week of headroom.
          if (stress_) due=Clock::now()+(active_->count<480?5ms:active_->count<900?100ms:1s);
          else if (active_->count>=480) due=Clock::now()+600s;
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
    S::Limits limits{slots,slots*budget,consumer,capacity*slots};
    limits.history_days=RollingAccountsV1::maximum_history;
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
      if (stress_) { result.timing=timing_; timing_={}; }
      if (active_->terms) {
        result.version=active_->terms->tariff.version;
        const auto risk=live_->exposure(active_->terms->tariff.account).value();
#ifdef MANAGER_PENDING_ORDER_FIXTURE
        require(risk.held==1 && risk.filled==fills_,"pending old order lost");
#endif
        result.available=risk.available;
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

  bool capture(S::Revision& draft,S::Retirement* pending) {
    bool ok=false;
    turn([&]{ ok=live_->capture_revision(draft,pending); });
    return ok;
  }

  bool publish(S::Retirement* ticket,U lots,State& applied,S::Revision* revision=nullptr) {
    bool done=false;
    turn([&] {
      const I prior=active_->terms ? (ticket?ticket->statement()->position:
          live_->settled().statement()->position) : 0;
      const I tail_position=I(net_)-prior;
      const I delta=revision?revision->candidate()->statement()->position-prior:0;
      done=revision?live_->publish_revision(*revision,ticket):live_->publish_retirement(*ticket);
      if (!done) return;
      // The session already guarded every later trading day. Carry its
      // signed adjustment into the simulator's current sellable quantity,
      // without modifying any counter's actual buy or sell totals.
      net_=U(I(net_)+delta);
      overnight_=U(I(overnight_)+delta);
      due=std::min(due,Clock::now()+100ms);
      settled_+=lots;
      const auto& s=active_->config.partitions.front().scope;
      const auto risk=live_->exposure(s.account_id);
      require(risk && risk->filled==fills_-settled_ &&
              live_->position(s.account_id,s.venue_id,s.instrument_id)==I(net_),"carry mismatch");
      if (active_->terms) {
        const auto& x=live_->settled().accounts().at(s.account_id);
        require(x.opened_lots+x.closed_lots==settled_,"settled fills mismatch");
        applied={active_->permit.day,fills_,active_->full(),active_->terms->tariff.version,risk->available};
        applied.carry=Carry{x.available,live_->settled().statement()->position,I(net_),tail_position,
                            settled_,live_->settled().revision(),*risk};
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

std::string amounts(const Book::Statement& row) {
  std::ostringstream summary;
  summary<<"|fee_cents="<<row.commission<<"|margin_cents="<<row.used_margin
         <<"|mark_ticks="<<row.mark_ticks<<"|opening="<<row.opening
         <<"|prior_lots="<<row.prior_lots<<"|prior_ticks="<<row.prior_ticks
         <<"|opened="<<row.opened<<"|close_today="<<row.close_today
         <<"|close_yesterday="<<row.close_yesterday<<"|closed_pnl="<<row.closed_pnl
         <<"|mtm_pnl="<<row.mtm_pnl<<"|balance="<<row.balance
         <<"|settled_available="<<row.available<<"|position="<<row.position;
  if (row.adjustment) summary<<"|adjustment="<<row.adjustment;
  return summary.str();
}

std::string evidence(const Book::Close& c) {
  const auto& row=c.row;
  std::ostringstream out;
  out<<"first="<<c.first<<"|cutoff="<<c.through<<"|segments="<<c.segments
     <<"|lots="<<row.opened+row.close_today+row.close_yesterday<<amounts(row);
  return out.str();
}

// The optional final field on the first row is a signed adjustment, never
// replacement inventory. The owner independently derives every amount.
struct Changes {
  std::vector<Book::RevisionDay> days;
  std::vector<std::string_view> expected;

  bool parse(std::string_view chain,const Snapshot& active) {
    while (!chain.empty()) {
      if (days.size()>=Book::maximum_history) return false;
      const auto split=chain.find(';');
      auto row=chain.substr(0,split);
      std::array<std::string_view,3> fields{};
      for (auto& field:fields) {
        const auto sep=row.find('@');
        if (!sep || sep==row.npos) return false;
        field=row.substr(0,sep);
        row.remove_prefix(sep+1);
      }
      U day{},generation{},version{};
      if (!date(fields[0].substr(fields[0].rfind(',')+1),day) ||
          !numeric(fields[1],generation) || !generation || fields[1]!=std::to_string(generation) ||
          !numeric(fields[2],version) || !version || fields[2]!=std::to_string(version) ||
          row.empty() || row.size()>1024) return false;
      auto s=Snapshot::parse(fields[0],day,true);
      if (!s || !active.same_instrument(*s) || !tradable(*s)) return false;
      I adjustment=0;
      if (const auto sep=row.find('@');sep!=row.npos) {
        const auto value=row.substr(sep+1);
        const auto parsed=std::from_chars(value.data(),value.data()+value.size(),adjustment);
        if (!days.empty() || !sep || parsed.ec!=std::errc{} || !adjustment ||
            adjustment < -Book::position_limit || adjustment>Book::position_limit ||
            value!=std::to_string(adjustment)) return false;
        row=row.substr(0,sep);
      }
      days.push_back({generation,version,{s->tariff,s->numerator,s->denominator,s->rounding},
                      I(s->mark_ticks),adjustment});
      expected.push_back(row);
      if (split==chain.npos) return true;
      chain.remove_prefix(split+1);
    }
    return false;
  }
};

struct Batch {
  Plan plan;
  U first{},through{},lots{};
  std::vector<Part> parts;
  std::unique_ptr<S::Retirement> ticket;
  std::string evidence;
  bool attempted{};

  void settle(std::unique_ptr<S::Retirement> captured,const Path& root) {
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
      summary<<amounts(row);
    } else summary<<"|fee_cents="<<lots*fee<<"|margin_cents="<<lots*margin<<"|mark_ticks="<<mark;
    evidence=summary.str();
    parts.clear(); // Release all source pins on the cold thread.
    ticket=std::move(captured);
  }
};

struct Result {
  std::string code,evidence;
  U generation;
  State applied{};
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
  U published_day_{},published_next_{};
  Plan calculating_;
  // Declared last so the cold worker is joined before its batch or root die.
  std::future<Result> worker_;

  void finish_publish() {
    const auto& batch=pending_.front();
    published_day_=batch.plan.day;
    published_next_=batch.plan.next;
    pending_.pop_front(); // Reclaim retired segments and writers off owner.
  }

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

  State state(std::string_view phase="status") {
    auto out=owner_.state();
    // Optional test probe. Only the pipe controller writes, after the
    // in-memory snapshot. No allocation or filesystem call by Owner.
    if (const auto* probe=std::getenv("GTRADER_MANAGER_STRESS");
        probe && std::string_view(probe)=="1") {
      const auto& v=out.timing;
      std::ofstream(root_/"intervals.tsv",std::ios::app)
          <<phase<<' '<<out.fills<<' '<<v.samples<<' '<<v.sum_ns<<' '<<v.max_ns
          <<' '<<v.max_late_ns<<' '<<v.max_turn_ns<<'\n';
    }
    return out;
  }
  U last_cut() const { return last_cut_; }

  Result revise(const Plan& tip,U previous,bool prepared,std::string_view chain) try {
    if (!active_ || worker_.valid()) return {"not_ready",last_cut_};
    const auto* batch=!pending_.empty() && pending_.front().attempted?&pending_.front():nullptr;
    if (prepared ? (!batch || !batch->ticket || batch->plan.day!=tip.day || batch->plan.next!=tip.next)
                 : (batch || published_day_!=tip.day || published_next_!=tip.next))
      return {"wrong_tip",last_cut_};
    Changes edits;
    if (!edits.parse(chain,*active_) || edits.days.back().terms.tariff.day!=tip.day)
      return {"invalid",last_cut_};
    auto* pending=batch?batch->ticket.get():nullptr;
    S::Revision draft;
    if (!owner_.capture(draft,pending) || !S::prepare_revision(draft,previous,edits.days))
      return {"stale",last_cut_};
    const auto suffix=draft.candidate()->closings().last(edits.days.size());
    for (std::size_t i=0;i<suffix.size();++i)
      if (evidence(suffix[i])!=edits.expected[i]) return {"mismatch",last_cut_};
    Result done{"applied",suffix.back().through,evidence(suffix.back())};
    if (!owner_.publish(pending,batch?batch->lots:0,done.applied,&draft)) {
      if (draft.position_conflict()) return {"position_conflict",suffix.back().through};
      return {"stale",last_cut_};
    }
    if (batch) finish_publish();
    return done;
  } catch (const std::exception&) {
    // Fail closed on the attempted revision, never restart the trading owner.
    return {"frozen",last_cut_};
  }

  bool pending_calculation() const { return worker_.valid(); }
  std::optional<std::pair<Plan,Result>> completion(bool wait=false) {
    if (!worker_.valid() || (!wait && worker_.wait_for(0s)!=std::future_status::ready)) return {};
    return std::pair{std::move(calculating_),worker_.get()};
  }

  Result action(const std::string& op,Plan plan,bool multiplex,const std::string& expected) {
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
    if (worker_.valid()) return {"not_ready",last_cut_};
    if (pending_.empty() || pending_.front().plan!=plan) return {"wrong_prefix",last_cut_};
    auto& batch=pending_.front();
    if (op=="settle") {
      if (batch.attempted) return {"duplicate",batch.through};
      // No settlement was submitted when old orders are still pending.
      auto ticket=owner_.capture(batch.through);
      if (!ticket) return {"not_ready",batch.through};
      batch.attempted=true; // No second submit after unknown results.
      // Deque appends preserve the pinned front. Until completion, the main
      // thread can still rotate and append, but cannot read or retire it.
      auto prepare=[&batch,root=root_,captured=std::move(ticket)]() mutable ->Result {
        try {
          batch.settle(std::move(captured),root);
          return {"applied",batch.through,batch.evidence};
        } catch (const std::exception& e) {
          std::cerr<<"Frozen cutoff "<<batch.through<<": "<<e.what()<<'\n';
          return {"frozen",batch.through};
        }
      };
      if (!multiplex) return prepare();
      calculating_=std::move(plan);
      try { worker_=std::async(std::launch::async,std::move(prepare)); }
      catch (const std::exception&) { return {"frozen",batch.through}; }
      return {"started",batch.through};
    }
    if (!batch.ticket) return {"not_ready",batch.through};
    if (plan.current && expected!=batch.evidence) return {"mismatch",batch.through};
    Result done{"applied",batch.through,batch.evidence};
    if (!owner_.publish(batch.ticket.get(),batch.lots,done.applied)) return {"stale",batch.through};
    finish_publish();
    return done;
  }
};

void emit(const std::string& op,const std::string& market,const std::string& day,
          const std::string& token,const Plan& p,const Result& r,const State& observed,U previous=0) {
  const auto& state=r.applied.carry?r.applied:observed;
  const auto write_carry=[&] {
    if (!state.carry) return;
    const auto& c=*state.carry;
    const auto& x=c.tail;
    std::cout<<"|base="<<c.base<<"|settled_lots="<<c.settled<<"|tail_lots="<<x.filled
             <<"|tail_held="<<x.held<<"|tail_fee="<<x.commission<<"|tail_margin="<<x.used_margin
             <<"|tail_frozen="<<x.frozen_margin<<"|tail_frozen_fee="<<x.frozen_fees
             <<"|carried="<<c.carried<<"|live_position="<<c.position<<"|book_revision="<<c.revision
             <<"|tail_position="<<c.tail_position;
  };
  std::cout<<(r.code=="applied" || r.code=="ready"?"ok":"error")
           <<' '<<(op.empty()?"invalid":op)<<' '<<market
           <<' '<<(day.empty()?"0":day)<<' '<<(token.empty()?"0":token)
           <<' '<<state.day<<' '<<state.fills<<' '<<r.generation<<' '<<r.code;
  if (op=="revise" && r.code=="applied") {
    std::cout<<" revision="<<previous+1<<"|active_version="<<state.version
             <<"|available="<<state.available;
    write_carry();
    std::cout<<'|'<<r.evidence;
  } else if (p.current && p.following && state.version) {
    std::cout<<" version="<<p.current->tariff.version<<"|next_version="<<p.following->tariff.version
             <<"|active_version="<<state.version<<"|available="<<state.available;
    write_carry();
    if (!r.evidence.empty()) std::cout<<'|'<<r.evidence;
  } else if (!r.evidence.empty()) std::cout<<' '<<r.evidence;
  std::cout<<std::endl;
}

void serve(std::unique_ptr<Controller>& control,const Path& root,U start,
           const std::string& market,const std::string& line,bool legacy,bool multiplex=false) {
  std::istringstream command(line);
  std::string op,name,day,next,token,current,following,extra,expected;
  Plan p;
  U previous{};
  Result r{"invalid",control?control->last_cut():0};
  if ((command>>op>>name>>day>>next>>token) && date(day,p.day) && date(next,p.next) &&
      numeric(token,p.token) && std::to_string(p.token)==token &&
      (op=="status" || (p.next>p.day && p.token))) {
    if (op=="revise") {
      std::string base,mode,chain;
      if (!legacy && control && name==market && (command>>base>>mode>>chain) && !(command>>extra) &&
          numeric(base,previous) && previous<(U(1)<<62) && base==std::to_string(previous) &&
          (mode=="prepared" || mode=="published"))
        r=control->revise(p,previous,mode=="prepared",chain);
      emit(op,market,day,token,p,r,control?control->state(op):State{start},previous);
      return;
    }
    const bool typed=bool(command>>current);
    bool valid=!typed && legacy;
    if (!legacy && typed && (command>>following) && (op!="publish" || (command>>expected)) && !(command>>extra)) {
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
      if (control) r=control->action(op,p,multiplex,expected);
      else r.code="wrong_plan";
    }
  }
  if (r.code!="started")
    emit(op,market,day,token,p,r,control?control->state(op):State{start},previous);
}

// Multiplex only the private management pipe. All responses are emitted here
// by one thread, identified by action, market, day and token. Neither the
// trading owner nor the settlement worker reads or writes the control pipe.
void multiplexed(std::unique_ptr<Controller>& control,const Path& root,U start,
                 const std::string& market) {
  std::string line;
  std::array<char,8192> buffer{};
  const auto drain=[&](bool wait) {
    if (control) if (auto ready=control->completion(wait)) {
      const auto& [p,r]=*ready;
      emit("settle",market,std::to_string(p.day),std::to_string(p.token),p,r,control->state("settle"));
    }
  };
  for (;;) {
    drain(false);
    pollfd fd{STDIN_FILENO,POLLIN,0};
    const int rc=::poll(&fd,1,control && control->pending_calculation()?2:-1);
    if (rc<0 && errno==EINTR) continue;
    require(rc>=0,"control poll");
    if (!rc) continue;
    const auto n=::read(fd.fd,buffer.data(),buffer.size());
    if (n<0 && errno==EINTR) continue;
    require(n>=0,"control read");
    if (!n) break;
    for (char c:std::string_view(buffer.data(),std::size_t(n))) {
      if (c=='\n') {
        serve(control,root,start,market,line,false,true);
        line.clear();
      } else {
        require(line.size()<(4U<<20),"control size");
        line.push_back(c);
      }
    }
  }
  drain(true);
}
}

int main(int argc,char** argv) try {
  if (argc==2 && std::string_view(argv[1])=="--family-book-v7") return family_admission::OfflineSeries::run(true,true,true,true,true,true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v6") return family_admission::OfflineSeries::run(true,true,true,true,true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v5") return family_admission::OfflineSeries::run(true,true,true,true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v4") return family_admission::OfflineSeries::run(true,true,true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v3") return family_admission::OfflineSeries::run(true,true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-admission-v4") return family_admission::OfflineSeries::run(true,false,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v2") return family_admission::OfflineSeries::run(true,true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-admission-v3") return family_admission::OfflineSeries::run(true,false,true);
  if (argc==2 && std::string_view(argv[1])=="--family-book-v1") return family_admission::OfflineSeries::run(true,true);
  if (argc==2 && std::string_view(argv[1])=="--family-admission-v1") return family_admission::OfflineSeries::run(false);
  if (argc==2 && std::string_view(argv[1])=="--family-admission-v2") return family_admission::OfflineSeries::run(true);
  // The management service never supplies this switch. Its default mode
  // cannot silently create a fixed-rate account from a truncated command.
  const bool legacy=argc==5 && std::string_view(argv[4])=="--legacy-fixture";
  const bool multiplex=argc==5 && std::string_view(argv[4])=="--multiplex";
  require(argc==4 || legacy || multiplex,"usage: manager_market_source PRIVATE_NEW_DIRECTORY MARKET YYYYMMDD");
  const std::string market=argv[2];
  U day{};
  require(code(market) && date(argv[3],day),"invalid market or day");
  umask(0077);
  require(std::filesystem::create_directory(argv[1]),"new private directory required");
  std::unique_ptr<Controller> control;
  std::string line;
  if (multiplex) multiplexed(control,argv[1],day,market);
  else while (std::getline(std::cin,line)) serve(control,argv[1],day,market,line,legacy);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"Market source stopped: "<<e.what()<<'\n';
  return 1;
}
