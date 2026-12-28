// Test-only handoff between two independent native archives. Only the
// owner can rotate the sink, after the first log was completely sealed.
// All rows still pass through the bounded asynchronous journal.
class JointEvidence final:public api::ICounterEvidenceV1 {
  using Journal=api::CounterJournalV1;
  std::shared_ptr<Journal> current_;
public:
  explicit JointEvidence(std::shared_ptr<Journal> log):current_(std::move(log)) {}
  void rotate(std::shared_ptr<Journal> next) {
    const auto end=current_->monitor();
    require(!current_->writable() && end && !end->fault && !end->outstanding() &&
            end->cut.attempted==end->exposure.verified && next && next->writable() &&
            !next->cut().attempted,"joint archive boundary");
    current_=std::move(next);
  }
  bool failed() const noexcept override { return current_->failed(); }
  bool writable() const noexcept override { return current_->writable(); }
  bool can_admit() const noexcept override { return current_->can_admit(); }
  bool can_checkpoint(U n) const noexcept override { return current_->can_checkpoint(n); }
  void warm_next() const noexcept override { current_->warm_next(); }
  bool append(const api::CounterEventV1& event,const api::CounterViewV1& view,U now) noexcept override {
    return current_->append(event,view,now);
  }
};

// The live owner must have a new permit, new connections and a new
// generation. Neither audit projection can send or issue a permit.
struct JointContinuation {
  using Model=api::CounterReplayV1;
  static constexpr U rounds=64,active_routes=3,rows=4096;
  static constexpr U orders=rounds*active_routes;
  static constexpr U connection=101;

  static void verify(const Path& file,runtime::ReplayManifestV1 manifest,
                     const runtime::ReplaySealV1& seal,Model& image,Model& full) {
    runtime::ArchiveDiagnosticV1 diagnostic{};
    U now=0,submitted=0,filled=0;
    runtime::BusinessClockV1 clock{&now,[](const void* p) noexcept {return *static_cast<const U*>(p);}};
    const auto prior_orders=image.state().orders.size();
    const auto prior_fills=image.state().fills.size();
    const auto prior_segment=image.state().segment;
    const bool matched=runtime::scan_ordinal_archive_v1<api::CounterEventV1,api::CounterViewV1>(
        file,manifest,seal,api::CounterCodecV1{},rows,[&](const auto& r) {
      const auto& e=r.event;
      const auto& input=r.input;
      if (input.segment!=manifest.scope.generation || input.segment<=prior_segment ||
          e.producer_id!=manifest.scope.generation || e.correlation_id!=input.order ||
          e.causation_id!=U(input.action) || r.source_ns!=r.owner_ns) return false;
      if (input.action==api::CounterActionV1::Submit) {
        if (input.route>=active_routes || input.connection!=connection+input.route) return false;
        ++submitted;
      }
      if (input.action==api::CounterActionV1::Fill) ++filled;
      now=r.owner_ns;
      return image.apply(e,input,clock) && image.compare(r.expected).empty() &&
             full.apply(e,input,clock) && full.compare(r.expected).empty();
    },diagnostic);
    require(matched && image.state()==full.state() && image.state().notices_matched() &&
            submitted==orders && filled==orders && image.state().orders.size()==prior_orders+orders &&
            image.state().fills.size()==prior_fills+orders,"continued full and incremental replay");
  }

