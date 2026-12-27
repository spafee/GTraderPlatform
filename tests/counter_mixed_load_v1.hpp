// Included by the five-protocol load driver. The second receiver consumes
// independent fixture plans only after the native peer validates the wire.
struct MixedLoad {
  using Kind=MemoryRouteKindV1;
  using Ticket=std::unique_ptr<Routes::Retirement>;
  const U segments;
  const bool joint;
  // One writer per slot. The report is destroyed after all sources, writers
  // and futures, even when the timed driver rejects a switch. No transaction
  // accesses these counters. Null write hooks preserve the original batches.
  struct SyncTime {
    U calls{},failed{},total{},peak{},peak_start{},stalls{};
    bool delay{};
    static int sync(void* context,int fd) noexcept {
      auto& self=*static_cast<SyncTime*>(context);
      if (self.delay && !self.calls) {
        ++self.stalls;
        std::this_thread::sleep_for(20ms);
      }
      const auto start=elapsed_ns();
      const int result=::fsync(fd);
      const int saved=errno;
      const auto ns=elapsed_ns()-start;
      ++self.calls;
      self.failed+=result!=0;
      self.total+=ns;
      if (self.calls==1 || ns>self.peak) {
        self.peak=ns;
        self.peak_start=start;
      }
      errno=saved;
      return result;
    }
    runtime::JournalCommitIoV1 io() { return {this,nullptr,sync}; }
    void print(const char* stream,U term) const {
      if (!calls) return;
      std::cout<<"archive_sync="<<stream<<" term="<<term<<" calls="<<calls
               <<" stalls="<<stalls<<" failed="<<failed<<" total_ns="<<total
               <<" peak_start_ns="<<peak_start<<" peak_ns="<<peak<<'\n';
    }
  };
  // Untimed fixture only. Deny the initial check and the next service
  // probe for each retirement, including the last one during cold drain.
  // Bind groups never exceed the route count.
  struct Pressure final:api::ICounterEvidenceV1 {
    api::CounterJournalV1& journal;
    const U& published;
    mutable U held{};
    Pressure(api::CounterJournalV1& log,const U& count):journal(log),published(count) {}
    void warm_next() const noexcept override { journal.warm_next(); }
    bool failed() const noexcept override { return journal.failed(); }
    bool writable() const noexcept override { return journal.writable(); }
    bool can_admit() const noexcept override { return journal.can_admit(); }
    bool can_checkpoint(U n) const noexcept override {
      if (n>route_count && held<2*(published+1)) { ++held; return false; }
      return journal.can_checkpoint(n);
    }
    bool append(const api::CounterEventV1& e,const api::CounterViewV1& v,U now) noexcept override {
      return journal.append(e,v,now);
    }
  };
  struct SyncReport {
    struct Segment { SyncTime primary,local,origin; };
    std::vector<Segment> segment;
    SyncTime native;
    explicit SyncReport(U n):segment(n) {}
    ~SyncReport() {
      native.print("native",0);
      for (U i=0;i<segment.size();++i) {
        segment[i].primary.print("primary",i+1);
        segment[i].local.print("local",i+1);
        segment[i].origin.print("origin",i+1);
      }
    }
  };
  Scenario scene;
  Config first;
  api::CounterResourcesV1 resources;
  std::array<Routes::Route,route_count> routes;
  std::vector<R::Funding> funds;
  std::vector<Sample> samples;
  U confirmed{},partial{},duplicates{},amended{},cancelled{},reversed{},rejected{};
  explicit MixedLoad(bool full,U generations=10,bool stress=false)
      :segments(generations),joint(stress),scene{route_count,1,1,full?20000/route_count:(stress?512:16),segments,3,250,20241128,20241129,
             stress?260:depth,0,full?500000ULL:0,8192,0},first(layout(scene)),resources(scene.memory(),16ULL<<30),
       funds(balances(first,scene)),samples(scene.count()*segments) {
    Workload w(false,false);
    if (joint) scene.drain_ticks=256*route_count*10;
    first.prefault_rows=5*scene.count();
    for (U i=0;i<route_count;++i) {
      auto& route=routes[i];
      route=w.routes[i];
      route.fill_budget=scene.rounds*lots;
      const auto& b=route.binding;
      auto& p=first.partitions[i];
      p=api::route_partition(b,i,scene.rounds);
      p.limit=lots*scene.depth;
      funds[i].currency=b.reference.currency;
      // Each route owns a distinct account and instrument. Bind the same
      // approved schedule in admission, the independent cut and replay.
      funds[i].margin_per_lot=100+7*i;
      funds[i].fee_per_lot=2+i;
      if (b.vendor==api::Vendor::Ctp) {
        route.offset=api::Offset::CloseToday;
        route.initial.short_today=scene.rounds*lots*segments;
      } else if (b.vendor==api::Vendor::Tap) {
        route.offset=api::Offset::Close;
        route.initial.short_yesterday=scene.rounds*lots*segments;
        route.initial.close_rule=api::CounterPositionRiskV1::CloseRule::YesterdayFirst;
      }
    }
  }
  runtime::ReplayManifestV1 manifest() const {
    return {first.group,api::CounterCodecV1::domain,api::CounterCodecV1::schema,1,2,3,4,5};
  }
  U event(U i) const { return 701+i*7*scene.rounds; }
  api::Offset offset(U i,U term) const {
    return routes[i].offset==api::Offset::CloseToday && term>segments/2 ?
        api::Offset::CloseYesterday : routes[i].offset;
  }

