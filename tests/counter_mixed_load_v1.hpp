// Included by the five-protocol load driver. The second receiver consumes
// independent fixture plans only after the native peer validates the wire.
struct MixedLoad {
  using Kind=MemoryRouteKindV1;
  using Ticket=std::unique_ptr<Routes::Retirement>;
  const U segments;
  const bool joint;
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
  Scenario scene;
  Config first;
  api::CounterResourcesV1 resources;
  std::array<Routes::Route,route_count> routes;
  std::vector<R::Funding> funds;
  std::vector<Sample> samples;
  U confirmed{},partial{},duplicates{},amended{},cancelled{},reversed{},rejected{};
  api::Ticket rejected_ticket{};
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
  using Audit=api::CounterAuditV1;
  using State=runtime::AsyncArchiveWorkerV1::State;
  struct PublishedCut {
    U tip,attempt;
    bool matches(const auto& progress) const {
      return tip && attempt && progress.attempt==attempt && progress.published==tip &&
          progress.local.state!=State::Failed && progress.local.confirmed<=tip &&
          (progress.local.state!=State::Drained || progress.local.confirmed==tip);
    }
    bool confirmed(const auto& progress) const {
      return matches(progress) && progress.local.confirmed==tip;
    }
  };
  struct Copy {
    PublishedCut cut;
    runtime::ReplaySealV1 seal;
    U copied;
  };
  // Cold coordinator only. Both writers read the same published memory prefix.
  // Never register replay evidence or start settlement on a copy alone.
  static Copy copy_cut(const S::Source& source,const Path& path) {
    const auto start=source.progress();
    const PublishedCut cut{start.published,start.attempt};
    require(cut.matches(start),"unavailable primary");
    const auto deadline=Clock::now()+60s;
    const auto seal=source.copy_through(path,cut.tip);
    require(seal && seal->cut.attempted==cut.tip,"copy seal");
    const auto copied=elapsed_ns();
    for (;;) {
      const auto progress=source.progress();
      require(cut.matches(progress) && progress.local.confirmed>=start.local.confirmed,
              "primary changed during copy");
      if (start.local.confirmed<cut.tip) require(Clock::now()<deadline,"writer timeout");
      if (progress.local.confirmed==cut.tip) return {cut,*seal,copied};
      std::this_thread::sleep_for(1ms);
    }
  }
  std::unique_ptr<D> receipt(S::Source source,const Config& c,Peers peers,const Path& dir,
                             Audit::Archive* saved=nullptr) const {
    require(std::filesystem::create_directory(dir),"settlement directory");
    const auto begun=elapsed_ns();
    const auto [cut,copy,copied]=copy_cut(source,dir/"copy");
    const auto drained=elapsed_ns();
    const auto tip=cut.tip;
    auto independent=std::async(std::launch::async,[&]{return source.copy_through(dir/"origin",tip);});
    const auto& pool=resources.readers();
    auto replay=source.verify(dir/"copy",copy,tip,pool);
    require(replay && replay->complete() && !replay->difference(),"segment replay");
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
    auto origin=independent.get();
    const auto compared=elapsed_ns();
    require(origin && origin->cut.attempted==tip,"independent seal");
    R::Reconciliation proof{*origin,c.group.generation,c.partitions.front().scope.trading_day,
                            accounts,positions,orders,evidence};
    const U budget=scene.count()*4096;
    auto pin=std::make_shared<S::Source>(source);
    auto item=D::prepare_current(*replay,18,dir/"copy",proof,ends,
        [weak=std::weak_ptr<S::Source>(pin),cut,origin]() -> std::optional<runtime::ReplaySealV1> {
      const auto live=weak.lock();
      return live && cut.confirmed(live->progress()) ? origin : std::nullopt;
    },pool,budget);
    require(bool(item),"independent settlement comparison");
    Sink sink(dir,budget);
    (void)item->submit_once(sink,dir);
    require(item->resolve(sink)==D::Status::Confirmed,"settlement confirmation");
    require(gtrader::test::verify_counter_daily_v1(*item->projection(),c,scene.rounds*lots,
                                                    funds),
            "per-market daily ledger");
    if (saved) *saved={dir/"copy",copy,tip};
    else std::cout<<"settlement_generation="<<c.group.generation<<" rows="<<tip
                  <<" copy_ns="<<copied-begun<<" remaining_drain_ns="<<drained-copied
                  <<" replay_and_origin_ns="<<compared-drained
                  <<" reconciliation_ns="<<elapsed_ns()-compared<<std::endl;
    return item;
  }
  template<bool trace=false,class F>
  api::Ticket send(Channel<F>& lane,const Quote& q,U term,Sample& sample,
                   std::span<MixedTrace> probes={}) {
    auto& g=*lane.gateway;
    auto& f=lane.fixture;
    const U id=(term-1)*scene.rounds+q.sequence,t=q.receive_time_ns;
    api::Ticket ticket{};
    constexpr bool instrument=trace && Channel<F>::Fixture::vendor==api::Vendor::Fix;
    if constexpr (instrument) probes[id-1].begin();
    sample.b=elapsed_ns();
    if constexpr (instrument) {
      const auto bytes=f.snapshot(g.protocol().expected_inbound());
      probes[id-1].frame=elapsed_ns();
      require(g.depth({lane.connection,q.sequence,t-1,t},{bytes},t+1,t+1,ticket)==B::Reserved,"mixed reserve");
      probes[id-1].reserved=elapsed_ns();
    } else {
      require(f.depth(g,{lane.connection,q.sequence,t-1,t},t+1,t+1,ticket)==B::Reserved,"mixed reserve");
    }
    require(f.submit(g,ticket,id,t+2)==B::Submitted,"mixed submit");
    sample.c=elapsed_ns();
    if constexpr (instrument) probes[id-1].end();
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
        rejected_ticket=ticket;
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
        require(Peer::received(g,change,id,segments*scene.rounds),"mixed amend command");
        require(Peer::accept(g,change,id,lane.connection,t+5),"mixed amend acceptance");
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

  // Sample once. A late completion during diagnostics cannot reopen a missed cut.
  static const char* barrier_failure(bool paced,const auto& ready) {
    if (!paced) return nullptr;
    if (!ready.valid()) return "segment credits exhausted";
    return ready.wait_for(0s)==std::future_status::ready ? nullptr : "successor missed barrier";
  }

  // Deliver the final term-one execution after term two has already filled.
  // Neither the older receipt alone nor two out-of-order receipts suffice.
  void interleaved(const Path& path) {
    {
      std::future<void> next;
      require(!barrier_failure(false,next) && barrier_failure(true,next),"missing segment credit");
      std::promise<void> prepare;
      next=prepare.get_future();
      const auto* missed=barrier_failure(true,next);
      prepare.set_value();
      require(missed && !barrier_failure(true,next) && next.valid(),"late preparation at barrier");
      next.get();
    }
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
    // A delayed cold retirement may overlap three successors. The fourth
    // slot is usable, and a fifth cannot be armed before a prefix retires.
    {
      auto bounded=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
          {4,scene.memory(),18,samples.size()},funds,path/"bounded-1",routes,4);
      require(bool(bounded),"bounded start");
      auto c=first;
      for (U term=2;term<=5;++term) {
        c=S::successor(c,scene.day).value();
        const auto now=scene.start(term);
        const bool armed=bounded->arm(c,{c.group,scene.day,term,now},
                                      path/("bounded-"+std::to_string(term)));
        if (term==5) require(!armed && bounded->retained()==4,"bounded fifth slot");
        else require(armed && bounded->advance(now),"bounded successor");
      }
    }
    // Hold the first primary sync until the cold coordinator opens its copy.
    // The old drain-first order hits the bounded escape and fails the check.
    struct Hold {
      Path copy;
      bool first{true};
      std::atomic<bool> observed{};
      static int sync(void* raw,int fd) noexcept {
        auto& self=*static_cast<Hold*>(raw);
        if (self.first) {
          self.first=false;
          const auto deadline=Clock::now()+15s;
          while (::access(self.copy.c_str(),F_OK)!=0 && Clock::now()<deadline)
            std::this_thread::sleep_for(1ms);
          self.observed=::access(self.copy.c_str(),F_OK)==0;
        }
        return ::fsync(fd);
      }
    } hold{path/"joined1"/"copy"};
    auto log=std::make_shared<api::CounterJournalV1>(manifest(),16384,path/"crossed-journal");
    auto group=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
        {3,scene.memory(),18,samples.size()},funds,path/"primary1",routes,3,log,{&hold,nullptr,Hold::sync});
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
      require(hold.observed.load(),"copy must overlap unconfirmed primary");
      auto progress=a.progress();
      const PublishedCut cut{progress.published,progress.attempt};
      require(cut.confirmed(progress),"primary confirmation");
      ++progress.attempt;
      require(!cut.matches(progress),"replacement primary");
      --progress.attempt;
      ++progress.published;
      require(!cut.matches(progress),"stale copy");
      --progress.published;
      progress.local.state=State::Failed;
      require(!cut.matches(progress),"failed primary");
      progress.local.state=State::Drained;
      --progress.local.confirmed;
      require(!cut.matches(progress),"short primary");
      progress.local.state=State::Running;
      require(cut.matches(progress) && !cut.confirmed(progress),"primary still draining");
      progress.local.confirmed=cut.tip+1;
      require(!cut.matches(progress),"overshot primary");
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