  static void run(const Path& path,const Config& current,const Scenario& scene,
                  const std::array<Routes::Route,route_count>& routes,Routes& group,
                  JointEvidence& evidence,runtime::ReplayManifestV1 manifest,
                  Workload& previous,api::Ticket rejected,Model::State image,Model::State baseline) {
    const U term=scene.segments+1,start=scene.start(term);
    const auto next=S::successor(current,scene.trading_day(term)).value();
    require(next.group.generation>current.group.generation,"fresh continuation generation");
    manifest.scope=next.group;
    const auto file=path/"next-native";
    auto journal=std::make_shared<api::CounterJournalV1>(manifest,rows,file);
    // Keep the old unresolved holdings. The close-only routes have no
    // remaining inventory and must not be changed to opening permission.
    std::array<api::Offset,route_count> offsets;
    for (U k=0;k<route_count;++k)
      offsets[k]=routes[k].offset==api::Offset::CloseToday ? api::Offset::CloseYesterday : routes[k].offset;
    auto plan=group.prepare(next,{next.group,scene.trading_day(term),term,start},
                            path/"next-trading",offsets);
    require(plan && group.arm(*plan),"continued segment permit");
    evidence.rotate(journal);
    require(group.advance(start) && !group.evidence_lost(),"continuation handoff");
    auto& old=std::get<Channel<api::IbkrFixture>>(previous.lanes.front());
    const auto boundary=journal->cut().attempted;
    require(rejected.segment==current.group.generation &&
            old.fixture.submit(*old.gateway,rejected,scene.segments*scene.rounds,start)==B::Refused &&
            journal->cut().attempted==boundary,"no old submission authority");
    Workload ports(false,false);
    std::array<Routes::Lease,active_routes> pins;
    for (U k=0;k<active_routes;++k) {
      auto b=routes[k].binding;
      b.scope=next.partitions[k].scope;
      require(offsets[k]==api::Offset::Open && b.scope.venue_session_id!=
              current.partitions[k].scope.venue_session_id,"fresh session");
      std::visit([&](auto& lane){
        using F=typename std::decay_t<decltype(lane)>::Fixture;
        lane.connection=connection+k;
        lane.gateway=group.borrow<typename F::Protocol>(pins[k],k);
        require(lane.gateway && lane.fixture.start(*lane.gateway,b,next.group.generation,
                lane.connection,701+k*7*scene.rounds),"continuation login");
      },ports.lanes[k]);
    }
    U duplicates=0;
    for (U i=0;i<orders;++i) {
      const U k=i%active_routes,seq=1+i/active_routes,t=start+10*i;
      const U id=scene.segments*scene.rounds+seq;
      std::visit([&](auto& lane){
        runtime::HotPathIoScopeV1 hot;
        auto& f=lane.fixture;
        auto& g=*lane.gateway;
        api::Ticket ticket{};
        require(f.depth(g,{lane.connection,seq,t+1,t+2},t+3,t+3,ticket)==B::Reserved &&
                ticket.segment==next.group.generation && f.submit(g,ticket,id,t+4)==B::Submitted &&
                f.received(g,id),"continuation command");
        const auto tip=journal->cut().attempted;
        require(f.submit(g,ticket,id,t+4)==B::Replay && journal->cut().attempted==tip,
                "no duplicate submission");
        require(f.accept(g,id,t+5)==api::Outcome::Applied &&
                f.fill(g,id,id,lots,t+6,lots)==api::Outcome::Applied,"continuation order");
        if constexpr (std::decay_t<decltype(f)>::vendor!=api::Vendor::Fix) {
          require(f.fill(g,id,id,lots,t+7,lots)==api::Outcome::Duplicate,"continuation duplicate");
          ++duplicates;
        }
      },ports.lanes[k]);
    }
    const auto seal=journal->finish().seal;
    const auto tip=journal->monitor();
    require(seal && tip && !tip->fault && !tip->outstanding() && !group.evidence_lost() &&
            seal->cut.attempted==tip->exposure.verified,"continuation seal");
    Model from_image(manifest,std::move(image)),from_full(manifest,std::move(baseline));
    verify(file,manifest,*seal,from_image,from_full);
    for (U k=0;k<route_count;++k) {
      const auto& s=next.partitions[k].scope;
      const auto& balance=from_image.state().accounts.at(s.account_id);
      const auto held=k ? 0U : 8U;
      const auto expected=lots*(scene.rounds+(k<active_routes?rounds:0))-held;
      const auto cash=group.owner().exposure(s.account_id);
      require(cash && cash->held==held && cash->filled==expected &&
              balance.filled==expected && balance.admitted==expected+held &&
              balance.margin*held==cash->frozen_margin && balance.fee*held==cash->frozen_fees &&
              balance.base==cash->available+balance.admitted*(balance.margin+balance.fee),
              "continuation retained frozen lots and cash");
    }
    std::cout<<"post_recovery_orders="<<orders<<" fresh_routes="<<active_routes
             <<" held_lots=8 duplicate_fills="<<duplicates<<" state=matched"<<std::endl;
  }
};