  struct Receiver {
    std::unique_ptr<End> venue;
    std::optional<End::Channel> connection;
    U next{},sequence{2};
    std::vector<R::OrderCut> orders;
    void start(const BusinessPartitionV1& p,U term,U first,U n) {
      venue=std::make_unique<End>(p.scope,p.limit,n,6*n);
      connection.emplace(venue->activate(venue->cut().value(),term,0,1).value());
      next=first;
      orders.reserve(n);
    }
    static ems::RoutePlanV1 expected(const BusinessPartitionV1& p,const Quote& q) {
      const auto& s=p.scope;
      const U seq=q.sequence,delta=seq==1?0:route_count+(s.account_id-10)*(p.order_capacity-2)+seq-2;
      return {p.plan+delta,p.strategy.intent_id_base+seq,s.tenant_id,s.account_id,
        p.order+delta,p.revision,p.reservation+delta,s.venue_id,s.instrument_id,4,
        p.reservation+delta,contracts::Side::Buy,100,s.venue_session_id};
    }
    void submit(const BusinessPartitionV1& p,U term,const Quote& q,U order) {
      const auto plan=expected(p,q);
      const auto& s=p.scope;
      const U seq=q.sequence,t=q.receive_time_ns;
      require(order==plan.order_id && venue->try_command(*connection,term,s,
          {0,Kind::Submit,plan,seq,0,plan.plan_id,0,0,lots},{t-1,t,t+1,10},t+2)
          ==CounterDispatchV1::Applied,"independent receiver command");
    }
    void match(const BusinessPartitionV1& p,U term,const Quote& q,U order,U t,bool split,U cancel=0) {
      const auto plan=expected(p,q);
      const auto& s=p.scope;
      const U seq=q.sequence;
      const auto report=[&](U qty) {
        const U id=next++;
        require(venue->try_report(s,{0,qty?Kind::Fill:Kind::Accepted,plan,seq,sequence++,id,
            qty?id:0,0,qty,qty?99:0})==CounterDispatchV1::Applied,"independent receiver report");
      };
      report(0);
      if (split) report(1);
      if (cancel) {
        require(venue->try_command(*connection,term,s,
            {0,Kind::CancelRequest,plan,seq,0,cancel,0,cancel},{},t+5)==CounterDispatchV1::Applied &&
            venue->try_report(s,{0,Kind::Cancelled,plan,seq,sequence++,next++,0,cancel,3})
            ==CounterDispatchV1::Applied,"independent cancel");
      }
      report(split?3:4);
      orders.push_back({s.account_id,s.venue_id,s.instrument_id,order,plan.reservation_id,
                        plan.intent_id,{0,4,0,396,cancel,4,true,true,bool(cancel)}});
    }
  };
  using Peers=std::array<Receiver,route_count>;
  std::vector<RollingAccountsV1::Mark> marks() const {
    std::vector<RollingAccountsV1::Mark> result;
    for (const auto& p:first.partitions) result.push_back({p.reference.instrument,99});
    return result;
  }
  // One row per closed segment. Read only after both futures have joined.
  struct Turnover {
    U closed{},started{},prepared{},published{},released{};
    U successor_start{},staged{},barrier{};
    bool ready_at_barrier{};
    void print(U term) const {
      std::cout<<"settlement_term="<<term<<" queue_ns="<<started-closed
               <<" background_ns="<<prepared-started
               <<" publish_wait_ns="<<published-prepared
               <<" cleanup_ns="<<released-published
               <<" ready_at_barrier="<<ready_at_barrier<<" successor_ns="<<staged-successor_start
               <<" stage_margin_ns="<<std::int64_t(barrier)-std::int64_t(staged)
               <<" turnover_ns="<<released-closed<<'\n';
    }
  };
  using Audit=api::CounterAuditV1;
  static constexpr auto settlement_timeout=60s;
  static auto drain_primary(const S::Source& source) {
    const auto initial=source.progress();
    const auto tip=initial.published;
    require(tip && initial.attempt && initial.local.confirmed<=tip,"primary cursor");
    const auto deadline=Clock::now()+settlement_timeout;
    for (;;) {
      const auto current=source.progress();
      using State=runtime::AsyncArchiveWorkerV1::State;
      require(current.attempt==initial.attempt && current.published==tip &&
              current.local.state!=State::Failed && current.local.confirmed<=tip,"primary changed");
      if (current.local.confirmed==tip) return initial;
      require(current.local.state!=State::Drained && Clock::now()<deadline,"writer timeout");
      std::this_thread::sleep_for(1ms);
    }
  }
  std::unique_ptr<D> receipt(S::Source source,const Config& c,Peers peers,const Path& dir,
                             Audit::Archive* saved=nullptr,
                             std::atomic<const char*>* phase=nullptr,
                             SyncReport::Segment* timing=nullptr) const {
    const auto mark=[&](const char* label) {
      if (phase) phase->store(label,std::memory_order_relaxed);
    };
    mark("drain");
    require(std::filesystem::create_directory(dir),"settlement directory");
    const auto begun=elapsed_ns();
    const auto initial=drain_primary(source);
    const auto tip=initial.published;
    const auto drained=elapsed_ns();
    mark("copy");
    auto copy=source.copy(dir/"copy",timing ? timing->local.io() : runtime::JournalCommitIoV1{});
    require(copy && copy->cut.attempted==tip,"copy seal");
    const auto copied=elapsed_ns();
    U origin_ns=0;
    auto independent=std::async(std::launch::async,[&] {
      const auto start=elapsed_ns();
      auto result=source.copy(dir/"origin",timing ? timing->origin.io() : runtime::JournalCommitIoV1{});
      origin_ns=elapsed_ns()-start;
      return result;
    });
    mark("verify");
    const auto& pool=resources.readers();
    auto replay=source.verify(dir/"copy",*copy,tip,pool);
    require(bool(replay),"verify asynchronous archive");
    // Source::verify already advances to the complete published prefix.
    require(replay->complete() && !replay->difference(),"segment replay");
    const auto replayed=elapsed_ns();
    mark("evidence");
    std::vector<R::AccountCut> accounts;
    std::vector<R::PositionCut> positions;
    std::vector<R::OrderCut> orders;
    std::vector<End::History> evidence;
    std::vector<End*> ends;
    for (U k=0;k<route_count;++k) {
      auto& peer=peers[k];
      require(peer.venue->revoke(*peer.connection),"revoke independent receiver");
      ends.push_back(peer.venue.get());
      evidence.push_back(peer.venue->history().value());
      const auto& p=c.partitions[k];
      const auto& s=p.scope;
      const auto n=scene.rounds*lots;
      auto f=funds[k];
      f.group=c.group;
      accounts.push_back({f,{tip,n,0,f.opening_balance-(2+k)*n,
          f.opening_balance-(102+8*k)*n,(100+7*k)*n,0,(2+k)*n,0},p.limit});
      positions.push_back({s.account_id,s.venue_id,s.instrument_id,std::int64_t(n)});
      orders.insert(orders.end(),peer.orders.begin(),peer.orders.end());
    }
    const auto collected=elapsed_ns();
    mark("origin_wait");
    auto origin=independent.get();
    const auto compared=elapsed_ns();
    require(origin && origin->cut.attempted==tip,"independent seal");
    mark("compare");
    R::Reconciliation proof{*origin,c.group.generation,c.partitions.front().scope.trading_day,
                            accounts,positions,orders,evidence};
    const U budget=scene.count()*4096;
    auto pin=std::make_shared<S::Source>(source);
    auto item=D::prepare_current(*replay,18,dir/"copy",proof,ends,
        [weak=std::weak_ptr<S::Source>(pin),tip,origin] {
      const auto live=weak.lock();
      return live && live->progress().published==tip ? origin : std::nullopt;
    },pool,budget);
    require(bool(item),"independent settlement comparison");
    const auto reconciled=elapsed_ns();
    mark("receipt");
    Sink sink(dir,budget);
    (void)item->submit_once(sink,dir);
    require(item->resolve(sink)==D::Status::Confirmed,"settlement confirmation");
    const auto resolved=elapsed_ns();
    mark("ledger");
    require(gtrader::test::verify_counter_daily_v1(*item->projection(),c,scene.rounds*lots,
                                                    funds),
            "per-market daily ledger");
    const auto finished=elapsed_ns();
    if (saved) *saved={dir/"copy",*copy,tip};
    else std::cout<<"settlement_generation="<<c.group.generation<<" rows="<<tip
                  <<" pending_rows="<<tip-initial.local.confirmed
                  <<" drain_ns="<<drained-begun<<" copy_ns="<<copied-drained
                  <<" replay_and_origin_ns="<<compared-copied
                  <<" reconciliation_ns="<<finished-compared
                  <<" launch_verify_replay_ns="<<replayed-copied
                  <<" evidence_ns="<<collected-replayed<<" origin_wait_ns="<<compared-collected
                  <<" compare_ns="<<reconciled-compared<<" receipt_ns="<<resolved-reconciled
                  <<" ledger_ns="<<finished-resolved<<" total_ns="<<finished-begun
                  <<" origin_parallel_ns="<<origin_ns<<std::endl;
    return item;
  }
  template<class F>
  api::Ticket send(Channel<F>& lane,const Quote& q,U term,Sample& sample) {
    auto& g=*lane.gateway;
    auto& f=lane.fixture;
    const U id=(term-1)*scene.rounds+q.sequence,t=q.receive_time_ns;
    api::Ticket ticket{};
    sample.b=elapsed_ns();
    require(f.depth(g,{lane.connection,q.sequence,t-1,t},t+1,t+1,ticket)==B::Reserved,"mixed reserve");
    require(f.submit(g,ticket,id,t+2)==B::Submitted,"mixed submit");
    sample.c=elapsed_ns();
    require(f.received(g,id),"mixed native command");
    sample.d=elapsed_ns();
    sample.order=ticket.order;
    require(g.latest() && *g.latest()==q,"mixed normalized quote");
    return ticket;
  }
  template<class F>
  void report(Channel<F>& lane,const Quote& q,U term,U k,api::Ticket ticket,U t,
              Receiver& peer,const BusinessPartitionV1& p) {
    using Fixture=typename Channel<F>::Fixture;
    auto& g=*lane.gateway;
    auto& f=lane.fixture;
    const U id=(term-1)*scene.rounds+q.sequence;
    if constexpr (Fixture::vendor==api::Vendor::Ibkr) {
      if (!k && term==segments && q.sequence==scene.rounds) {
        auto ref=Fixture::reference(id);
        auto row=F::order(ref.view(),ref.view(),api::State::Rejected,0);
        row.terms.account=f.account;
        require(g.order(lane.connection,row,t+3)==api::Outcome::Applied,"mixed rejection");
        ++rejected;
        return;
      }
    }
    require(f.accept(g,id,t+3)==api::Outcome::Applied,"mixed working");
    const bool split=id%4==1;
    if constexpr (Fixture::vendor==api::Vendor::Ibkr) {
      if (id%4==2) {
        using Peer=api::NativeAmendLoadV1<F>;
        api::Amend change{ticket,700000+id,1,lots,99,Fixture::reference(id)};
        require(g.amend(change,t+4)==api::AmendResult::Requested,"mixed amend request");
        require(Peer::received(g,change,id,segments*scene.rounds),"mixed amend receive");
        require(Peer::accept(g,change,id,lane.connection,t+5),"mixed amend acknowledgement");
        require(Peer::fill(g,change,id,lane.connection,t+6),"mixed amend fill");
        ++amended;
        peer.match(p,term,q,ticket.order,t,false);
        return;
      }
    }
    if (split) {
      require(f.fill(g,id,500000+id,1,t+4)==api::Outcome::Applied,"mixed partial");
      ++partial;
    }
    const U cancel=Fixture::vendor!=api::Vendor::Ibkr && id%8==1 ? 2000000+id*route_count+k : 0;
    if (cancel) {
      require(g.cancel(ticket,cancel,t+5)==B::CancelRequested &&
              f.cancelled(g,id,cancel,1,t+6)==api::Outcome::Applied,"mixed cancel");
      ++cancelled;
    }
    require(f.fill(g,id,id,split?3:4,t+7,4)==api::Outcome::Applied,"mixed fill");
    if (split && Fixture::vendor!=api::Vendor::Fix) {
      require(f.fill(g,id,id,3,t+8,4)==api::Outcome::Duplicate,"mixed duplicate");
      ++duplicates;
    }
    const U target=peer.next+1;
    peer.match(p,term,q,ticket.order,t,split,cancel);
    if (!k && term==segments && q.sequence==scene.rounds-1) {
      const auto& s=p.scope;
      constexpr U change=8000001;
      execution::ExecutionCorrectionV2 undo{change,s.tenant_id,s.venue_id,p.correction_producer,
        p.correction_epoch,1,change,target,{s.tenant_id,s.venue_id,s.venue_session_id,target},
        0,1,execution::CorrectionKindV2::Reverse,
        {s.tenant_id,p.correction_producer,s.partition_key,p.correction_epoch,change},
        {s.tenant_id,s.producer_id,s.partition_key,s.epoch,target},{}};
      const auto ref=Fixture::reference(id);
      require(g.correct(ticket,ref.view(),undo,t+8)==B::Corrected &&
              g.correct(ticket,ref.view(),undo,t+9)==B::Replay,"mixed reversal");
      ++reversed;
    }
  }

