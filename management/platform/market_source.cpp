// Private offline market. The pipe has no order, quote or funding commands.
// Only this process's simulation owner holds an active counter channel.
#include "simulation_v1.hpp"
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
constexpr std::string_view alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";

Config layout(U day,std::string_view market) {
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
  return c;
}

R::Funding funding(const Config& config) {
  return {config.group,10,config.partitions.front().reference.currency,opening,margin,fee};
}

struct Segment {
  Config config;
  S::Permit permit;
  Counter venue;
  std::optional<Counter::Channel> channel;
  U count{};
  std::optional<S::Source> source;

  Segment(Config c,U term):config(std::move(c)),
      permit{config.group,config.partitions.front().scope.trading_day,term,term*1000000},
      venue(config.partitions.front().scope,config.partitions.front().limit,capacity,capacity*8) {}

  void fill(S& live) {
    const auto& p=config.partitions.front();
    const U seq=count+1, t=permit.valid_from_ns+seq*10;
    runtime::HotPathIoScopeV1 hot;
    strategy_sim::NormalizedTopOfBookV1 q{p.strategy.source,seq,7,99,t+1,t+2,
        {2,1,std::uint32_t(permit.day)},98,99,2,4};
    S::Handle handle{};
    MemoryRouteFactV1 submit{};
    require(live.quote(0,q,t+3,t+3,handle)==B::Reserved &&
            live.submit(handle,t+4,submit)==B::Submitted,"simulation admission");
    require(venue.try_command(*channel,permit.term,p.scope,submit,{t+1,t+2,t+3,p.strategy.max_age_ns},t+4)
            ==CounterDispatchV1::Applied,"venue admission");
    const auto& plan=submit.plan;
    MemoryRouteFactV1 trade{0,MemoryRouteKindV1::Fill,plan,seq,seq+1,plan.order_id,plan.order_id,0,1,mark};
    require(venue.try_report(p.scope,trade)==CounterDispatchV1::Applied &&
            live.report(handle,p.scope,trade,t+5)==B::Reported,"simulation fill");
    ++count;
  }
};

using Part=std::unique_ptr<Segment>;
struct State { U day{},fills{}; bool full{}; };

// A single producer transfers one bounded control turn at a time. Only the
// pipe side waits for acknowledgement. It also owns all heavy destruction.
class Owner {
  std::unique_ptr<S> live_;
  Part active_;
  U fills_{},settled_{};
  std::function<void()> command_;
  std::exception_ptr failure_;
  std::atomic<bool> busy_{},stop_{},failed_{};
  Clock::time_point due{};
  std::thread worker_;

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
        if (active_->count<capacity && live_->admission_room(3)) {
          active_->fill(*live_);
          ++fills_;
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
    auto& end=active_->venue;
    active_->channel.emplace(end.activate(end.cut().value(),active_->permit.term,0,1).value());
    active_->fill(*live_);
    ++fills_;
    due=Clock::now()+100ms;
  }

public:
  Owner():worker_([this]{run();}) {}
  ~Owner() { stop_.store(true); worker_.join(); }

  void start(const Config& c,const Path& primary) {
    auto first=std::make_unique<Segment>(c,1);
    const auto terms=funding(c);
    turn([&] {
      active_=std::move(first);
      live_=S::start(c,active_->permit,{slots,slots*budget,consumer,opening/(margin+fee)},
                     {&terms,1},primary);
      require(bool(live_),"market start");
      begin();
    });
  }

  State state() {
    State result;
    turn([&]{ result={active_->permit.day,fills_,active_->count==capacity}; });
    return result;
  }

  Part rotate(Part next,S::Prepared& standby) {
    bool ready=false;
    turn([&] {
      if (!live_->admission_room(3) || !live_->arm(standby)) return;
      require(live_->advance(next->permit.valid_from_ns),"switch");
      active_.swap(next);
      require(next->venue.revoke(*next->channel),"seal venue");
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
      const auto risk=live_->exposure(10);
      require(risk && !risk->held && risk->filled==fills_-settled_ &&
              risk->available==opening-(fee+margin)*fills_ &&
              live_->position(10,7,99)==std::int64_t(fills_) &&
              live_->settled().accounts().at(10).opened_lots==settled_,"carry mismatch");
    });
    return done;
  }
};

