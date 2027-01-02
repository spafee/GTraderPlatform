#pragma once
#include "timing_v2.hpp"
#include "lifecycle_v2.hpp"
#include "telemetry_v2.hpp"
#include "recovery_v2.hpp"

namespace {
using Telemetry=continuous_sim::TelemetryV2;
using Policy=continuous_sim::PolicyV2;
struct Confirmed {
  std::unique_ptr<D> receipt;
  U stamp;
};
using Venues=std::vector<std::unique_ptr<End>>;
// Keep the owner cutoff pinned until the one permitted submit. Preparation
// alone creates no intent and transfers no receipt to the consumer.
struct CutTimes {
  U copies{},replay{},project{},stage{},launch{},join{};
  RecoveryV2::RetainTimes retain;
  S::Source::CopyTimings archives{};
};
// An empty directory for the already active second segment. Holding the
// descriptor prevents reuse of the original inode before the cold cut.
class ReservedSegmentDirectory {
  int fd=-1;
public:
  explicit ReservedSegmentDirectory(const Path& path) {
    require(!runtime::HotPathIoScopeV1::active() && std::filesystem::create_directory(path),
            "reserve segment directory");
    fd=::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    require(fd>=0,"open segment directory");
  }
  ReservedSegmentDirectory(const ReservedSegmentDirectory&)=delete;
  ~ReservedSegmentDirectory() { if (fd>=0) ::close(fd); }
  bool matches(const Path& path) const {
    struct stat original{},current{};
    return !::fstat(fd,&original) && !::lstat(path.c_str(),&current) &&
           S_ISDIR(current.st_mode) && original.st_dev==current.st_dev &&
           original.st_ino==current.st_ino;
  }
};
struct ParallelStage {
  OfflineReceiptImageV1* image{};
  U limit{};
  const ReservedSegmentDirectory* reserved{};
  // Diagnostics only. Never use this snapshot to decide whether a cut is valid.
  std::atomic<const char*>* phase{};
  void mark(const char* value) const {
    if (phase) phase->store(value,std::memory_order_relaxed);
  }
};
struct ReconciledSegment {
  std::shared_ptr<S::Source> source;
  std::unique_ptr<D> receipt;
};
ReconciledSegment reconcile_segment(S::Source src,Config c,Venues venues,Scenario s,const Path& dir,
                                    bool parallel_copies=false,CutTimes* times=nullptr,
                                    ParallelStage stage={}) {
  stage.mark("directory");
  if (stage.reserved) {
    require(stage.reserved->matches(dir) && std::filesystem::is_empty(dir),
            "reserved segment directory");
  } else require(std::filesystem::create_directory(dir),"segment directory");
  const auto tip=src.progress().published;
  std::optional<runtime::ReplaySealV1> local,origin,controller;
  if (parallel_copies) {
    const auto path=RecoveryV2::control(dir.parent_path())/(dir.filename().string()+".owner");
    const std::array paths{dir/"local",dir/"origin",path};
    stage.mark("copies");
    auto files=times ? src.copy_set_timed(paths,tip,times->archives) : src.copy_set(paths,tip);
    require(bool(files),"fixed segment copies");
    local=files->at(0);
    origin=files->at(1);
    controller=files->at(2);
  } else {
    local=src.copy(dir/"local");
    origin=src.copy(dir/"origin");
  }
  require(local && origin && tip==origin->cut.attempted,"cold archive");
  if (times) times->copies=elapsed_ns();
  stage.mark("replay");
  R::BudgetPool pool(2*s.budget());
  auto replay=src.verify(dir/"local",*local,tip,pool);
  require(bool(replay),"verify published segment");
  if (times) times->replay=elapsed_ns();
  stage.mark("reconcile");
  // Source::verify has already replayed and compared the entire prefix.
  // Size these buffers from the admitted scenario, not the receiver data.
  std::vector<R::AccountCut> accounts;
  std::vector<R::PositionCut> positions;
  std::vector<R::OrderCut> orders;
  std::vector<End::History> evidence;
  std::vector<End*> endpoints;
  accounts.reserve(s.accounts);
  positions.reserve(s.accounts*s.contracts);
  orders.reserve(s.count());
  evidence.reserve(venues.size());
  endpoints.reserve(venues.size());
  for (auto& venue:venues) {
    endpoints.push_back(venue.get());
    evidence.push_back(venue->history().value());
  }
  mixed_proof(c,balances(c,s),tip,evidence,accounts,positions,orders);
  require(orders.size()==s.count(),"missing counter orders");
  R::Reconciliation proof{*origin,c.group.generation,c.partitions.front().scope.trading_day,
                           accounts,positions,orders,evidence};
  auto pin=std::make_shared<S::Source>(src);
  auto receipt=D::prepare_current(*replay,18,dir/"local",proof,endpoints,
      [origin,weak=std::weak_ptr<S::Source>(pin)]{
        auto current=weak.lock();
        return current && current->progress().published==origin->cut.attempted ?
               origin : std::nullopt;
      },pool,s.budget()/8);
  require(bool(receipt),"counter reconciliation");
  if (times) times->project=elapsed_ns();
  // The verified projection is immutable. Its private image does not use
  // the control evidence writer. Join before either delivery is eligible.
  // The future is destroyed before receipt even if retaining proof throws.
  std::future<U> writing;
  if (stage.image) {
    require(times && controller,"rolling stage requires independent cutoff");
    stage.mark("launch_image");
    writing=std::async(std::launch::async,[stage,&dir,&receipt,limit=std::min(stage.limit,s.budget()/8)] {
      const auto start=elapsed_ns();
      require(stage.image->stage(*receipt,dir,limit),"rolling second receipt stage");
      return elapsed_ns()-start;
    });
    times->launch=elapsed_ns()-times->project;
  }
  stage.mark("retain");
  RecoveryV2::retain(dir,s,c,proof,src,controller,times ? &times->retain : nullptr);
  if (stage.image) {
    stage.mark("join_image");
    times->stage=writing.get();
    times->join=elapsed_ns()-times->retain.published;
  }
  if (stage.reserved) require(stage.reserved->matches(dir),"changed segment directory");
  return {std::move(pin),std::move(receipt)};
}

Confirmed confirm_segment(ReconciledSegment item,auto& sink,const Path& dir,
                          const std::atomic<bool>& stop) {
  require(submit_and_resolve(*item.receipt,sink,dir,stop)==D::Status::Confirmed,"settlement unresolved");
  return {std::move(item.receipt),sink.stamp};
}

Confirmed reconcile_run(S::Source src,Config c,Venues venues,Scenario s,Path dir,
                        const std::atomic<bool>& stop) {
  auto item=reconcile_segment(std::move(src),std::move(c),std::move(venues),s,dir);
  Sink sink(dir,s.budget()/8+6*sizeof(U));
  return confirm_segment(std::move(item),sink,dir,stop);
}

bool ready(auto& task) {
  return task.wait_for(0s)==std::future_status::ready;
}

// Only the current binding window of handles and commands is retained here.
// The owner identifies every report by its immutable segment and order.
struct Window {
  struct Ticket { S::Handle handle{}; Fact command{}; };
  Config config;
  U term;
  Venues venues;
  std::vector<End::Channel> channels;
  std::vector<Ticket> tickets;
  std::vector<Lifecycle> lifecycle;
  Window(Config c,U t,const Scenario& s):config(std::move(c)),term(t),
      tickets(s.routes()*s.depth),lifecycle(s.routes()) {
    for (const auto& p:config.partitions)
      venues.push_back(std::make_unique<End>(p.scope,p.limit,s.rounds,s.rounds*8));
  }
  void open() {
    // Allocate before the first grant so a handle cannot be lost to growth.
    channels.reserve(venues.size());
    for (auto& end:venues)
      channels.push_back(end->activate(end->cut().value(),term,0,1).value());
  }
  void close() {
    for (U k=0;k<venues.size();++k) require(venues[k]->revoke(channels[k]),"revoke");
  }
  void complete(S& owner,const Scenario& s,Telemetry& metrics,U i,U now,U& reports) try {
    auto& ticket=tickets[i%tickets.size()];
    const auto k=i%s.routes();
    const auto& p=config.partitions[k];
    auto emit=[&](const auto& fact){
      if constexpr (std::is_same_v<std::remove_cvref_t<decltype(fact)>,Fact>)
        if (fact.kind!=MemoryRouteKindV1::CancelRequest) ++reports;
      metrics.report(fact,config.group.generation,p.scope.trading_day,p.scope.book_id);
    };
    if (s.mixed) {
      const auto prior=lifecycle[k].cancel_refused;
      mixed_report(owner,*venues[k],channels[k],term,p,ticket.handle,ticket.command,
                   now,i,lifecycle[k],emit);
      if (lifecycle[k].cancel_refused!=prior) metrics.reject(Telemetry::Reject::Cancel,config.group.generation,p.scope.trading_day);
    } else {
      const auto& order=ticket.command;
      Fact fill{0,MemoryRouteKindV1::Fill,order.plan,order.quote_sequence,
                order.quote_sequence+1,order.plan.order_id,order.plan.order_id,0,1,99};
      require(venues[k]->try_report(p.scope,fill)==CounterDispatchV1::Applied,"venue report");
      require(owner.report(ticket.handle,p.scope,fill,now)==B::Reported,"business report");
      emit(fill);
    }
  } catch (...) {
    metrics.reject(Telemetry::Reject::Report,config.group.generation,
                   config.partitions[i%s.routes()].scope.trading_day);
    throw;
  }
};

struct Activity {
  U peak{},reports{},crossings{},route_depth{};
  U admission_waits{},admission_wait_ns{},longest_wait_ns{};
};

template<class Service>
void drive(S& owner,Window& window,Window* previous,const Scenario& s,Telemetry& metrics,
           const std::atomic<bool>& pressure,Service service,Activity& activity,
           QuoteFeed& feed,U offset,bool hold_last) {
  U sent=0,reported=0,now=s.start(window.term);
  bool owe=previous!=nullptr;
  U next_service=0,paused=0,warmed=UINT64_MAX;
  std::exception_ptr failed;
  bool refused=false;
  while (reported<s.count()) {
    const U clock=elapsed_ns();
    if (!failed && !refused && clock>=next_service) {
      try { service(true); }
      catch (...) { failed=std::current_exception(); }
      next_service=clock+2000000;
    }
    const bool blocked=pressure.load() || failed || refused;
    if (blocked && sent==reported) {
      if (owe) previous->complete(owner,s,metrics,s.count()-1,now,activity.reports);
      if (failed) std::rethrow_exception(failed);
      if (!refused) metrics.reject(Telemetry::Reject::Pressure);
      throw std::runtime_error(refused ? "admission refused" : "resource pressure");
    }
    const bool room=sent<s.count() && sent-reported<window.tickets.size();
    const bool pause=room && !blocked && !owner.admission_room(2);
    if (pause && sent==reported) {
      if (!paused) paused=clock;
      require(clock-paused<60000000000ULL,"admission paused");
      std::this_thread::sleep_for(100us);
      continue;
    }
    // Measure only the drained owner loop waiting for admission. The
    // supervisor samples protection separately and can miss short waits.
    if (paused) {
      ++activity.admission_waits;
      activity.admission_wait_ns+=clock-paused;
      activity.longest_wait_ns=std::max<U>(activity.longest_wait_ns,clock-paused);
      paused=0;
    }
    if (!blocked && !pause && room && !feed.arrived(offset+sent)) {
      if (warmed!=sent) {
        owner.warm_next(sent%s.routes());
        warmed=sent;
      }
      if (s.interval_us>1000) std::this_thread::sleep_for(100us);
      else for (int spin=0;spin<128 && !feed.arrived(offset+sent);++spin) relax_cpu();
      continue;
    }
    runtime::HotPathIoScopeV1 hot;
    if (!blocked && !pause && room) {
      const U k=sent%s.routes();
      const auto& q=feed.tick(offset+sent);
      const auto& p=window.config.partitions[k];
      auto& ticket=window.tickets[sent%window.tickets.size()];
      now=q.receive_time_ns+1;
      const U b=elapsed_ns();
      if (owner.quote(k,q,now,now,ticket.handle)!=B::Reserved) {
        metrics.reject(Telemetry::Reject::Quote);
        refused=true;
        continue;
      }
      ++now;
      if (owner.submit(ticket.handle,now,ticket.command)!=B::Submitted) {
        metrics.reject(Telemetry::Reject::Submit);
        refused=true;
        continue;
      }
      const U c=elapsed_ns();
      const auto dispatched=window.venues[k]->try_command(window.channels[k],window.term,
          p.scope,ticket.command,{q.exchange_time_ns,q.receive_time_ns,now-1,p.strategy.max_age_ns},now);
      const U d=elapsed_ns();
      if (dispatched!=CounterDispatchV1::Applied) {
        metrics.reject(Telemetry::Reject::Dispatch);
        refused=true;
        continue;
      }
      const auto a=feed.record(offset+sent,b,c,d);
      metrics.order(ticket.command,a,b,c,d,p.scope.book_id);
      ++sent;
      activity.peak=std::max(activity.peak,sent-reported+owe);
      activity.route_depth=std::max(activity.route_depth,(sent-reported+s.routes()-1)/s.routes());
      if (owe) {
        // Close the new order first. The earlier order's frozen lots must
        // still be charged while this new segment is accepting work.
        window.complete(owner,s,metrics,reported++,now,activity.reports);
        previous->complete(owner,s,metrics,s.count()-1,now,activity.reports);
        ++activity.crossings;
        owe=false;
      }
    } else {
      if (!blocked && hold_last && reported+1==s.count()) break;
      window.complete(owner,s,metrics,reported++,now,activity.reports);
    }
  }
  if (failed) std::rethrow_exception(failed);
}
// A single hand-off slot. Only the owner touches the ordered backlog, which
// is bounded by live segment credits. The background thread retains no owner
// reference. Each phase transition hands exclusive use of the slot across.
struct SettlementBatch {
  U first,last;
  std::vector<std::pair<S::Source,std::unique_ptr<Window>>> sealed;
};

class SettlementWorker {
  enum class Phase { Idle, Compute, Prepared, Retain, Frozen };
  std::atomic<Phase> phase_{Phase::Idle};
  SettlementBatch batch_{};
  std::unique_ptr<S::Retirement> ticket_;
  bool drained_{};
  std::exception_ptr failure_;
  ServiceThreadV1 thread_; // stop and join before destroying the slot
public:
  SettlementWorker(const Path& dir,const Scenario& s,Storage& storage,U first,
                   const std::vector<RollingAccountsV1::Mark>& marks) {
    thread_.start([this,&dir,&s,&storage,first,&marks](const std::atomic<bool>& stop) {
      try {
        std::vector<U> stamps;
        while (!stop.load()) {
          switch (phase_.load()) {
            case Phase::Compute: {
              std::vector<const D*> receipts;
              std::vector<Confirmed> keep;
              for (auto& [source,w]:batch_.sealed) {
                auto item=reconcile_run(std::move(source),std::move(w->config),
                    std::move(w->venues),s,dir/std::to_string(w->term),stop);
                receipts.push_back(item.receipt.get());
                stamps.push_back(item.stamp);
                keep.push_back(std::move(item));
              }
              batch_.sealed.clear();
              require(receipts.size()==batch_.last-batch_.first+1 &&
                      S::prepare_retirement(*ticket_,receipts,marks),"settlement preparation");
              phase_.store(Phase::Prepared);
              break;
            }
            case Phase::Retain:
              ticket_.reset();
              if (drained_) require(storage.finish(first),"history finish");
              for (U i=0;i<stamps.size();++i)
                require(storage.retire(batch_.first+i,stamps[i]),"history retention");
              stamps.clear();
              phase_.store(Phase::Idle);
              break;
            default:
              std::this_thread::sleep_for(100us);
          }
        }
      } catch (...) {
        failure_=std::current_exception();
        std::cerr<<"settlement frozen term="<<batch_.first<<'\n';
        phase_.store(Phase::Frozen);
      }
    });
  }