  std::unique_ptr<R> recover_final(const S::Source& final,const Path& tail,
                                   runtime::JournalCommitIoV1 io) const {
    const auto tip=drain_primary(final).published;
    auto copy=final.copy(tail,io);
    require(copy && copy->cut.attempted==tip,"final archive");
    auto replay=final.verify(tail,*copy,tip,resources.readers());
    require(bool(replay),"final verify");
    replay->advance(UINT64_MAX);
    require(replay->complete() && !replay->difference(),"final recovery");
    return replay;
  }

  // Exercise the final segment's cold path independently of normal turnover.
  // A failed primary is terminal even when every written byte can be read.
  void final_sync_failure(const Path& path) const {
    std::atomic<bool> fail{};
    const auto sync=[](void* ctx,int fd) noexcept {
      if (!static_cast<std::atomic<bool>*>(ctx)->load()) return ::fsync(fd);
      errno=EIO;
      return -1;
    };
    auto owner=S::start(first,{first.group,scene.day,1,scene.start(1)},
        {3,scene.memory(),18,samples.size()},funds,path/"failed-primary",{&fail,nullptr,sync});
    require(bool(owner),"failed primary setup");
    const auto final=owner->source(first.group.generation).value();
    const auto prefix=std::async(std::launch::async,[&] { return drain_primary(final).published; }).get();
    fail=true;
    auto q=QuoteFeed(scene,first,1,1).tick(0);
    q.venue=first.partitions.front().scope.venue_id;
    q.trading_day=routes.front().binding.day();
    const auto now=q.receive_time_ns+1;
    S::Handle h{};
    require(owner->quote(0,q,now,now,h)==B::Reserved,"failed primary reservation");
    const auto tail=path/"failed-tail";
    try {
      std::async(std::launch::async,[&] { return recover_final(final,tail,{}); }).get();
    } catch (const std::runtime_error& e) {
      const auto p=final.progress();
      require(std::string_view(e.what())=="primary changed" && p.published==prefix+1 &&
              p.local.confirmed==prefix &&
              p.local.state==runtime::AsyncArchiveWorkerV1::State::Failed &&
              !std::filesystem::exists(tail),"failed primary must stop before final copy");
      return;
    }
    throw std::runtime_error("failed primary accepted");
  }