// The expected cut comes exclusively from the revoked counter, independently
// of the owner's archive. This simulation admits one full buy fill per quote.
std::unique_ptr<D> reconcile(Segment& part,const Path& dir) {
  const auto& c=part.config;
  const auto& p=c.partitions.front();
  auto history=part.venue.history().value();
  const auto& cut=history.cut;
  const auto lots=cut.orders;
  require(cut.scope==p.scope && cut.term==part.permit.term && !cut.isolated && !cut.reserved &&
          lots && lots==part.count && cut.position==std::int64_t(lots) && cut.facts==2*lots,
          "incomplete counter");
  std::vector<R::OrderCut> orders;
  for (U i=0;i<lots;++i) {
    const auto& command=history.facts()[2*i];
    const auto& fill=history.facts()[2*i+1];
    const auto& plan=command.plan;
    require(command.kind==MemoryRouteKindV1::Submit && command.quote_sequence==i+1 &&
            plan.account_id==10 && plan.venue_id==7 && plan.instrument_id==99 &&
            plan.side==contracts::Side::Buy && plan.lots==1 &&
            fill.kind==MemoryRouteKindV1::Fill && fill.plan==plan && fill.quote_sequence==i+1 &&
            fill.lots==1 && fill.price_ticks==mark,"counter mismatch");
    orders.push_back({10,7,99,plan.order_id,plan.reservation_id,plan.intent_id,
                      {0,1,0,mark,0,1,true,false,false,false,false,0}});
  }
  require(std::filesystem::create_directory(dir),"private receipt directory");
  auto pin=std::make_shared<S::Source>(part.source.value());
  const U tip=pin->progress().published;
  auto origin=pin->copy(dir/"origin"),local=pin->copy(dir/"local");
  require(tip && origin && local && origin->cut.attempted==tip,"archive");
  R::BudgetPool pool(2*budget);
  auto replay=pin->verify(dir/"local",*local,tip,pool);
  require(bool(replay),"owner verification");
  replay->advance(UINT64_MAX);
  R::AccountCut account{funding(c),{tip,lots,0,opening-fee*lots,opening-(fee+margin)*lots,
                                    margin*lots,0,fee*lots,0},p.limit};
  R::PositionCut position{10,7,99,std::int64_t(lots)};
  R::Reconciliation proof{*origin,c.group.generation,part.permit.day,{&account,1},{&position,1},
                          orders,{&history,1}};
  std::array ends{&part.venue};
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
    const RollingAccountsV1::Mark close{parts.back()->config.partitions.front().reference.instrument,mark};
    require(S::prepare_retirement(*captured,refs,{&close,1}),"unverified retirement");
    std::ostringstream summary;
    summary<<"first="<<first<<"|cutoff="<<through<<"|segments="<<parts.size()
           <<"|lots="<<lots<<"|fee_cents="<<lots*fee<<"|margin_cents="<<lots*margin
           <<"|mark_ticks="<<mark;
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
  Owner owner_;
  U term_=1,last_cut_{};
  std::optional<Plan> awaiting_roll_;
  std::vector<Part> tail_;
  std::deque<Batch> pending_;

  bool rotate(U day) {
    auto config=S::successor(config_,day).value();
    auto fresh=std::make_unique<Segment>(config,term_+1);
    auto standby=S::prepare(config,fresh->permit,root_/("primary-"+std::to_string(term_+1)));
    if (!standby) return false;
    auto prior=owner_.rotate(std::move(fresh),*standby);
    if (!prior) return false;
    tail_.push_back(std::move(prior));
    config_=std::move(config);
    ++term_;
    return true;
  }

public:
  Controller(Path path,U day,std::string_view market):root_(std::move(path)),config_(layout(day,market)) {
    owner_.start(config_,root_/"primary-1");
  }

  State state() { return owner_.state(); }
  U last_cut() const { return last_cut_; }

  Result action(const std::string& op,Plan plan) {
    if (op=="status") return {state().full?"capacity":"ready",last_cut_};
    const U today=config_.partitions.front().scope.trading_day;
    if (op=="cutoff") {
      if (plan.day!=today) return {"wrong_day",last_cut_};
      if (awaiting_roll_) return {"duplicate",last_cut_};
      if (pending_.size()>=pending_limit) return {"capacity",last_cut_};
      if (!rotate(plan.day)) return {"standby",last_cut_};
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
      if (!rotate(plan.next)) return {"standby",last_cut_};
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

bool numeric(std::string_view text,U& value) {
  const auto result=std::from_chars(text.begin(),text.end(),value);
  return result.ec==std::errc{} && result.ptr==text.end();
}
bool date(std::string_view text,U& value) {
  return text.size()==8 && numeric(text,value) && value>=10000000 &&
         contracts::TradingDayV1{2,1,std::uint32_t(value)}.valid();
}
void serve(Controller& control,const std::string& market,const std::string& line) {
  std::istringstream command(line);
  std::string op,name,day,next,token,extra;
  Plan p;
  Result r{"invalid",control.last_cut()};
  if ((command>>op>>name>>day>>next>>token) && !(command>>extra) &&
      date(day,p.day) && date(next,p.next) && numeric(token,p.token) && std::to_string(p.token)==token &&
      (op=="status" || (p.next>p.day && p.token))) {
    if (name==market) r=control.action(op,p);
    else r.code="wrong_market";
  }
  const auto state=control.state();
  std::cout<<(r.code=="applied" || r.code=="ready"?"ok":"error")
           <<' '<<(op.empty()?"invalid":op)<<' '<<market
           <<' '<<(day.empty()?"0":day)<<' '<<(token.empty()?"0":token)
           <<' '<<state.day<<' '<<state.fills<<' '<<r.generation<<' '<<r.code;
  if (!r.evidence.empty()) std::cout<<' '<<r.evidence;
  std::cout<<std::endl;
}
}

int main(int argc,char** argv) try {
  require(argc==4,"usage: manager_market_source PRIVATE_NEW_DIRECTORY MARKET YYYYMMDD");
  const std::string market=argv[2];
  U day{};
  require(!market.empty() && market.size()<=24 && market[0]>='A' && market[0]<='Z' &&
          market.find_first_not_of(alphabet)==std::string::npos &&
          date(argv[3],day),"invalid market or day");
  umask(0077);
  require(std::filesystem::create_directory(argv[1]),"new private directory required");
  Controller control(argv[1],day,market);
  std::string line;
  while (std::getline(std::cin,line)) serve(control,market,line);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"Market source stopped: "<<e.what()<<'\n';
  return 1;
}
