// Included by the five-protocol load driver. The second receiver consumes
// independent fixture plans only after the native peer validates the wire.
struct MixedLoad {
  using Kind=MemoryRouteKindV1;
  using Ticket=std::unique_ptr<Routes::Retirement>;
  static constexpr U segments=10;
  Scenario scene;
  Config first;
  std::array<Routes::Route,route_count> routes;
  std::vector<R::Funding> funds;
  std::vector<Sample> samples;
  U confirmed{},partial{},duplicates{},amended{},cancelled{},reversed{},rejected{};
  explicit MixedLoad(bool full)
      :scene{route_count,1,1,full?20000/route_count:16,segments,3,250,20241128,20241129,
             depth,0,full?500000ULL:0,8192,0},first(layout(scene)),
       funds(balances(first,scene)),samples(scene.count()*segments) {
    Workload w(false,false);
    first.prefault_rows=5*scene.count();
    for (U i=0;i<route_count;++i) {
      auto& route=routes[i];
      route=w.routes[i];
      route.fill_budget=scene.rounds*lots;
      const auto& b=route.binding;
      auto& p=first.partitions[i];
      p=api::route_partition(b,i,scene.rounds);
      p.limit=lots*depth;
      funds[i].currency=b.reference.currency;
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
  Ticket settle(S::Source source,Ticket ticket,Config c,Peers peers,const Path& dir) const {
    require(std::filesystem::create_directory(dir),"settlement directory");
    const auto tip=source.progress().published;
    const auto deadline=Clock::now()+60s;
    while (source.progress().local.confirmed<tip) {
      require(Clock::now()<deadline,"writer timeout");
      std::this_thread::sleep_for(1ms);
    }
    auto copy=source.copy(dir/"copy"),origin=source.copy(dir/"origin");
    require(copy && origin && origin->cut.attempted==tip,"independent seal");
    R::BudgetPool pool(scene.memory());
    auto replay=source.verify(dir/"copy",*copy,tip,pool);
    require(bool(replay),"verify asynchronous archive");
    replay->advance(UINT64_MAX);
    require(replay->complete() && !replay->difference(),"segment replay");
    std::vector<R::AccountCut> accounts;
    std::vector<R::PositionCut> positions;
    std::vector<R::OrderCut> orders;
    std::vector<End::History> evidence;
    std::vector<End*> ends;
    std::vector<RollingAccountsV1::Mark> marks;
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
      accounts.push_back({f,{tip,n,0,capital-2*n,capital-102*n,100*n,0,2*n,0},p.limit});
      positions.push_back({s.account_id,s.venue_id,s.instrument_id,std::int64_t(n)});
      orders.insert(orders.end(),peer.orders.begin(),peer.orders.end());
      marks.push_back({p.reference.instrument,99});
    }
    R::Reconciliation proof{*origin,c.group.generation,c.partitions.front().scope.trading_day,
                            accounts,positions,orders,evidence};
    const U budget=scene.count()*4096;
    auto item=D::prepare_current(*replay,18,dir/"copy",proof,ends,[&] {
      return source.progress().published==tip ? origin : std::nullopt;
    },pool,budget);
    require(bool(item),"independent settlement comparison");
    Sink sink(dir,budget);
    (void)item->submit_once(sink,dir);
    require(item->resolve(sink)==D::Status::Confirmed && ticket->prepare(*item,marks),
            "confirmed settlement preparation");
    return ticket;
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
        require(g.amend(change,t+4)==api::AmendResult::Requested &&
                Peer::received(g,change,id,segments*scene.rounds) &&
                Peer::accept(g,change,id,lane.connection,t+5) &&
                Peer::fill(g,change,id,lane.connection,t+6),"mixed price change");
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

  bool run(const Path& path,bool full,bool enforce) {
    Placement placement(full);
    auto group=Routes::start(first,{first.group,scene.day,1,scene.start(1)},
        {3,scene.memory(),18,samples.size()},funds,path/"1",routes,3);
    require(bool(group),"mixed start");
    Workload w(false,false);
    QuoteFeed feed(scene,first,1,segments);
    Config current=first;
    std::future<Ticket> settlement;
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
    // At most one snapshot is computed against a given opening book.
    // A second closed segment may wait while its successor keeps trading.
    auto service_cuts=[&] {
      if (done(cleanup)) cleanup.get();
      if (!cleanup.valid() && done(settlement)) {
        auto ticket=settlement.get();
        require(!group->publish_retirement(*ticket),"leased generation reclaimed");
        previous={};
        require(group->publish_retirement(*ticket) && !group->publish_retirement(*ticket),
                "exactly one retirement");
        ++confirmed;
        cleanup=std::async(std::launch::async,[old=std::move(ticket)]() mutable {old.reset();});
      }
      if (!waiting || settlement.valid()) return;
      const auto generation=waiting->config.group.generation;
      auto ticket=group->capture_retirement(generation);
      require(ticket && !group->publish_retirement(*ticket),"unconfirmed retirement");
      previous=std::move(waiting->pin);
      settlement=std::async(std::launch::async,[&,cut=std::move(*waiting),
          source=group->owner().source(generation).value(),ticket=std::move(ticket)]() mutable {
        const auto dir=path/("cut"+std::to_string(cut.term));
        auto result=settle(source,std::move(ticket),cut.config,std::move(cut.peers),dir);
        std::filesystem::remove_all(dir/"copy");
        std::filesystem::remove_all(dir/"origin");
        return result;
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
        service_cuts();
        if (!ready.valid() && term<segments && group->retained()<3 && !cleanup.valid())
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
        feed.publish(full?scene.interval_us:0);
      }
      placement.enter();
      if (switching) peak_switch=std::max(peak_switch,elapsed_ns()-switching);
      // Two live orders on each route before the first response. Only
      // issue timestamps belong to the original command on the mirror.
      constexpr U window=2*route_count;
      std::array<api::Ticket,window> pending{};
      U completed=0,now=0;
      auto complete=[&] {
        const U k=completed%route_count;
        const auto& original=feed.tick((term-1)*scene.count()+completed);
        std::visit([&](auto& lane){
          report(lane,original,term,k,pending[completed%window],now,(*peers)[k],current.partitions[k]);
        },w.lanes[k]);
        ++completed;
      };
      for (U i=0;i<scene.count();++i) {
        const U index=(term-1)*scene.count()+i,k=i%route_count;
        if (!feed.arrived(index)) {
          group->warm_next(k);
          while (!feed.arrived(index)) relax_cpu();
        }
        if (!(i%128)) {
          if (done(settlement) || done(cleanup)) {
            const auto begin=elapsed_ns();
            placement.leave();
            service();
            placement.enter();
            peak_wait=std::max(peak_wait,elapsed_ns()-begin);
          }
          const auto m=group->owner().monitor(0,scene.count());
          require(m && !m->failed_writers && !m->protecting,"mixed writer health");
          peak_lag=std::max(peak_lag,m->backlog);
          peak_active=std::max(peak_active,m->state.active);
        }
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
        if (i+1>=window) complete();
      }
      while (completed<scene.count()) {
        runtime::HotPathIoScopeV1 hot;
        now+=10;
        complete();
      }
      switching=elapsed_ns();
      placement.leave();
      const auto state=group->owner().status(0);
      require(state && !state->denials && state->available_slots+state->active==scene.capacity(),"mixed capacity");
      // Untimed fixtures may run without a producer interval. The timed
      // driver never waits for storage: exhaustion fails the run.
      while (!ready.valid() && term<segments) {
        require(!enforce,"segment credits exhausted");
        service();
        if (!ready.valid()) std::this_thread::sleep_for(100us);
      }
      if (term<segments) {
        require(!enforce || ready.wait_for(0s)==std::future_status::ready,"successor missed barrier");
        auto [prepared,standby]=ready.get();
        require(prepared && group->arm(*prepared) && group->advance(scene.start(term+1)),
                "mixed switch");
        require(!waiting,"bounded settlement queue");
        waiting.emplace(Cut{current,term,std::move(*peers),leases.front()});
        leases={};
        peers.emplace(std::move(standby));
        current=next;
      }
    }
    while (waiting || settlement.valid() || cleanup.valid()) {
      service_cuts();
      std::this_thread::sleep_for(100us);
    }
    const auto& owner=group->owner();
    for (U k=0;k<route_count;++k) {
      const auto& s=current.partitions[k].scope;
      const U held=k ? 0 : 8;
      const U total=scene.rounds*lots*segments;
      const auto cash=owner.exposure(s.account_id);
      const auto& ledger=owner.settled().accounts().at(s.account_id);
      const auto carried=total-scene.rounds*lots;
      require(ledger.commission==std::int64_t(2*carried) &&
              ledger.used_margin==std::int64_t(100*carried) &&
              ledger.available==std::int64_t(capital-102*carried),"settled capital");
      require(cash && cash->held==held && cash->filled==scene.rounds*lots-held &&
              cash->available==capital-102*total && cash->frozen_margin==100*held &&
              cash->frozen_fees==2*held && cash->commission==2*(scene.rounds*lots-held) &&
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
      const auto tip=final.progress().published;
      const auto deadline=Clock::now()+60s;
      while (final.progress().local.confirmed<tip) {
        require(Clock::now()<deadline,"final drain");
        std::this_thread::sleep_for(1ms);
      }
      auto copy=final.copy(path/"tail");
      R::BudgetPool pool(scene.memory());
      require(bool(copy),"final archive");
      auto replay=final.verify(path/"tail",*copy,tip,pool);
      require(bool(replay),"final verify");
      replay->advance(UINT64_MAX);
      require(replay->complete() && !replay->difference(),"final recovery");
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
    std::cout<<"mixed_peak_switch_ns="<<peak_switch<<" mixed_peak_service_ns="<<peak_wait
             <<" mixed_peak_backlog="<<peak_lag<<" mixed_active_sampled="<<peak_active
             <<" peak_rss_bytes="<<peak_rss()<<std::endl;
    std::cout<<"mixed_protocols="<<protocols<<" orders="<<samples.size()<<" slots="<<scene.capacity()
             <<" segments="<<segments<<" confirmed="<<confirmed<<" retained="<<group->retained()
             <<" partial="<<partial<<" duplicates="<<duplicates<<" amended="<<amended
             <<" cancelled_late="<<cancelled<<" rejected="<<rejected<<" reversed="<<reversed
             <<" frozen=8 replay=matched"<<std::endl;
    return !full || feed.validate(enforce,scene);
  }
};