  // Deliver the final term-one execution after term two has already filled.
  // Neither the older receipt alone nor two out-of-order receipts suffice.
  void interleaved(const Path& path) {
    final_sync_failure(path);
    api::CounterNativeNumbersV1 numbers(3);
    for (U session=1;session<=10;++session) {
      auto* high=numbers.bind({1,10,3,session},session);
      require(high && *high==session,"native session capacity");
      *high=100+session;
    }
    for (U session=1;session<=10;++session)
      require(*numbers.bind({1,10,3,session},0)==100+session,"native high water");
    // Leave exactly one new order's credit after two filled segments.
    // One adverse tick on either end of the route list then consumes it.
    for (auto& f:funds) f.opening_balance=(f.margin_per_lot+f.fee_per_lot)*lots*(2*scene.rounds+1);
    auto log=std::make_shared<api::CounterJournalV1>(manifest(),16384,path/"crossed-journal");
    auto group=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
        {3,scene.memory(),18,samples.size()},funds,path/"primary1",routes,3,log);
    require(bool(group),"crossed start");
    const auto second=S::successor(first,scene.day).value();
    const auto third=S::successor(second,scene.day).value();
    const auto fourth=S::successor(third,scene.next_day).value();
    auto step=[&](const Config& c,U term) {
      const auto now=scene.start(term);
      require(group->arm(c,{c.group,c.partitions[0].scope.trading_day,term,now},
                         path/("primary"+std::to_string(term))) && group->advance(now),"crossed switch");
    };
    Workload older(false,false),newer(false,false);
    Peers old_peers,new_peers;
    std::array<Routes::Lease,route_count> old_pins,new_pins;
    auto connect=[&](Workload& w,const Config& c,Peers& peers,auto& pins,U term) {
      for (U k=0;k<route_count;++k) {
        auto b=routes[k].binding;
        b.scope=c.partitions[k].scope;
        peers[k].start(c.partitions[k],term,event(k),scene.rounds);
        std::visit([&](auto& lane) {
          using Fixture=typename std::decay_t<decltype(lane)>::Fixture;
          lane.connection=11+k;
          lane.fixture.offset=offset(k,term);
          lane.gateway=group->borrow<typename Fixture::Protocol>(pins[k],k);
          require(lane.gateway && lane.fixture.start(*lane.gateway,b,c.group.generation,
              lane.connection,event(k),Fixture::vendor==api::Vendor::Ibkr),"crossed login");
        },w.lanes[k]);
      }
    };
    QuoteFeed feed(scene,first,1,2);
    api::Ticket last{};
    auto issue=[&](Workload& w,const Config& c,Peers& peers,U term) {
      for (U i=0;i<scene.count();++i) {
        const U k=i%route_count;
        auto q=feed.tick((term-1)*scene.count()+i);
        q.venue=c.partitions[k].scope.venue_id;
        q.trading_day=routes[k].binding.day();
        Sample m{};
        std::visit([&](auto& lane) {
          auto t=send(lane,q,term,m);
          peers[k].submit(c.partitions[k],term,q,t.order);
          require(lane.gateway->withdraw_unsent(t,q.receive_time_ns+2)==B::Refused,"sent withdrawal");
          if (term==1 && i+1==scene.count()) last=t;
          else report(lane,q,term,k,t,q.receive_time_ns,peers[k],c.partitions[k]);
        },w.lanes[k]);
      }
    };
    connect(older,first,old_peers,old_pins,1);
    issue(older,first,old_peers,1);
    step(second,2);
    require(!group->capture_retirement(first.group.generation),"working ticket");
    connect(newer,second,new_peers,new_pins,2);
    issue(newer,second,new_peers,2);
    std::visit([&](auto& lane) {
      report(lane,feed.tick(scene.count()-1),1,route_count-1,last,scene.start(3)-30,
             old_peers.back(),first.partitions.back());
    },older.lanes.back());
    step(third,3);
    auto single=group->capture_retirement(first.group.generation);
    auto joint=group->capture_retirement(second.group.generation);
    auto wrong=group->capture_retirement(second.group.generation);
    auto first_loss=group->capture_retirement(second.group.generation);
    auto last_loss=group->capture_retirement(second.group.generation);
    require(single && joint && wrong && first_loss && last_loss,"crossed capture");
    std::array<Audit::Segment,4> history{{{first,{}},{second,{}},{third,{}},{fourth,{}}}};
    std::array<D::Key,2> keys{};
    std::async(std::launch::async,[&,a=group->owner().source(first.group.generation).value(),
                                   b=group->owner().source(second.group.generation).value()] {
      auto one=receipt(a,first,std::move(old_peers),path/"joined1",&history[0].archive);
      auto two=receipt(b,second,std::move(new_peers),path/"joined2",&history[1].archive);
      keys={one->key(),two->key()};
      const D* ordered[]{one.get(),two.get()};
      const D* swapped[]{two.get(),one.get()};
      const auto prices=marks();
      require(!wrong->prepare(swapped,prices) && single->prepare(*one,prices) &&
              joint->prepare(ordered,prices),"crossed ordering");
      auto adverse=prices;
      --adverse.front().price_ticks;
      require(first_loss->prepare(ordered,adverse),"prepare loss on first route");
      adverse=prices;
      --adverse.back().price_ticks;
      require(last_loss->prepare(ordered,adverse),"prepare loss on last route");
    }).get();
    old_pins={};
    require(!group->publish_retirement(*single) && !group->publish_retirement(*joint),
            "out of order or pinned retirement");
    new_pins={};
    // Reservations arrive after all three candidates were prepared.
    Routes::Lease pin;
    auto* g=group->borrow<api::IbkrProtocol>(pin,0);
    api::RouteFixtureV1<api::IbkrFixture> f;
    auto binding=routes[0].binding;
    binding.scope=third.partitions[0].scope;
    api::Ticket unsent{};
    const U t=scene.start(3)+10;
    require(g && f.start(*g,binding,third.group.generation,11,event(0)) &&
            f.depth(*g,{11,1,t-2,t-1},t,t,unsent)==B::Reserved,"reserve before barrier");
    std::visit([&](auto& lane) {
      constexpr U k=route_count-1;
      using Fixture=typename std::decay_t<decltype(lane)>::Fixture;
      Routes::Lease tail;
      auto* last_route=group->borrow<typename Fixture::Protocol>(tail,k);
      auto b=routes[k].binding;
      b.scope=third.partitions[k].scope;
      api::Ticket held{};
      require(last_route && lane.fixture.start(*last_route,b,third.group.generation,11+k,event(k)) &&
              lane.fixture.depth(*last_route,{11+k,1,t,t+1},t+2,t+2,held)==B::Reserved,
              "last route late reservation");
      const auto before=log->cut().attempted;
      for (auto* candidate:{first_loss.get(),last_loss.get()}) {
        require(!group->publish_retirement(*candidate) && group->retained()==3 &&
                group->owner().settled().accounts().empty() && !group->evidence_lost() &&
                log->cut().attempted==before,"insufficient live credit must not publish any checkpoint row");
        for (U id:{binding.scope.account_id,b.scope.account_id}) {
          const auto x=group->owner().exposure(id);
          require(x && x->held==lots && x->filled==2*scene.rounds*lots && x->available==0,
                  "both reservations and original fills stay intact");
        }
      }
      require(last_route->withdraw_unsent(held,t+3)==B::Withdrawn,"release last local reservation");
    },newer.lanes.back());
    require(group->publish_retirement(*joint) && !group->publish_retirement(*joint) &&
            group->retained()==1,"crossed settlement");
    std::async(std::launch::async,[&]{
      single.reset(); joint.reset(); wrong.reset(); first_loss.reset(); last_loss.reset();
    }).get();
    step(fourth,4);
    const U now=scene.start(4)+1;
    require(f.submit(*g,unsent,80000,now)==B::Refused &&
            g->withdraw_unsent(unsent,now)==B::Withdrawn &&
            g->withdraw_unsent(unsent,now)==B::Replay &&
            !g->positions().position(api::Direction::Long).pending_open &&
            !group->owner().exposure(binding.scope.account_id)->held &&
            !group->owner().status(0)->active,"withdraw after barrier");
    // Give the next day a real business row so the audit joins four
    // non-empty archive prefixes, including two already reclaimed owners.
    Routes::Lease after;
    auto* fresh=group->borrow<api::IbkrProtocol>(after,0);
    binding.scope=fourth.partitions[0].scope;
    api::Ticket local{};
    require(fresh && f.start(*fresh,binding,fourth.group.generation,11,event(0)) &&
            f.depth(*fresh,{11,1,now+1,now+2},now+3,now+3,local)==B::Reserved &&
            fresh->withdraw_unsent(local,now+4)==B::Withdrawn,"withdraw after publication");
    const auto raw=log->finish();
    require(raw.seal && !group->evidence_lost(),"crossed notification seal");
    const auto check=api::CounterCheckpointV1::recover(path/"crossed-journal",manifest(),*raw.seal,
                                                       {16384,1<<24});
    if (!check.complete) std::cerr<<"crossed difference "<<check.difference.ordinal<<' '
                                  <<check.difference.field<<'\n';
    require(check.complete && check.state.notices_matched() && check.state.retired_through==second.group.generation &&
            check.state.view.held==0 && !check.state.view.longs.pending_open,
            "crossed and withdrawn notification replay");
    for (U i=2;i<history.size();++i) {
      const auto generation=history[i].config.group.generation;
      const auto tip=group->owner().published(generation);
      const auto file=path/("active"+std::to_string(i));
      const auto copy=std::async(std::launch::async,[&,src=group->owner().source(generation).value()] {
        return src.copy(file);
      }).get();
      require(copy && copy->cut.attempted==tip,"active segment evidence");
      history[i].archive={file,*copy,tip};
    }
    const auto& pool=resources.readers();
    auto prices=marks();
    const Audit::Archive journal{path/"crossed-journal",*raw.seal,log->cut().attempted};
    const Audit::Retirement witness{keys,prices};
    const auto inspect=[&](bool supply=true) {
      return Audit::inspect(manifest(),journal,history,routes,funds,pool,16384,
                            {&witness,supply ? 1U : 0U});
    };
    const auto observation=log->monitor().value();
    const auto review=[&](const auto& sample,U tip){
      return Audit::review(sample,tip,journal,history,routes,funds,pool,16384,{&witness,1});
    };
    require(review(observation,journal.published).decision==Audit::Decision::AwaitFreshGrant &&
            review(observation,journal.published+1).decision==Audit::Decision::Freeze,
            "exact external cutoff required");
    auto failed=observation;
    failed.fault=true;
    failed.exposure.verified=0;
    --failed.exposure.confirmed;
    require(review(failed,journal.published).decision==Audit::Decision::Reconcile &&
            review(failed,journal.published).missing_from==journal.published,"failed writer stays frozen");
    const api::CounterCheckpointV1::Budget limits{16384,1U<<24};
    const auto image=path/"joined-image",tail=path/"joined-tail";
    const auto recovery_pin=api::CounterCheckpointV1::create(journal.path,manifest(),journal.seal,
                                                    route_count,image,limits,tail);
    require(bool(recovery_pin),"joined recovery checkpoint");
    const auto recover=[&](const auto& receipt){
      return Audit::recover(failed,journal.published,journal,history,routes,funds,pool,limits,
                            {&witness,1},image,receipt,tail);
    };
    auto stale=*recovery_pin;
    ++stale.ordinal;
    const auto blocked=recover(stale);
    require(blocked.review.decision==Audit::Decision::Freeze && !blocked.candidate.complete,
            "mismatched recovery proof");
    const auto rebuilt=recover(*recovery_pin);
    require(rebuilt.review.decision==Audit::Decision::AwaitFreshGrant &&
            rebuilt.candidate.complete && rebuilt.candidate.state==check.state,
            "independent restore still requires fresh grant");
    const auto result=inspect();
    if (!result.matched()) std::cerr<<"joined difference "<<result.ordinal<<' '
                                   <<result.segment<<' '<<result.difference<<'\n';
    require(result.matched() && inspect(false).difference=="missing_retirement","joined recovery");
    std::swap(keys[0],keys[1]);
    require(inspect().difference=="receipt_key","independent receipt order");
    std::swap(keys[0],keys[1]);
    ++prices[0].price_ticks;
    require(inspect().difference=="settlement_mark","independent mark");
  }

  bool run(const Path& path,bool full,bool enforce) {
    // Keep execution and native journal writers runnable concurrently.
    // A dedicated polling publisher must not wait for either writer.
    Placement placement(full,2);
    const U journal_capacity=full || joint ? 65536 : 16384;
    const U window=(joint?256:2)*route_count;
    // Per live order, allow four pairs (working, partial, cancel report,
    // fill), one protective cancel request and one duplicate notice.
    const U inflight_rows=10*window;
    using Check=api::CounterCheckpointV1;
    const Check::Budget limits{samples.size()*32,scene.count()*16384,scene.count()*96};
    api::CounterResourcesV1::Plan budget{3,first.memory_budget_bytes,journal_capacity,
                                        scene.count()*32768,384,limits};
    const auto lease=resources.admit(budget);
    require(bool(lease),"shared process admission");
    std::cout<<"reserved_bytes="<<lease.memory_bytes<<" archive_budget="<<lease.disk_bytes
             <<" native_inflight_rows="<<inflight_rows<<" reader_credit="<<resources.readers().available()<<std::endl;
    SyncReport syncs(segments);
    syncs.native.delay=joint;
    auto log=std::make_shared<api::CounterJournalV1>(manifest(),journal_capacity,path/"native",syncs.native.io(),inflight_rows);
    std::shared_ptr<api::ICounterEvidenceV1> evidence=log;
    std::shared_ptr<Pressure> pressure;
    if (!full && !joint && segments==10) evidence=pressure=std::make_shared<Pressure>(*log,confirmed);
    U peak_native_gap=0;
    api::CounterSnapshotV1 snapshots(*log,manifest(),limits,path/"native",path);
    auto group=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
        {3,lease.owner_bytes,18,samples.size()},funds,path/"1",routes,3,evidence,syncs.segment.front().primary.io());
    require(bool(group),"mixed start");
    Workload w(false,false);
    QuoteFeed feed(scene,first,1,segments);
    Config current=first;
    std::vector<Turnover> times(segments-1);
    // Workers never consult the owner or emit diagnostics on the hot path.
    std::atomic<const char*> phase{"idle"};
    std::future<Ticket> settlement;
    Ticket publishing;
    std::future<void> cleanup;
    using Prepared=std::pair<std::unique_ptr<Routes::Prepared>,Peers>;
    std::optional<Peers> peers{std::in_place};
    for (U k=0;k<route_count;++k) (*peers)[k].start(first.partitions[k],1,event(k),scene.rounds);
    std::array<Routes::Lease,route_count> leases;
    Routes::Lease previous;
    U peak_switch=0,peak_lag=0,peak_wait=0,peak_active=0;
    U switching=0;
    struct Cut { Config config; U term; Peers peers; Routes::Lease pin; };
    std::optional<Cut> waiting;
    auto done=[](auto& f){return f.valid() && f.wait_for(0s)==std::future_status::ready;};
    // A negative probe needs only the owner cursors. Check it before
    // leaving the trading CPU, on the original settlement clock.
    auto can_resume=[&] {
      if (!publishing) return true;
      const auto rows=publishing->checkpoint_rows();
      const auto state=log->monitor();
      require(state && !state->fault && log->writable() && !group->evidence_lost() &&
              rows && rows<=journal_capacity-inflight_rows && rows<=UINT64_MAX-state->cut.attempted,
              "invalid deferred retirement");
      const std::chrono::nanoseconds age(elapsed_ns()-times.at(confirmed).started);
      require(age<settlement_timeout,"retirement timeout");
      return evidence->can_checkpoint(rows);
    };
    // At most one snapshot is computed against a given opening book.
    // A second closed segment may wait while its successor keeps trading.
    auto service_cuts=[&] {
      if (done(cleanup)) cleanup.get();
      if (!cleanup.valid() && done(settlement)) {
        publishing=settlement.get();
        require(!group->publish_retirement(*publishing),"leased generation reclaimed");
        previous={};
      }
      if (publishing) {
        using Status=Routes::Retirement::Status;
        const bool deferred=publishing->status()==Status::Deferred;
        if (!group->publish_retirement(*publishing)) {
          require(!deferred && publishing->status()==Status::Deferred && !group->evidence_lost(),
                  "retirement publication failed");
          phase="deferred";
          return;
        }
        require(publishing->status()==Status::Published && !group->publish_retirement(*publishing),
                "exactly one retirement");
        times.at(confirmed).published=elapsed_ns();
        ++confirmed;
        if (confirmed+1<segments)
          require(snapshots.request(log->cut().attempted),"checkpoint request");
        cleanup=std::async(std::launch::async,[old=std::move(publishing),&row=times.at(confirmed-1)]() mutable {
          old.reset();
          row.released=elapsed_ns();
        });
      }
      if (!waiting || settlement.valid()) return;
      const auto generation=waiting->config.group.generation;
      auto ticket=group->capture_retirement(generation);
      require(ticket && !group->publish_retirement(*ticket),"unconfirmed retirement");
      previous=std::move(waiting->pin);
      phase="starting";
      settlement=std::async(std::launch::async,[&,cut=std::move(*waiting),
          source=group->owner().source(generation).value(),ticket=std::move(ticket)]() mutable {
        auto& row=times.at(cut.term-1);
        row.started=elapsed_ns();
        const auto dir=path/("cut"+std::to_string(cut.term));
        auto item=receipt(source,cut.config,std::move(cut.peers),dir,nullptr,&phase,
                          &syncs.segment.at(cut.term-1));
        phase="prepare";
        require(ticket->prepare(*item,marks()),"confirmed settlement preparation");
        phase="remove_files";
        std::filesystem::remove_all(dir/"copy");
        std::filesystem::remove_all(dir/"origin");
        row.prepared=elapsed_ns();
        phase="prepared";
        return std::move(ticket);
      });
      waiting.reset();
    };
    for (U term=1;term<=segments;++term) {
      const U generation=current.group.generation;
      const auto next=S::successor(current,scene.trading_day(term+1)).value();
      std::future<Prepared> ready;
      auto prepare_next=[&] { ready=std::async(std::launch::async,[&,next,n=term+1] {
        auto& row=times.at(n-2);
        row.successor_start=elapsed_ns();
        std::array<api::Offset,route_count> offsets;
        for (U i=0;i<route_count;++i) offsets[i]=offset(i,n);
        auto plan=group->prepare(next,{next.group,scene.trading_day(n),n,scene.start(n)},
                              path/std::to_string(n),offsets,syncs.segment.at(n-1).primary.io());
        require(bool(plan),"background preparation");
        Workload types(false,false);
        Peers standby;
        for (U k=0;k<route_count;++k) {
          standby[k].start(next.partitions[k],n,event(k),scene.rounds);
          std::visit([&](const auto& lane) {
            using Fixture=typename std::decay_t<decltype(lane)>::Fixture;
            require(group->stage<typename Fixture::Protocol>(*plan,k,
                    Fixture::vendor==api::Vendor::Ibkr),"stage adapter");
          },types.lanes[k]);
        }
        row.staged=elapsed_ns();
        return Prepared{std::move(plan),std::move(standby)};
      }); };
      auto service=[&](bool placed=false) {
        const bool resume=can_resume();
        if (placed && !resume) return;
        if (placed) placement.leave();
        if (resume) service_cuts();
        if (!ready.valid() && term<segments && group->retained()<3 && !cleanup.valid())
          prepare_next();
        if (placed) placement.enter();
      };
      service();
      for (U k=0;k<route_count;++k) {
        auto b=routes[k].binding;
        b.scope=current.partitions[k].scope;

        std::visit([&](auto& lane){
          using Fixture=typename std::decay_t<decltype(lane)>::Fixture;
          lane.connection=11+k;
          lane.fixture.offset=offset(k,term);
          lane.gateway=group->borrow<typename Fixture::Protocol>(leases[k],k);
          require(lane.gateway && lane.fixture.start(*lane.gateway,b,generation,lane.connection,
                  event(k),Fixture::vendor==api::Vendor::Ibkr),"mixed login");
        },w.lanes[k]);
      }
      if (term==1) {
        placement.producer();
        feed.publish(full?scene.interval_us:0,placement.dedicated_feed());
      }
      placement.enter();
      if (switching) peak_switch=std::max(peak_switch,elapsed_ns()-switching);
      // Two or 256 live orders per route before the first response. Only
      // issue timestamps belong to the original command on the mirror.
      std::vector<api::Ticket> pending(window);
      U completed=0,now=0;
      auto complete=[&] {
        const U k=completed%route_count;
        const auto& original=feed.tick((term-1)*scene.count()+completed);
        std::visit([&](auto& lane){
          report(lane,original,term,k,pending[completed%window],now,(*peers)[k],current.partitions[k]);
        },w.lanes[k]);
        ++completed;
      };
      const auto failure=[&](U failed,bool reporting) {
        // Only inspect the cold snapshot after unwinding the hot path.
        const auto snapshot=group->owner().monitor(0,scene.count());
        std::cerr<<"mixed_failure segment="<<term<<" reporting="<<reporting
                 <<" index="<<(term-1)*scene.count()+failed<<" route="<<failed%route_count
                 <<" native_lost="<<group->evidence_lost()<<" native_failed="<<log->failed()
                 <<" native_capacity="<<journal_capacity;
        gtrader::test::describe_counter_failure_v1(std::cerr,*log);
        if (snapshot)
          std::cerr<<" pending="<<snapshot->pending_business<<" high="<<snapshot->high_rows
                   <<" backlog="<<snapshot->backlog<<" protecting="<<snapshot->protecting
                   <<" failed_writers="<<snapshot->failed_writers;
        std::cerr<<std::endl;
      };
      for (U i=0;i<scene.count();++i) {
        const U index=(term-1)*scene.count()+i,k=i%route_count;
        if (!feed.arrived(index)) {
          group->warm_next(k);
          while (!feed.arrived(index)) relax_cpu();
        }
        if (!(i%128)) {
          if (publishing || done(settlement) || done(cleanup)) {
            const auto begin=elapsed_ns();
            service(true);
            peak_wait=std::max(peak_wait,elapsed_ns()-begin);
          }
          const auto m=group->owner().monitor(0,scene.count());
          require(m && !m->failed_writers && !m->protecting,"mixed writer health");
          peak_lag=std::max(peak_lag,m->backlog);
          const auto observation=log->monitor();
          const bool healthy=!log->failed() && !group->evidence_lost();
          if (!observation || observation->fault || !healthy) failure(i,false);
          require(observation && !observation->fault,"owner archive exposure");
          peak_native_gap=std::max(peak_native_gap,observation->outstanding());
          require(healthy,"native writer health");
          peak_active=std::max(peak_active,m->state.active);
        }
        bool reporting=false;
        try {
          runtime::HotPathIoScopeV1 hot;
          auto q=feed.tick(index);
          q.venue=current.partitions[k].scope.venue_id;
          q.trading_day=routes[k].binding.day(); q.trading_day.yyyymmdd=std::uint32_t(scene.trading_day(term));
          auto& m=samples[index];
          pending[i%window]=std::visit([&](auto& lane){return send(lane,q,term,m);},w.lanes[k]);
          (*peers)[k].submit(current.partitions[k],term,q,m.order);
          m.a=feed.record(index,m.b,m.c,m.d);
          now=q.receive_time_ns;
          if (i+1==window) {
            const auto n=group->owner().status(0).value().active;
            require(n==window,"mixed outstanding window");
            peak_active=std::max(peak_active,n);
          }
          if (i+1>=window) {
            reporting=true;
            complete();
          }
        } catch (...) {
          failure(reporting ? completed : i,reporting);
          throw;
        }
      }
      try {
        while (completed<scene.count()) {
          runtime::HotPathIoScopeV1 hot;
          now+=10;
          complete();
        }
      } catch (...) {
        failure(completed,true);
        throw;
      }
      switching=elapsed_ns();
      placement.leave();
      if (group->evidence_lost()) {
        std::cerr<<"mixed_drain_failure segment="<<term<<" native_capacity="<<journal_capacity;
        gtrader::test::describe_counter_failure_v1(std::cerr,*log);
        std::cerr<<std::endl;
        require(false,"native drain health");
      }
      const auto state=group->owner().status(0);
      require(state && !state->denials && state->available_slots+state->active==scene.capacity(),"mixed capacity");
      // Untimed fixtures may run without a producer interval. The timed
      // driver never waits for storage: exhaustion fails the run.
      if (term<segments) {
        auto& row=times.at(term-1);
        row.barrier=elapsed_ns();
        row.ready_at_barrier=done(ready);
        if (enforce && !row.ready_at_barrier) {
          const bool settling=publishing || settlement.valid(),cleaning=cleanup.valid();
          const bool settled=publishing || done(settlement),cleaned=done(cleanup);
          std::cerr<<"credit_failure_term="<<term<<" retained="<<group->retained()
                   <<" confirmed="<<confirmed<<" queued="<<bool(waiting)
                   <<" settling="<<settling<<" settlement_ready="<<settled
                   <<" phase="<<(settling ? phase.load() : "idle")
                   <<" cleaning="<<cleaning<<" cleanup_ready="<<cleaned
                   <<" successor_started="<<ready.valid()<<std::endl;
          // Only read rows synchronized through get() or a successful wait.
          const U complete=confirmed-U(cleaning && !cleaned);
          for (U i=0;i<complete;++i) times.at(i).print(i+1);
          require(false,ready.valid() ? "successor missed barrier" : "segment credits exhausted");
        }
      }
      while (!ready.valid() && term<segments) {
        service();
        if (!ready.valid()) std::this_thread::sleep_for(100us);
      }
      if (term<segments) {
        auto [prepared,standby]=ready.get();
        require(prepared && group->arm(*prepared) && group->advance(scene.start(term+1)),
                "mixed switch");
        require(!waiting,"bounded settlement queue");
        times.at(term-1).closed=elapsed_ns();
        waiting.emplace(Cut{current,term,std::move(*peers),leases.front()});
        leases={};
        peers.emplace(std::move(standby));
        current=next;
      }
    }
    while (waiting || publishing || settlement.valid() || cleanup.valid()) {
      if (can_resume()) service_cuts();
      std::this_thread::sleep_for(100us);
    }
    require(!pressure || pressure->held==2*(segments-1),"deferred retirement coverage");
    U released=0,term_number=0;
    for (const auto& row:times) {
      require(row.closed && row.closed<=row.started && row.started<=row.prepared &&
              row.prepared<=row.published && row.published<=row.released &&
              released<=row.published,"invalid settlement turnover");
      require(row.successor_start && row.successor_start<=row.staged &&
              row.staged<=row.closed && row.barrier<=row.closed,"invalid successor clock");
      released=row.released;
      row.print(++term_number);
    }
    const auto& owner=group->owner();
    for (U k=0;k<route_count;++k) {
      const auto& s=current.partitions[k].scope;
      const U held=k ? 0 : 8;
      const U total=scene.rounds*lots*segments;
      const auto cash=owner.exposure(s.account_id);
      const auto& ledger=owner.settled().accounts().at(s.account_id);
      const auto carried=total-scene.rounds*lots;
      const U fee=2+k,margin=100+7*k;
      require(ledger.commission==std::int64_t(fee*carried) &&
              ledger.used_margin==std::int64_t(margin*carried) &&
              ledger.available==std::int64_t(capital-(margin+fee)*carried),"settled capital");
      require(cash && cash->held==held && cash->filled==scene.rounds*lots-held &&
              cash->available==capital-(margin+fee)*total && cash->frozen_margin==margin*held &&
              cash->frozen_fees==fee*held && cash->commission==fee*(scene.rounds*lots-held) &&
              owner.position(s.account_id,s.venue_id,s.instrument_id)==std::int64_t(total-held) &&
              owner.settled().position(s.account_id,s.venue_id,s.instrument_id)==
                  std::int64_t(total-scene.rounds*lots),"final exposure and carry");
      std::visit([&](auto& lane) {
        const auto& risk=lane.gateway->positions();
        const auto& l=risk.position(api::Direction::Long);
        const auto& r=risk.position(api::Direction::Short);
        require(!risk.frozen() && !r.today && !r.yesterday &&
                (routes[k].offset==api::Offset::Open ?
                  l.yesterday==total/2 && l.today==total/2-held && l.pending_open==held :
                  !l.today && !l.yesterday),"gross position carry");
      },w.lanes[k]);
    }
    const auto final=owner.source(current.group.generation).value();
    std::async(std::launch::async,[&] {
      auto replay=recover_final(final,path/"tail",syncs.segment.back().local.io());
      for (U k=0;k<route_count;++k) {
        auto f=funds[k];
        f.group=current.group;
        const auto cash=replay->funds(f);
        const U held=k ? 0 : 8;
        require(cash && cash->working_lots==held && cash->filled_lots==scene.rounds*lots-held,
                "recovered pending risk");
      }
    }).get();
    require(confirmed==segments-1 && group->retained()==1 && partial && duplicates && amended && cancelled && rejected==1 && reversed==1,
            "mixed coverage");
    // End capture only after the final settlement publication. Cold audit
    // must agree with the live last segment, including the two unresolved orders.
    const auto raw=log->finish();
    const auto monitor=log->monitor();
    require(monitor && !monitor->fault && !monitor->outstanding() &&
            monitor->exposure.verified==monitor->cut.attempted,"native monitor cutoff");
    require(!group->evidence_lost() && raw.seal &&
            raw.seal->cut.attempted==log->progress().verified,"native capture seal");
    if (joint) require(syncs.native.stalls==1 && peak_active>=1024 && peak_native_gap,
                       "combined pressure coverage");
    const auto file=path/"checkpoint",tail=path/"sealed-tail";
    const auto started=elapsed_ns();
    const auto image=snapshots.finalize(*raw.seal,file,tail);
    require(bool(image),"mixed checkpoint");
    const auto checkpoint_at=image->ordinal;
    const auto resume=elapsed_ns();
    const auto restored=Check::recover(tail,manifest(),*raw.seal,limits,file,&*image);
    const auto resumed=elapsed_ns();
    std::cout<<"periodic_images="<<snapshots.images()<<" suffix_rows="<<restored.transitions
             <<" recovery_ns="<<resumed-resume<<std::endl;
    if (!restored.complete) std::cerr<<"native difference "<<restored.difference.ordinal<<' '
                                    <<restored.difference.field<<'\n';
    require(restored.complete && restored.state.notices_matched() &&
            restored.transitions+checkpoint_at==log->cut().attempted &&
            restored.state.retired_through+1==current.group.generation &&
            restored.state.consumer==18 && restored.state.orders.size()==scene.count() &&
            restored.state.routes.size()==route_count &&
            restored.state.settled.size()==route_count,"native retirement prefix");
    for (U k=0;k<route_count;++k) {
      const auto& s=current.partitions[k].scope;
      const auto live=owner.exposure(s.account_id).value();
      const auto& cash=restored.state.accounts.at(s.account_id);
      const auto& pos=restored.state.contracts.at({s.account_id,s.venue_id,s.instrument_id});
      require(cash.admitted-cash.filled==live.held && cash.filled==live.filled &&
              cash.base==live.available+cash.admitted*(cash.margin+cash.fee) &&
              cash.margin*live.held==live.frozen_margin && cash.fee*live.held==live.frozen_fees &&
              cash.fee*cash.filled==live.commission &&
              owner.position(s.account_id,s.venue_id,s.instrument_id)==
                  std::int64_t(pos.buys)-std::int64_t(pos.sells),"recovered account economics");
      std::visit([&](auto& lane) {
        const auto& risk=lane.gateway->positions();
        require(pos.longs==risk.position(api::Direction::Long) &&
                pos.shorts==risk.position(api::Direction::Short),"native pending offsets");
      },w.lanes[k]);
    }
    if (!full) {
      auto baseline=Check::recover(path/"native",manifest(),*raw.seal,limits);
      require(baseline.complete && baseline.state==restored.state,"mixed snapshot equivalence");
    }
    const U peak_orders=std::max(restored.peak_orders,snapshots.peak_orders());
    const U peak_entries=std::max(restored.peak_entries,snapshots.peak_entries());
    require(peak_orders<=3*scene.count() && peak_entries<=limits.index_entries,
            "native history exceeded live retention");
    std::cout<<"retention_segments="<<segments<<" order_high_water="<<peak_orders
             <<" entry_high_water="<<peak_entries<<" entry_limit="<<limits.index_entries
             <<" checkpoint_limit="<<limits.checkpoint_bytes<<'\n';
    std::cout<<"native_verified="<<raw.seal->cut.attempted<<" checkpoint_at="<<checkpoint_at
             <<" checkpoint_bytes="<<image->checkpoint.length<<" checkpoint_ns="<<resume-started
             <<" resume_ns="<<resumed-resume<<" native_peak_gap="<<peak_native_gap
             <<" native_replay=matched"<<std::endl;
    std::cout<<"mixed_peak_switch_ns="<<peak_switch<<" mixed_peak_service_ns="<<peak_wait
             <<" mixed_peak_backlog="<<peak_lag<<" mixed_active_sampled="<<peak_active
             <<" peak_rss_bytes="<<peak_rss()<<std::endl;
    std::cout<<"mixed_protocols="<<protocols<<" orders="<<samples.size()<<" slots="<<scene.capacity()
             <<" segments="<<segments<<" confirmed="<<confirmed<<" retained="<<group->retained()
             <<" partial="<<partial<<" duplicates="<<duplicates<<" amended="<<amended
             <<" cancelled_late="<<cancelled<<" rejected="<<rejected<<" reversed="<<reversed
             <<" frozen=8 replay=matched"<<std::endl;
    return !full || feed.validate(enforce,scene,true);
  }
};