  bool idle() const { return phase_.load()==Phase::Idle; }
  void check_failure() const {
    if (phase_.load()==Phase::Frozen) std::rethrow_exception(failure_);
  }
  void start(SettlementBatch&& batch,std::unique_ptr<S::Retirement> ticket) {
    batch_=std::move(batch);
    ticket_=std::move(ticket);
    phase_.store(Phase::Compute);
  }
  const SettlementBatch* prepared() const {
    return phase_.load()==Phase::Prepared ? &batch_ : nullptr;
  }
  bool publish(S& owner) {
    if (!prepared()) return false;
    drained_=!owner.monitor(0,1)->draining;
    if (!owner.publish_retirement(*ticket_)) return false;
    phase_.store(Phase::Retain);
    return true;
  }
};

void continuous(const Path& dir,const Scenario& s,runtime::JournalCommitIoV1 io={},
                Policy policy={},bool timed=false,bool enforce=false) {
  Placement placement(timed,gtrader::continuous_sim::continuous_writer_cpus(s.overlap));
  Storage storage(dir,{s.memory(),2*s.budget(),64ULL<<20,2});
  auto sample_space=[&]{
    return storage.sample(s.slots*s.budget()+(12ULL<<20),s.budget(),s.slots);
  };
  require(sample_space(),"resource budget");
  std::atomic<bool> pressure{};
  ServiceThreadV1 resources([&](const std::atomic<bool>& stop) {
    while (!stop.load()) {
      if (!sample_space()) { pressure.store(true);return; }
      std::this_thread::sleep_for(20ms);
    }
  });
  auto c=layout(s);
  Telemetry metrics(dir,c,policy);
  RecoveryV2::begin(dir,s);
  const U first=c.group.generation;
  const U high=(s.mixed ? 7 : 3)*s.count()*(1+s.overlap)+1;
  auto session=S::start(c,{c.group,s.day,1,s.start(1)},
      {s.slots,s.memory(),18,s.accounts*s.contracts,high},
      balances(c,s),dir/"primary-1",io);
  require(bool(session) && session->status(0)->available_slots==s.capacity(),"scenario configuration");
  SupervisorV1 watch(*session,dir);
  std::vector<RollingAccountsV1::Mark> marks;
  for (U k=0;k<s.contracts;++k) marks.push_back({c.partitions[k].reference.instrument,99});
  std::deque<SettlementBatch> backlog;
  SettlementWorker settlement(dir,s,storage,first,marks);
  U retired=0,rotation_wait=0,retire_ns=0;
  auto sample=[&] {
    metrics.sample(session->monitor(0,1).value(),watch.switches(),watch.failures(),
                   watch.warnings(),watch.measurements(),watch.sampled_drops());
  };
  auto accounts=[&] {
    for (U a=0;a<s.accounts;++a) {
      // Session exposure is net of already retired segments. Available
      // already includes carry, whereas the turnover fields are live-only.
      auto pending=session->exposure(10+a);
      const auto& settled=session->settled().accounts();
      const auto prior=settled.find(10+a);
      if (pending && prior!=settled.end()) {
        const auto& book=prior->second;
        pending->filled+=book.opened_lots+book.closed_lots;
        pending->commission+=book.commission;
        pending->used_margin+=book.used_margin;
      }
      metrics.account(10+a,pending);
      for (U k=0;k<s.contracts;++k)
        metrics.position(10+a,7,99+k,session->position(10+a,7,99+k));
    }
  };
  auto service=[&](bool driving=false) {
    auto standby=[&](U segment,const Path& file) {
      auto start=[&] { return session->standby(segment,file); };
      return driving ? placement.launch_worker(start) : start();
    };
    watch.telemetry_drops(metrics.dropped());
    require(watch.poll(false,standby),"supervisor");
    session->poll_drains();
    sample();
    if (settlement.idle() && !backlog.empty()) {
      const auto start=elapsed_ns();
      auto& batch=backlog.front();
      require(batch.first==retired+1,"settlement order");
      auto ticket=session->capture_retirement(first+batch.last-1);
      if (!ticket) return; // Preserve the oldest segment until it is final.
      settlement.start(std::move(batch),std::move(ticket));
      backlog.pop_front();
      retire_ns+=elapsed_ns()-start;
      return;
    }
    const auto* batch=settlement.prepared();
    if (!batch) return;
    for (U term=batch->first;term<=batch->last;++term) {
      auto w=session->window(first+term-1).value();
      if (w.failed && w.backup_confirmed!=w.published) return;
    }
    const auto start=elapsed_ns();
    const U last=batch->last;
    require(watch.poll(true,standby),"retirement sample");
    // A reader may still pin this prefix. Retry only the in-memory check.
    // A changed history stays frozen and cannot be bypassed by later batches.
    if (!settlement.publish(*session)) return;
    retired=last;
    retire_ns+=elapsed_ns()-start;
  };
  auto drain_until=[&](auto done,bool final=false) {
    auto deadline=Clock::now()+60s;
    auto before=retired;
    do {
      service();
      if (done()) return;
      // Defer a frozen prefix to the actual resource boundary or shutdown.
      // Do not interrupt a healthy successor just because a receipt failed.
      if (final || !session->monitor(0,1)->fits_next) settlement.check_failure();
      if (before!=retired) { before=retired;deadline=Clock::now()+60s; }
      require(Clock::now()<deadline,"segment control timeout");
      std::this_thread::sleep_for(100us);
    } while (true);
  };
  auto current=std::make_unique<Window>(std::move(c),1,s);
  std::unique_ptr<Window> previous;
  Activity activity;
  std::unique_ptr<QuoteFeed> feed;
  U term=1,retired_before_last=0,stored_before_last=0;
  for (;;++term) {
    const U next_day=s.trading_day(term+1);
    require(s.start(term+1)>s.start(term),"simulation clock exhausted");
    auto next=std::async(std::launch::async,[&,term,next_day]{
      auto config=S::successor(current->config,next_day).value();
      auto prepared=S::prepare(config,{config.group,next_day,term+1,s.start(term+1)},
                                dir/("primary-"+std::to_string(term+1)));
      return std::pair{std::make_unique<Window>(std::move(config),term+1,s),std::move(prepared)};
    });
    current->open();
    metrics.begin(current->config);
    if (!timed || !feed) {
      feed=std::make_unique<QuoteFeed>(s,current->config,term,timed?s.segments:1);
      placement.producer();
      feed->publish(s.interval_us,placement.dedicated_feed(),placement.sibling_feed());
      placement.leave();
    }
    if (timed && term==s.segments) {
      const auto progress=storage.stats();
      retired_before_last=retired;
      stored_before_last=progress.warm+progress.cold;
    }
    const bool overlap=s.overlap && term%2 && term!=s.segments;
    placement.enter();
    drive(*session,*current,previous.get(),s,metrics,pressure,service,activity,*feed,
          timed?(term-1)*s.count():0,overlap);
    placement.leave();
    const auto boundary=elapsed_ns();
    const bool stop=interrupted || term==s.segments;
    if (stop && overlap)
      current->complete(*session,s,metrics,s.count()-1,s.start(term+1)-1,activity.reports);
    accounts();
    drain_until([&]{return ready(next) && session->monitor(0,1)->fits_next;});
    auto [following,prepared]=next.get();
    require(prepared && session->arm(*prepared) && session->advance(s.start(term+1)),"advance");
    if (overlap && !stop) previous=std::move(current);
    else {
      // A newly acknowledged order can precede its predecessor's last fill.
      // Retire the complete contiguous batch at one global execution cut.
      SettlementBatch batch{previous?term-1:term,term,{}};
      auto seal=[&](std::unique_ptr<Window>& w) {
        w->close();
        auto source=session->source(w->config.group.generation).value();
        batch.sealed.emplace_back(std::move(source),std::move(w));
      };
      if (previous) seal(previous);
      seal(current);
      backlog.push_back(std::move(batch));
    }
    current=std::move(following);
    rotation_wait+=elapsed_ns()-boundary;
    if (stop) break;
    require(watch.poll(true),"boundary supervision");
  }
  drain_until([&]{return backlog.empty() && settlement.idle() && !session->monitor(0,1)->draining;},true);
  require(watch.poll(true) && retired==term && session->status(0)->live_segments==1,"final drain");
  auto finish=std::async(std::launch::async,[&]{return storage.finish(first);});
  drain_until([&]{return ready(finish);});
  require(finish.get(),"primary retention");
  resources.request_stop();
  resources.join();
  require(!pressure.load(),"resource pressure");
  const auto stats=storage.stats();
  require(stats.warm+stats.cold==term && stats.primaries==term,"history coverage");
  require(activity.crossings==s.overlap*(term/2) && activity.route_depth>=s.depth,"in-flight coverage");
  for (U a=0;a<s.accounts;++a) {
    const U lots=s.rounds*s.strategies*term*(1+s.mixed);
    for (U k=0;k<s.contracts;++k)
      require(session->position(10+a,7,99+k)==std::int64_t(lots),"position carry");
    const auto cash=session->exposure(10+a);
    require(cash && !cash->held && cash->available==capital-102*lots*s.contracts,"cash carry");
  }
  metrics.begin(current->config);
  accounts();
  sample();
  RecoveryV2::finish(dir,s,term,session->settled());
  const bool complete=metrics.close();
  std::cout<<"accounts="<<s.accounts<<" strategies="<<s.strategies<<" contracts="<<s.contracts
           <<" orders="<<term*s.count()<<" reports="<<activity.reports<<" peak_pending="<<activity.peak
           <<" binding_depth="<<activity.route_depth<<" interleaved="<<activity.crossings
           <<" admission_waits="<<activity.admission_waits
           <<" admission_wait_ns="<<activity.admission_wait_ns
           <<" longest_admission_wait_ns="<<activity.longest_wait_ns
           <<" retired="<<retired<<" warm="<<stats.warm<<" cold="<<stats.cold
           <<" switches="<<watch.switches()<<" failures="<<watch.failures()<<" warnings="<<watch.warnings()
           <<" primaries="<<stats.primaries<<" peak_bytes="<<stats.peak_bytes
           <<" retired_before_last="<<retired_before_last<<" stored_before_last="<<stored_before_last
           <<" rotation_ns="<<rotation_wait<<" retire_ns="<<retire_ns
           <<" telemetry_complete="<<complete<<" dropped="<<metrics.dropped()<<'\n';
  for (std::size_t i=0;i<SupervisorV1::names.size();++i) {
    const auto& m=watch.reason(SupervisorV1::Cause(i));
    std::cout<<"supervisor_cause="<<SupervisorV1::names[i]<<" samples="<<m.samples
             <<" events="<<m.events<<" duration_ns="<<m.duration_ns<<" peak="<<m.peak
             <<" last_recovery_ns="<<m.last_recovery_ns<<" active="<<m.active<<'\n';
  }
  if (timed) require(term==s.segments && feed->validate(enforce,s),"application capacity");
}
void run_test() {
  char tmp[]="/tmp/continuous-run-XXXXXX";
  require(mkdtemp(tmp)!=nullptr,"temporary directory");
  const Path base=tmp;
  const auto path=base/"scenario";
  std::ofstream(path)<<"accounts=2\nstrategies=2\ncontracts=2\nrounds=6\nsegments=6\n"
                        "slots=3\ninterval_us=0\nday=20241128\nnext_day=20241129\n";
  require(std::filesystem::create_directory(base/"simple"),"fresh scenario");
  continuous(base/"simple",Scenario::parse(path));
  const auto failed=base/"failed";
  require(std::filesystem::create_directory(failed),"failure fixture");
  std::ofstream(path,std::ios::app)<<"depth=3\nmixed=1\noverlap=1\n";
  continuous(failed,Scenario::parse(path),{nullptr,nullptr,[](void*,int) noexcept{return -1;}});
  require(std::filesystem::exists(failed/"cold/1/standby"),"replacement coverage");
  std::ifstream stream(failed/"telemetry/events-0.jsonl");
  std::string line,final_cash;
  while (std::getline(stream,line)) if (line.find(R"("kind":"funds")")!=std::string::npos)
    final_cash=line;
  require(final_cash.find(R"("filled_lots":"288","commission":"576","used_margin":"28800")")
          !=std::string::npos,"retired cash telemetry");
  const auto result=RecoveryV2::inspect(failed,RecoveryV2::control(failed),Scenario::parse(path));
  require(!result.frozen && result.interleaved==3 && !result.submits &&
          result.confirmed==6 && result.lookups==6,"standby inspection");
  std::ofstream(path,std::ios::app)<<"accounts=1\n";
  bool rejected=false;
  try { (void)Scenario::parse(path); } catch (const std::runtime_error&) { rejected=true; }
  require(rejected,"duplicate field accepted");
  std::filesystem::remove_all(base);
}

void application_capacity(bool enforce) {
  char tmp[]="/tmp/continuous-load-XXXXXX";
  require(mkdtemp(tmp)!=nullptr,"capacity directory");
  const Path base=tmp;
  const auto path=base/"scenario";
  std::ofstream(path)<<"accounts=4\nstrategies=2\ncontracts=4\nrounds=625\nsegments=10\n"
                        "slots=11\ninterval_us=250\nday=20241128\nnext_day=20241129\n"
                        "depth=4\nmixed=1\noverlap=1\norder_slots=500000\nbudget_mib=24576\n";
  const auto s=Scenario::parse(path);
  require(std::filesystem::create_directory(base/"run") && s.capacity()==500000 &&
          s.count()*s.segments==200000,"capacity workload");
  continuous(base/"run",s,{},Policy{},true,enforce);
  std::filesystem::remove_all(base);
}
}