  template<bool trace=false>
  bool run(const Path& path,bool full,bool enforce,bool inherit_cpus=false) {
    require(!trace || !enforce,"mixed tracing is diagnostic only");
    const bool burst=joint && !full && segments==64;
    require(!inherit_cpus || (trace && burst),"inherited CPUs only for burst diagnostics");
    std::vector<MixedTrace> probes(trace ? samples.size()/route_count : 0);
    std::vector<unsigned char> warm(samples.size());
    // Keep execution and native journal writers runnable concurrently.
    // A dedicated polling publisher must not wait for either writer.
    Placement placement(full || (burst && !inherit_cpus),2);
    if (burst) std::cout<<"burst_placement="<<!inherit_cpus<<" applied="<<placement.applied()<<'\n';
    // A joint run may still be verifying the oldest generation when the
    // next successor must be staged. Reserve one additional bounded slot;
    // never wait for storage on the trading path.
    const U live_slots=joint ? 4 : 3;
    const U journal_capacity=full || joint ? 65536 : 16384;
    const U window=(joint?256:2)*route_count;
    // Per live order, allow four pairs (working, partial, cancel report,
    // fill), one protective cancel request and one duplicate notice.
    constexpr U report_rows=10;
    const U inflight_rows=report_rows*window;
    using Check=api::CounterCheckpointV1;
    const Check::Budget limits{samples.size()*32,scene.count()*16384,scene.count()*96};
    api::CounterResourcesV1::Plan budget{live_slots,first.memory_budget_bytes,journal_capacity,
                                        scene.count()*32768,384,limits};
    api::CounterResourcesV1::Observation observed{};
    const auto lease=resources.admit(budget,path,{scene.memory(),64ULL<<20},observed);
    std::cout<<"admission_rss_bytes="<<observed.rss_bytes
             <<" disk_available_bytes="<<observed.disk_available<<std::endl;
    require(bool(lease),"shared process admission");
    std::cout<<"reserved_bytes="<<lease.memory_bytes<<" archive_budget="<<lease.disk_bytes
             <<" native_inflight_rows="<<inflight_rows<<" reader_credit="<<resources.readers().available()<<std::endl;
    // Outlive the journal and all its aliases. A failed admission also
    // reports writer totals, including final drain after trading stops.
    struct Archive:gtrader::test::CounterArchiveIoV1 {
      ~Archive() { report(std::uncaught_exceptions() ? std::cerr : std::cout); }
    } archive;
    auto log=std::make_shared<api::CounterJournalV1>(manifest(),journal_capacity,path/"native",
                                                     archive.io(),inflight_rows);
    gtrader::test::CounterArchiveIoV1::QueuePeak queue_peak;
    U peak_native_gap=0,slow_cut=0,after_drain=0;
    std::shared_ptr<api::ICounterEvidenceV1> sink=log;
    std::shared_ptr<JointEvidence> joint_log;
    if (joint) {
      joint_log=std::make_shared<JointEvidence>(log);
      sink=joint_log;
    }
    std::shared_ptr<Pressure> pressure;
    if (!full && !joint && segments==10) sink=pressure=std::make_shared<Pressure>(*log,confirmed);
    api::CounterSnapshotV1 snapshots(*log,manifest(),limits,path/"native",path);
    auto group=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
        {live_slots,lease.owner_bytes,18,samples.size()},funds,path/"1",routes,live_slots,sink);
    require(bool(group),"mixed start");
    Workload w(false,false);
    QuoteFeed feed(scene,first,1,segments);
    Config current=first;
    std::future<Ticket> settlement;
    Ticket publishing;
    auto deferred_at=Clock::now();
    std::future<void> cleanup;
    using Prepared=std::pair<std::unique_ptr<Routes::Prepared>,Peers>;
    std::optional<Peers> peers{std::in_place};
    for (U k=0;k<route_count;++k) (*peers)[k].start(first.partitions[k],1,event(k),scene.rounds);
    std::array<Routes::Lease,route_count> leases;
    Routes::Lease previous;
    U peak_switch=0,peak_lag=0,peak_wait=0,peak_active=0;
    U switching=0,fixture_deferrals=0;
    struct Cut { Config config; U term; Peers peers; Routes::Lease pin; };
    std::optional<Cut> waiting;
    auto done=[](auto& f){return f.valid() && f.wait_for(0s)==std::future_status::ready;};
    // Probe on the owner before leaving the trading CPU. A deferred
    // ticket retains its original deadline and blocks later retirements.
    auto can_resume=[&] {
      if (!publishing) return true;
      const auto rows=publishing->checkpoint_rows();
      require(rows && rows<=journal_capacity-inflight_rows && log->writable() &&
              !group->evidence_lost() && Clock::now()-deferred_at<60s,"invalid deferred retirement");
      return sink->can_checkpoint(rows);
    };
    auto service_cuts=[&] {
      if (done(cleanup)) cleanup.get();
      if (!cleanup.valid() && done(settlement)) {
        publishing=settlement.get();
        require(!group->publish_retirement(*publishing),"leased generation reclaimed");
        previous={};
        deferred_at=Clock::now();
      }
      if (publishing) {
        using Status=Routes::Retirement::Status;
        const bool retry=publishing->status()==Status::Deferred;
        if (!group->publish_retirement(*publishing)) {
          require(!retry && publishing->status()==Status::Deferred && !group->evidence_lost(),
                  "retirement publication failed");
          return;
        }
        require(publishing->status()==Status::Published && !group->publish_retirement(*publishing),
                "exactly one retirement");
        ++confirmed;
        if (confirmed+1<segments)
          require(snapshots.request(log->cut().attempted),"checkpoint request");
        cleanup=std::async(std::launch::async,[old=std::move(publishing)]() mutable {old.reset();});
      }
      if (!waiting || settlement.valid()) return;
      const auto generation=waiting->config.group.generation;
      auto ticket=group->capture_retirement(generation);
      require(ticket && !group->publish_retirement(*ticket),"unconfirmed retirement");
      previous=std::move(waiting->pin);
      settlement=std::async(std::launch::async,[&,cut=std::move(*waiting),
          source=group->owner().source(generation).value(),ticket=std::move(ticket)]() mutable {
        const auto dir=path/("cut"+std::to_string(cut.term));
        auto item=receipt(source,cut.config,std::move(cut.peers),dir);
        require(ticket->prepare(*item,marks()),"confirmed settlement preparation");
        std::filesystem::remove_all(dir/"copy");
        std::filesystem::remove_all(dir/"origin");
        return std::move(ticket);
      });
      waiting.reset();
    };
    for (U term=1;term<=segments;++term) {
      const U generation=current.group.generation;
      const auto next=S::successor(current,scene.trading_day(term+1)).value();
      std::future<Prepared> ready;
      auto prepare_next=[&] { ready=std::async(std::launch::async,[&,next,n=term+1] {
        std::array<api::Offset,route_count> offsets;
        for (U i=0;i<route_count;++i) offsets[i]=offset(i,n);
        auto plan=group->prepare(next,{next.group,scene.trading_day(n),n,scene.start(n)},
                              path/std::to_string(n),offsets);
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
        return Prepared{std::move(plan),std::move(standby)};
      }); };
      auto service=[&] {
        if (can_resume()) service_cuts();
        if (!ready.valid() && term<segments && !waiting && group->retained()<live_slots && !cleanup.valid())
          prepare_next();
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
        feed.publish(full?scene.interval_us:0,placement.dedicated_feed(),placement.sibling_feed());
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
      auto diagnose=[&](bool reporting,U failed) {
        // Only inspect the cold snapshot after unwinding the hot path.
        const auto writing=archive.write.age(),syncing=archive.sync.age();
        const auto snapshot=group->owner().monitor(0,scene.count());
        std::cerr<<"mixed_failure segment="<<term<<" reporting="<<reporting
                 <<" index="<<(term-1)*scene.count()+failed<<" route="<<failed%route_count
                 <<" native_lost="<<group->evidence_lost()<<" native_failed="<<log->failed()
                 <<" native_admit="<<log->can_checkpoint(1)<<" native_limit="<<journal_capacity-inflight_rows;
        gtrader::test::describe_counter_failure_v1(std::cerr,*log);
        std::cerr<<" native_write_age_ns="<<writing<<" native_sync_age_ns="<<syncing
                 <<" native_peak_queued="<<queue_peak.queued<<" native_peak_gap="<<peak_native_gap;
        if (snapshot)
          std::cerr<<" pending="<<snapshot->pending_business<<" high="<<snapshot->high_rows
                   <<" backlog="<<snapshot->backlog<<" protecting="<<snapshot->protecting
                   <<" failed_writers="<<snapshot->failed_writers;
        std::cerr<<std::endl;
      };
      for (U i=0;i<scene.count();++i) {
        const U index=(term-1)*scene.count()+i,k=i%route_count;
        if (!feed.arrived(index)) {
          warm[index]=1;
          group->warm_next(k);
          warm_snapshot(w.lanes[k]);
          while (!feed.arrived(index)) relax_cpu();
        }
        // Capture the owner's outstanding prefix *during* the single slow
        // sync. No extra clock, waiting or sample selection on the producer.
        if (joint && index>128 && !slow_cut && !(index%8) && archive.blocking.load()) {
          const auto m=log->monitor();
          require(m && !m->fault,"archive stalled prefix");
          if (m->outstanding() && archive.blocking.load()) slow_cut=m->cut.attempted;
        }
        if (!(i%128)) {
          if ((publishing || done(settlement) || done(cleanup)) && can_resume()) {
            const auto begin=elapsed_ns();
            placement.leave();
            service();
            placement.enter();
            peak_wait=std::max(peak_wait,elapsed_ns()-begin);
          }
          const auto m=group->owner().monitor(0,scene.count());
          require(m && !m->failed_writers && !m->protecting,"mixed writer health");
          peak_lag=std::max(peak_lag,m->backlog);
          const auto observation=log->monitor();
          require(observation && !observation->fault,"owner archive exposure");
          peak_native_gap=std::max(peak_native_gap,observation->outstanding());
          const auto& q=observation->exposure.queued;
          queue_peak.observe(index,q ? q->last-q->first+1 : 0,
                             observation->cut.attempted,observation->exposure.confirmed);
          if (joint) {
            // Stall during actual trading, never while writing the initial bindings.
            if (index==128) archive.armed=true;
            if (slow_cut && !after_drain && observation->exposure.confirmed>=slow_cut)
              after_drain=index;
          }
          require(!log->failed() && !group->evidence_lost(),"native writer health");
          peak_active=std::max(peak_active,m->state.active);
        }
        bool reporting=false;
        try {
          runtime::HotPathIoScopeV1 hot;
          auto q=feed.tick(index);
          q.venue=current.partitions[k].scope.venue_id;
          q.trading_day=routes[k].binding.day(); q.trading_day.yyyymmdd=std::uint32_t(scene.trading_day(term));
          auto& m=samples[index];
          pending[i%window]=std::visit([&](auto& lane){return send<trace>(lane,q,term,m,probes);},w.lanes[k]);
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
          diagnose(reporting,reporting ? completed : i);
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
        diagnose(true,completed);
        throw;
      }
      switching=elapsed_ns();
      placement.leave();
      const auto state=group->owner().status(0);
      require(state && !state->denials && state->available_slots+state->active==scene.capacity(),"mixed capacity");
      // The feed is paced by full, independently of latency enforcement.
      if (term==segments) continue;
      if (const auto* failure=barrier_failure(full,ready)) {
        const auto observation=log->monitor();
        std::cerr<<"segment_barrier term="<<term<<" retained="<<group->retained()
                 <<" limit="<<live_slots<<" confirmed="<<confirmed
                 <<" ready_started="<<ready.valid()<<" waiting="<<bool(waiting)
                 <<" settlement="<<settlement.valid()<<" settlement_done="<<done(settlement)
                 <<" cleanup="<<cleanup.valid()<<" cleanup_done="<<done(cleanup)
                 <<" publishing="<<bool(publishing);
        if (observation) std::cerr<<" native_pending="<<observation->outstanding()
                                  <<" native_fault="<<observation->fault;
        std::cerr<<std::endl;
        throw std::runtime_error(failure);
      }
      // Only zero-interval fixtures may wait for a free slot or preparation.
      while (!ready.valid()) {
        service();
        if (!ready.valid()) std::this_thread::sleep_for(100us);
      }
      {
        auto [prepared,standby]=ready.get();
        // A zero-interval fixture schedules a whole burst at once. Between
        // bursts, budget reserve + submit, reports, bindings and all possible
        // retirements. No live order waits here. All paced runs skip this,
        // including --application-capacity --functional-only.
        if (joint && !full) {
          const U rows=(2+report_rows)*scene.count()+route_count+live_slots*(route_count+1);
          require(!runtime::HotPathIoScopeV1::active() && rows<=journal_capacity-inflight_rows,
                  "invalid joint fixture preflight");
          const auto deadline=Clock::now()+60s;
          for (bool first_probe=true;;first_probe=false) {
            require(log->writable() && !group->evidence_lost() && Clock::now()<deadline,
                    "joint fixture native credit unavailable");
            if (log->can_checkpoint(rows)) break;
            if (first_probe) ++fixture_deferrals;
            std::this_thread::sleep_for(100us);
          }
        }
        require(prepared && group->arm(*prepared) && group->advance(scene.start(term+1)),
                "mixed switch");
        require(!waiting,"bounded settlement queue");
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
      const auto tail=copy_cut(final,path/"tail");
      auto replay=final.verify(path/"tail",tail.seal,tail.cut.tip,resources.readers());
      require(replay && replay->complete() && !replay->difference() && tail.cut.confirmed(final.progress()),
              "final recovery");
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
    if (joint) require(archive.stalls==1 && peak_active>=1024 && peak_native_gap,
                       "combined pressure coverage");
    const auto file=path/"checkpoint",tail=path/"sealed-tail";
    const auto started=elapsed_ns();
    const auto image=snapshots.finalize(*raw.seal,file,tail);
    require(bool(image),"mixed checkpoint");
    const auto checkpoint_at=image->ordinal;
    const auto resume=elapsed_ns();
    auto restored=Check::recover(tail,manifest(),*raw.seal,limits,file,&*image);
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
             <<" native_peak_queued="<<queue_peak.queued
             <<" native_replay=matched"<<std::endl;
    if (joint && !full) std::cout<<"joint_fixture_deferrals="<<fixture_deferrals<<'\n';
    std::cout<<"mixed_peak_switch_ns="<<peak_switch<<" mixed_peak_service_ns="<<peak_wait
             <<" mixed_peak_backlog="<<peak_lag<<" mixed_active_sampled="<<peak_active
             <<" peak_rss_bytes="<<peak_rss()<<std::endl;
    std::cout<<"mixed_protocols="<<protocols<<" orders="<<samples.size()<<" slots="<<scene.capacity()
             <<" segments="<<segments<<" confirmed="<<confirmed<<" retained="<<group->retained()
             <<" partial="<<partial<<" duplicates="<<duplicates<<" amended="<<amended
             <<" cancelled_late="<<cancelled<<" rejected="<<rejected<<" reversed="<<reversed
             <<" frozen=8 replay=matched"<<std::endl;
    // Freeze the ordinary workload report before exercising a separate
    // post-recovery permit. No follow-on traffic enters latency statistics.
    const bool passed=!full || feed.validate(enforce,scene,true);
    native_timeline(samples,archive,queue_peak);
    for (U k=0;k<route_count;++k)
      if (routes[k].binding.vendor==api::Vendor::Fix)
        mixed_tail(samples,k,scene.count(),warm,probes);
    const auto custody=resources.retain(lease,path/"native",raw.seal->file);
    require(bool(custody),"retain full native archive");
    std::cout<<"retained_native_bytes="<<raw.seal->file.file_size<<std::endl;
    if (!full || joint) {
      // The independently replayed full index coexists with the restored
      // index. Charge this second copy against the shared cold-reader pool.
      auto credit=resources.readers().reserve(limits.index_entries*budget.index_entry_bytes);
      require(bool(credit),"full replay reader credit");
      auto baseline=Check::recover(path/"native",manifest(),*raw.seal,limits);
      require(baseline.complete && baseline.transitions==raw.seal->cut.attempted &&
              baseline.state==restored.state,"mixed snapshot equivalence");
      if (joint) {
        require(!full || (slow_cut && after_drain && after_drain<samples.size()),
                "slow archive did not catch up before end of trading");
        std::cout<<"slow_writer_cut="<<slow_cut<<" progress_after_drain="
                 <<(after_drain?samples.size()-after_drain:0)<<'\n';
        std::cout<<"joint_recovery_orders="<<samples.size()<<" full_state=matched"<<std::endl;
        JointContinuation::run(path,current,scene,routes,*group,*joint_log,manifest(),w,rejected_ticket,
                               std::move(restored.state),std::move(baseline.state));
      }
    }
    return passed;
  }
};
