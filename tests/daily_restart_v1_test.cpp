#include "daily_restart_fixture_v1.hpp"
#include "amend_history_v1.hpp"

namespace {
struct Lookup final:D::Consumer {
  explicit Lookup(const Path& dir):sink(dir) {}
  Sink sink;
  U submissions{},queries{};
  bool missing{},conflict{};
  D::Attempt submit(const D::Receipt&,const D::Receipt*) override {
    ++submissions;
    return D::Attempt::Rejected;
  }
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    ++queries;
    if (missing) return {};
    auto receipt=sink.lookup(key);
    if (conflict && receipt) receipt->committed.push_back(7);
    return receipt;
  }
};

// An accepted order with no terminal report is independently reconcilable.
// Matching every row does not authorize a resend or release its hold.
void unresolved(const Path& dir,bool partial=false) {
  require(std::filesystem::create_directory(dir),"unresolved directory");
  auto config=initial();
  auto& p=config.partitions.front();
  p.strategy.threshold_ticks=99;
  p.order_capacity=p.strategy.max_sequence=2;
  if (partial) p.strategy.lots=p.limit=2;
  Segment pending(config,1,first,dir);
  auto session=S::start_daily(config,pending.permit,limits,pending.account.terms,first,
                              pending.dir/"primary");
  require(bool(session),"pending session");
  pending.submit(*session,pending.channel,1,1,100);
  if (partial) {
    pending.fill(*session,105);
    Fact cancel{};
    require(session->cancel(pending.order,950,106,cancel)==B::CancelRequested &&
            pending.venue.try_command(pending.channel,1,p.scope,cancel,{},106)==CounterDispatchV1::Applied,
            "partial cancel pending");
  }
  pending.snapshot(*session);
  session.reset();
  pending.account.cash={pending.origin.cut.attempted,0,1,opening,opening-102,0,100,0,2};
  pending.account.available_lots=p.limit-1;
  pending.position.lots=0;
  pending.closed.balance={0,0,1,0,0,0,true,false,false,false,false,0};
  if (partial) {
    pending.account.cash={pending.origin.cut.attempted,1,1,opening-2,opening-204,100,100,2,2};
    pending.position.lots=1;
    pending.closed.balance={0,1,1,99,950,1,true,false,false,false,false,0};
  }
  auto archive=pending.archive();
  archive.fresh=dir/"new";
  R::BudgetPool pool(1<<26);
  S::DailyCash cash{10,{1,0,0,0,100,2,opening-102}};
  if (partial) cash.risk={1,1,2,100,100,2,opening-204};
  const S::DailyRestart plan{{config.group,day,2,200},limits,config.group,65536,{},{},0,
                              {&cash,1},{&pending.position,1},{}};
  std::vector<Venue::Channel> channels;
  require(!SupervisorV1::recover_daily({&archive,1},plan,pool,[](auto,const auto&){return true;},
                                      channels) && channels.empty(),"working order stays frozen");
  const auto h=pending.venue.history().value();
  archive.proof.receivers={&h,1};
  const auto replay=R::open(config,archive.local,archive.seal,&pool);
  require(bool(replay),"unresolved archive");
  replay->advance(UINT64_MAX);
  require(replay->reconcile(archive.proof).complete && h.cut.reserved==1 &&
          h.cut.orders==1 && h.cut.facts==(partial?3U:1U) && !std::filesystem::exists(archive.fresh),
          "verified hold survives with no new dispatch, recovery output or blind resend");
  auto approved=plan;
  S::Handle working=pending.order;
  S::WorkingOrder query{working,1,partial?950U:0U,S::QueryTerms::Original};
  approved.working={&query,1};
  ++query.handle.order;
  require(!SupervisorV1::recover_daily({&archive,1},approved,pool,[](auto,const auto&){return true;},
                                      channels),"wrong working order");
  --query.handle.order;
  for (auto terms:{S::QueryTerms::PendingAmend,S::QueryTerms::Changed,S::QueryTerms::Unknown}) {
    query.terms=terms;
    require(!SupervisorV1::recover_daily({&archive,1},approved,pool,[](auto,const auto&){return true;},
        channels) && channels.empty() && !std::filesystem::exists(archive.fresh),"unverified amendment");
  }
  query.terms=S::QueryTerms::Original;
  // The final approval can outlive the last tip lookup. Even a byte-identical
  // replacement must leave the working order fenced until a fresh attempt.
  {
    auto swapped=archive;
    swapped.fresh=dir/"rejected-writer";
    const auto original=pending.dir/"origin",saved=pending.dir/"saved";
    swapped.latest=[&]() -> std::optional<runtime::ReplaySealV1> {
      if (runtime::verified_file_cut_v1(original)!=pending.origin.file) return {};
      return pending.origin;
    };
    U approvals=0;
    auto owner=SupervisorV1::recover_daily({&swapped,1},approved,pool,[&](auto,const auto&) {
      if (++approvals==3) {
        std::filesystem::rename(original,saved);
        std::filesystem::copy_file(saved,original);
      }
      return true;
    },channels);
    require(!owner && approvals==3 && !swapped.latest() && channels.empty() &&
            pending.venue.cut()==h.cut,"origin replaced during final approval");
    std::filesystem::rename(saved,original);
  }
  auto resumed=SupervisorV1::recover_daily({&archive,1},approved,pool,[](auto,const auto&){return true;},
                                          channels);
  require(resumed && channels.size()==1 && resumed->exposure(10)==cash.risk,"restore held order");
  Fact duplicate{};
  require(resumed->submit(working,202,duplicate)==B::Replay,"never resubmit");
  if (partial) {
    require(resumed->cancel(working,950,203,duplicate)==B::Replay && duplicate==Fact{},
            "outstanding cancel not resent");
    const Fact fill{0,MemoryRouteKindV1::Fill,pending.command.plan,1,3,703,503,0,1,99};
    require(pending.venue.try_report(p.scope,fill)==CounterDispatchV1::Applied &&
            resumed->report(working,p.scope,fill,205)==B::Reported &&
            resumed->report(working,p.scope,fill,206)==B::Replay &&
            resumed->exposure(10)==S::Exposure{0,2,4,200,0,0,opening-204},"late partial fill");
    return;
  }
  pending.fill(*resumed,205);
  require(resumed->exposure(10)->held==0 && resumed->exposure(10)->filled==1 &&
          resumed->position(10,7,99)==1,"late report releases only matching hold");
}

// A price-only change can end with no open lots. That does not turn the
// archived reply into independent evidence of the effective native terms.
void completed_change(const Path& dir,bool changed) {
  require(std::filesystem::create_directory(dir),"completed change directory");
  auto c=initial();
  c.amendment_capacity=1;
  auto& p=c.partitions.front();
  p.strategy.threshold_ticks=99;
  p.strategy.max_sequence=p.order_capacity=2;
  Segment s(c,1,first,dir);
  auto owner=S::start_daily(c,s.permit,limits,s.account.terms,first,s.dir/"primary");
  require(bool(owner),"price change owner");
  s.submit(*owner,s.channel,1,1,100);
  const auto report=[&](const Fact& f,U now) {
    require(s.venue.try_report(p.scope,f)==CounterDispatchV1::Applied &&
            owner->report(s.order,p.scope,f,now)==B::Reported,"price change report");
  };
  report({0,MemoryRouteKindV1::Accepted,s.command.plan,1,2,702},105);
  const S::DailyAmendment reply{s.order,{940,1,1,98},0,S::AmendOutcome::Accepted};
  if (changed)
    require(owner->request_amend(s.order,p.scope,reply.request,0,106)==B::AmendRequested &&
            owner->resolve_amend(s.order,p.scope,reply.request,0,reply.outcome,107)==B::AmendAccepted,
            "accepted price change");
  report({0,MemoryRouteKindV1::Fill,s.command.plan,1,3,703,501,0,1,98},108);
  s.snapshot(*owner);
  owner.reset();
  s.closed.balance.accepted=true;
  s.closed.balance.notional_ticks=98;
  auto archive=s.archive();
  R::BudgetPool pool(1<<26);
  std::vector<Venue::Channel> channels;
  S::Restart plain{{c.group,day,2,200},limits,c.group,dir/"plain",65536};
  auto result=SupervisorV1::recover(c,archive.local,archive.seal,archive.proof,archive.receivers,
                                    archive.prior,archive.latest,pool,plain,channels);
  if (!changed) {
    require(result && channels.size()==1,"unused amendment capacity permits ordinary restart");
    return;
  }
  require(!result && channels.empty() && s.venue.cut(),
          "ordinary restart lacks independent amendment evidence");
  require(!std::filesystem::exists(plain.fresh),"unverified change launched an ordinary writer");
  S::DailyCash cash{10,{0,1,2,100,0,0,opening-102}};
  S::DailyRestart daily{plain.grant,limits,c.group,65536,{},{},0,{&cash,1},{&s.position,1}};
  archive.fresh=dir/"daily";
  auto resume=[&] {
    return SupervisorV1::recover_daily({&archive,1},daily,pool,[](auto,const auto&){return true;},channels);
  };
  require(!resume() && channels.empty() && s.venue.cut() && !std::filesystem::exists(archive.fresh),
          "completed order still needs the amendment reply");
  // Replaying a settled projection after a full fill requires the same
  // independent answers as restoring an unretired segment.
  auto confirmed=s.receipt(pool,false);
  Lookup reader(s.dir);
  S::DailyReceipt historical{confirmed.get(),&reader};
  const auto* projection=confirmed->projection();
  require(!historical.matches(projection),"missing historical reply");
  auto other=reply;
  historical.amendments={&other,1};
  other.outcome=S::AmendOutcome::Rejected;
  require(!historical.matches(projection),"conflicting historical reply");
  other=reply;
  ++other.request.revision;
  require(!historical.matches(projection),"changed historical version");
  historical.amendments={&reply,1};
  require(historical.matches(projection),"complete historical reply");
  archive.amendments={&reply,1};
  auto restored=resume();
  require(restored && channels.size()==1 && restored->exposure(10)==cash.risk,
          "independently verified amendment permits continuation");
  s.submit(*restored,channels.front(),2,2,210);
}

enum class ChangeCut { Pending,PendingCancel,Overfill,ReducedFull };

void change_cut(const Path& dir,ChangeCut cut) {
  require(std::filesystem::create_directory(dir),"amend directory");
  auto c=initial();
  c.amendment_capacity=1;
  auto& p=c.partitions[0];
  p.strategy.threshold_ticks=99;
  p.strategy.lots=p.limit=3;
  Segment s(c,1,first,dir);
  auto owner=S::start_daily(c,s.permit,limits,s.account.terms,first,s.dir/"primary");
  require(bool(owner),"amendment owner");
  s.submit(*owner,s.channel,1,1,100);
  const auto& plan=s.command.plan;
  const Fact ack{0,MemoryRouteKindV1::Accepted,plan,1,2,702};
  auto report=[&](const Fact& f,U now) {
    require(s.venue.try_report(p.scope,f)==CounterDispatchV1::Applied &&
            owner->report(s.order,p.scope,f,now)==B::Reported,"amend report");
  };
  report(ack,105);
  const S::DailyAmendment answer{s.order,{940,1,2,98},0,S::AmendOutcome::Accepted};
  const bool pending=cut==ChangeCut::Pending,cancelling=cut==ChangeCut::PendingCancel;
  require(owner->request_amend(s.order,p.scope,{940,1,4,98},0,106)==B::Refused &&
          owner->request_amend(s.order,p.scope,{940,1,2,100},0,107)==B::Refused &&
          owner->request_amend(s.order,p.scope,answer.request,0,108)==B::AmendRequested,
          "approval envelope and one request");
  if (!pending) {
    require(owner->resolve_amend(s.order,p.scope,answer.request,0,answer.outcome,109)==B::AmendAccepted &&
            owner->request_amend(s.order,p.scope,{941,2,2,97},0,110)==B::Refused,
            "request budget cannot consume future reports");
  }
  report({0,MemoryRouteKindV1::Fill,plan,1,3,703,501,0,1,98},111);
  Fact command{};
  if (cancelling) {
    require(owner->cancel(s.order,950,112,command)==B::CancelRequested &&
            s.venue.try_command(s.channel,1,p.scope,command,{},112)==CounterDispatchV1::Applied,
            "pending cancel");
  }
  s.snapshot(*owner);
  owner.reset();
  s.account.cash={s.origin.cut.attempted,1,2,opening-2,opening-306,100,200,2,4};
  s.account.available_lots=1;
  s.closed.balance={0,1,2,98,cancelling?950U:0U,1,true,true,false,false,false,0};
  auto a=s.archive();
  if (!pending) a.amendments={&answer,1};
  a.fresh=dir/"resumed";
  S::DailyCash cash{10,{2,1,2,100,200,4,opening-306}};
  S::DailyRestart restart{{c.group,day,2,200},limits,c.group,65536,{},{},0,
                           {&cash,1},{&s.position,1}};
  S::WorkingOrder query{s.order,1,cancelling?950U:0U,S::QueryTerms::Changed,2,940,2,98};
  if (pending) query={s.order,2,0,S::QueryTerms::Original};
  restart.working={&query,1};
  R::BudgetPool pool(1<<26);
  std::vector<Venue::Channel> channels;
  auto restored=SupervisorV1::recover_daily({&a,1},restart,pool,
      [](auto,const auto&){return true;},channels);
  if (pending || cancelling) {
    require(!restored && channels.empty() && s.venue.cut()->reserved==2 &&
            !std::filesystem::exists(a.fresh),"unresolved change or cancel cannot reopen");
    return;
  }
  require(restored && channels.size()==1 && restored->exposure(10)==cash.risk,"restore reduction");
  const bool excess=cut==ChangeCut::Overfill;
  const Fact fill{0,MemoryRouteKindV1::Fill,plan,1,4,704,502,0,excess?2U:1U,98};
  if (excess) {
    require(restored->report(s.order,p.scope,fill,205)==B::Isolated &&
            restored->exposure(10)==cash.risk,"effective quantity enforced after restart");
  } else {
    require(s.venue.try_report(p.scope,fill)==CounterDispatchV1::Applied &&
            restored->report(s.order,p.scope,fill,205)==B::Reported &&
            restored->cancel(s.order,950,206,command)==B::Refused &&
            restored->exposure(10)==S::Exposure{1,2,4,200,100,2,opening-306},
            "reduced order completed without releasing the original residual");
    const Edit reverse{901,1,7,91,43,1,1001,704,{1,7,31,502},0,1,
                       execution::CorrectionKindV2::Reverse,{1,91,7,43,901},{1,90,7,42,704},{}};
    require(restored->correct(s.order,reverse,207)==B::Corrected &&
            restored->exposure(10)==cash.risk &&
            restored->cancel(s.order,951,208,command)==B::Refused,
            "reversal restores the held quantity without reopening the completed native order");
  }
}

void check_blocked(S& owner,const Segment& s) {
  S::Handle order{};
  strategy_sim::NormalizedTopOfBookV1 tick{s.p.strategy.source,2,7,99,411,412,
      {2,1,std::uint32_t(s.p.scope.trading_day)},98,99,2,4};
  require(owner.quote(0,tick,413,413,order)==B::Refused,"session revocation lost");
}

void idle_restart(const Path& dir,bool revoke) {
  require(std::filesystem::create_directory(dir),"idle directory");
  auto c=initial();
  c.partitions[0].strategy.threshold_ticks=99;
  c.partitions[0].order_capacity=c.partitions[0].strategy.max_sequence=2;
  Segment old(c,1,first,dir),tail(S::successor(c,day).value(),2,updated,dir);
  auto prior=S::start_daily(c,old.permit,limits,old.account.terms,first,old.dir/"primary");
  require(bool(prior),"idle start");
  tail.roll(*prior);
  tail.submit(*prior,tail.channel,2,1,200);
  tail.fill(*prior,205);
  if (revoke) require(prior->revoke(0,210)==B::Revoked,"revoke prior binding");
  old.snapshot(*prior);
  tail.snapshot(*prior);
  prior.reset();
  old.account.cash={old.origin.cut.attempted,0,0,opening,opening,0,0,0,0};
  old.position.lots=0;
  tail.closed.balance.revoked=revoke;
  std::array segments{old.archive(),tail.archive()};
  segments.front().proof.orders={};
  for (auto& seg:segments) seg.fresh=seg.local.parent_path()/"new";
  R::BudgetPool pool(1<<26);
  const S::DailyCash cash{10,{0,1,9,150,0,0,opening-159}};
  const S::DailyRestart plan{{tail.config.group,day,4,400},limits,c.group,65536,{},{},0,
                             {&cash,1},{&tail.position,1}};
  std::vector<Venue::Channel> channels;
  auto owner=SupervisorV1::recover_daily(segments,plan,pool,[](auto,const auto&){return true;},channels);
  require(owner && channels.size()==1,"restore idle predecessor");
  if (revoke) check_blocked(*owner,tail);
  else tail.submit(*owner,channels.front(),4,2,410);
}

// Two settled days, three archived segments. The second economic day
// starts with a post-cutoff fill under the first venue date.
void stream_restart(const Path& root) {
  require(std::filesystem::create_directory(root),"stream root");
  auto c=initial();
  c.partitions[0].strategy.threshold_ticks=99;
  c.partitions[0].order_capacity=c.partitions[0].strategy.max_sequence=2;
  auto second=first;
  ++second.day;
  ++second.version;
  auto third=second;
  third.day=20241202;
  ++third.version;
  Segment a(c,1,first,root);
  Segment b(S::successor(c,day).value(),2,second,root);
  Segment d(S::successor(b.config,day+1).value(),3,second,root);
  Segment tail(S::successor(d.config,day+1).value(),4,third,root);
  const std::array retired{&a,&b,&d};
  R::BudgetPool pool(1<<26);
  auto local=limits;
  local.history_days=1;
  auto owner=S::start_daily(c,a.permit,local,a.account.terms,first,a.dir/"primary");
  require(bool(owner),"stream bootstrap");
  for (auto* seg:{&a,&b,&d,&tail}) {
    if (seg!=&a) seg->roll(*owner);
    const auto t=seg->permit.valid_from_ns;
    seg->submit(*owner,seg->channel,seg->permit.term,1,t);
    seg->fill(*owner,t+5);
    seg->snapshot(*owner);
    if (seg!=&tail) {
      require(seg->venue.revoke(seg->channel),"prior frozen");
      (void)seg->receipt(pool,false);
    }
  }
  owner.reset();

  const std::array marks{Book::Mark{a.p.reference.instrument,99}};
  const std::array ends{Book::DayEnd{first,100,1,Book::Rounding::HalfEven},
                        Book::DayEnd{second,100,1,Book::Rounding::HalfEven}};
  const std::array order{std::pair<U,U>{0,0},std::pair<U,U>{1,0}};
  Lookup x(a.dir),y(b.dir),z(d.dir);
  const std::array readers{&x,&y,&z};
  struct Page:S::DailyPage {
    std::array<std::unique_ptr<D>,2> deliveries;
    std::array<S::DailyReceipt,2> evidence;
    std::array<const R::Projection*,2> cuts;
  };
  U loads=0,fail_at=0;
  bool omit=false,deny=false;
  std::weak_ptr<const Page> held;
  S::DailyHistoryStream source{2,[&](U i)->std::shared_ptr<const S::DailyPage> {
    require(i<2 && held.expired(),"previous page released");
    if (++loads==fail_at) return {};
    auto page=std::make_shared<Page>();
    held=page;
    const U count=i+1;
    for (U j=0;j<count;++j) {
      auto& delivery=page->deliveries[j];
      delivery=retired[i+j]->receipt(pool,true);
      page->cuts[j]=delivery->projection();
      page->evidence[j]={delivery.get(),readers[i+j]};
    }
    page->history={{page->cuts.data(),count},marks,{order.data(),count},{&ends[i],1}};
    page->receipts={page->evidence.data(),count-U(omit && i)};
    return page;
  },[&](U i,const S::DailyPage& p) {
    return !(deny && i) && p.history.cuts.front()->cut->origin.file==retired[i]->origin.file &&
           p.history.terms.front()==ends[i];
  }};
  auto archive=tail.archive();
  const S::DailyCash cash{10,{0,1,2,100,0,0,opening-408}};
  const R::PositionCut position{10,7,99,4};
  const std::array<unsigned char,1> mask{};
  S::DailyRestart plan{{tail.config.group,day+1,5,500},local,c.group,65536,{},{},0,
                       {&cash,1},{&position,1}};
  plan.retired_revoked=mask;
  plan.stream=&source;
  std::vector<Venue::Channel> channels;
  U attempt=0;
  auto restart=[&] {
    loads=0;
    archive.fresh=root/("attempt"+std::to_string(++attempt));
    return SupervisorV1::recover_daily({&archive,1},plan,pool,[&](auto,const auto& p) {
      return p.stream==&source && p.stream->days==2;
    },channels);
  };
  auto reject=[&](const char* reason) {
    require(!restart() && channels.empty() && held.expired() && tail.venue.cut(),reason);
  };
  const S::DailyReceipt extra{};
  plan.receipts={&extra,1};
  reject("ambiguous receipt source");
  plan.receipts={};
  auto verify=std::move(source.verify);
  source.verify={};
  reject("unbound source");
  source.verify=std::move(verify);
  fail_at=2;
  reject("missing second day");
  fail_at=0;
  omit=true;
  reject("receipt omitted");
  omit=false;
  deny=true;
  reject("unapproved day");
  deny=false;
  z.conflict=true;
  reject("stream receipt conflict");
  z.conflict=false;
  fail_at=6;
  reject("stream disappeared before activation");
  require(loads==fail_at,"rechecked after writer startup");
  fail_at=0;
  auto next=restart();
  require(next && channels.size()==1 && held.expired() && next->exposure(10)==cash.risk &&
          next->position(10,7,99)==4 && next->settled().closings().size()==1 &&
          !x.submissions && !y.submissions && !z.submissions,"stream restore lookup only");
  tail.submit(*next,channels.front(),5,2,510);
  tail.fill(*next,515);
  require(next->position(10,7,99)==5,"continue after streamed history");
}

enum class Scenario { Intraday, Reverse, Replace, RetiredRevocation, FailedPrimary, DetachedPrimary };

void exercise(const Path& root,Scenario scenario) {
  const bool history=scenario!=Scenario::Intraday;
  const bool replace=scenario==Scenario::Replace;
  require(std::filesystem::create_directory(root),"test directory");
  auto c=initial();
  c.partitions[0].strategy.threshold_ticks=99;
  c.partitions[0].order_capacity=c.partitions[0].strategy.max_sequence=2;
  Segment old(c,1,first,root);
  Segment tail(S::successor(c,day).value(),2,history?tomorrow:updated,root);
  R::BudgetPool pool(1<<26);
  const std::array marks{Book::Mark{old.p.reference.instrument,98}};
  const std::array terms{Book::DayEnd{first,197,1,Book::Rounding::HalfEven}};
  const std::array sequence{std::pair<U,U>{0,0}};
  // Only the primary open fails. Both immutable copies and the independently
  // reconciled receipt must still permit ordinary retirement.
  const bool failed_primary=scenario==Scenario::FailedPrimary;
  if (failed_primary) require(std::filesystem::create_directory(old.dir/"primary"),"block primary");
  auto prior=S::start_daily(c,old.permit,limits,old.account.terms,first,old.dir/"primary");
  require(bool(prior),"start daily owner");
  old.submit(*prior,old.channel,1,1,100);
  if (history) old.fill(*prior,105);
  require(!prior->seal_revoked_daily(c.group.generation),"cannot stop the current writer");
  tail.roll(*prior);
  require(!prior->seal_revoked_daily(tail.config.group.generation),"successor still trading");
  if (!history) require(!prior->seal_revoked_daily(c.group.generation),"late fill must remain admissible");
  tail.submit(*prior,tail.channel,2,1,200);
  tail.fill(*prior,205);
  if (!history) old.fill(*prior,210); // after the successor's first fill
  old.snapshot(*prior);
  tail.snapshot(*prior);
  std::unique_ptr<Segment> tomorrow_segment;
  if (history) {
    require(old.venue.revoke(old.channel),"close prior receiver");
    const bool detached=scenario==Scenario::DetachedPrimary;
    if (!failed_primary) {
      const auto generation=c.group.generation;
      {
        runtime::HotPathIoScopeV1 hot;
        require(!prior->seal_revoked_daily(generation),"no seal on order turn");
      }
      const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(5);
      while (!prior->seal_revoked_daily(generation))
        require(std::chrono::steady_clock::now()<until,"primary never caught up");
      const auto src=prior->source(generation).value();
      while (src.progress().local.state!=runtime::AsyncArchiveWorkerV1::State::Drained)
        require(std::chrono::steady_clock::now()<until,"seal before retirement");
      require(prior->monitor(0,1)->state.live_segments==2 && !prior->settled().statement(),
              "early seal is not retirement");
      if (detached) {
        std::filesystem::rename(old.dir/"primary",old.dir/"detached");
        std::filesystem::copy_file(old.dir/"detached",old.dir/"primary");
      }
    }
    auto ticket=prior->capture_retirement(c.group.generation);
    auto archive=old.receipt(pool,false);
    const D* receipt=archive.get();
    require(ticket && S::prepare_retirement(*ticket,{&receipt,1},marks,terms) &&
            prior->publish_retirement(*ticket) && prior->settled().statement()->available==9701,
            "settled opening carry");
    require(!ticket->finish_daily_primaries(),"owner must not join retired writers");
    S::Retirement::PrimaryJoin sample{};
    const auto sealed=std::async(std::launch::async,[&] {
      S::Retirement::PrimaryJoin wrong[2]{};
      require(!ticket->finish_daily_primaries_with_stats(wrong),"wrong retirement count");
      return ticket->finish_daily_primaries_with_stats({&sample,1});
    }).get();
    require(sample.early_seal==!failed_primary && (sample.early_seal || !sample.recheck_ns),
            "only early seals revalidate the original path");
    require(sample.published && sample.published==sample.confirmed+sample.in_flight+sample.queued &&
            ((failed_primary || detached) ? !sample.verified : sample.verified==sample.published),
            "retired primary prefix and verification");
    require(sealed==(!failed_primary && !detached),"daily retirement must preserve primary outcome");
    if (failed_primary || detached) return;
    tomorrow_segment=std::make_unique<Segment>(S::successor(tail.config,day+1).value(),3,tomorrow,root);
    tomorrow_segment->roll(*prior);
    tomorrow_segment->submit(*prior,tomorrow_segment->channel,3,1,300);
    tomorrow_segment->fill(*prior,305);
    tomorrow_segment->snapshot(*prior);
  }
  prior.reset();
  // Rebuild the confirmed projection from disk via lookup. No Session,
  // retirement, delivery, or Source from the prior owner survives here.
  auto confirmed=history?old.receipt(pool,true):nullptr;
  Lookup reader(old.dir);
  std::array cuts{confirmed?confirmed->projection():nullptr};
  S::DailyReceipt receipt{confirmed.get(),&reader};
  const Book::HistoryDay previous{cuts,marks,sequence,terms};
  Edit edit{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,execution::CorrectionKindV2::Reverse,
            {1,91,7,43,901},{1,90,7,42,702},{}};
  if (replace) {
    edit.kind=execution::CorrectionKindV2::Replace;
    edit.replacement=contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,old.order.order,1,1,97};
  }
  auto& a=history?tail:old;
  auto& b=history?*tomorrow_segment:tail;
  std::array segments{a.archive(),b.archive()};
  const bool revoked=scenario==Scenario::RetiredRevocation;
  const std::array<unsigned char,1> mask{static_cast<unsigned char>(revoked)};
  auto v51=terms[0],v52=terms[0];
  v51.tariff.version=51;
  v51.numerator=198;
  v52.tariff.version=52;
  v52.numerator=199;
  const Book::RevisionDay one{c.group.generation,41,v51,98,0},two{c.group.generation,51,v52,98,0};
  std::array revisions{S::DailyRevision{1,{&one,1}},S::DailyRevision{2,{&two,1}}};
  const U revision=replace?3:U(history);
  const U base=replace?9899:opening;
  const U fee=history?18:11,margin=history?300:250,available=base-margin-fee;
  const std::int64_t lots=replace?3:2;
  S::DailyCash cash{10,{0,2,fee,margin,0,0,available}};
  R::PositionCut position{10,7,99,lots};
  S::Permit grant{b.config.group,b.permit.day,4,400};
  S::DailyRestart plan{grant,limits,c.group,65536,{&previous,U(history)},{&edit,U(history)},
                       revision,{&cash,1},{&position,1},{&receipt,U(history)}};
  if (history) plan.retired_revoked=mask;
  if (replace) plan.revisions=revisions;

  const S::DailyAuthority approve=[&,expected=edit](auto inputs,const S::DailyRestart& p) {
    if (p.grant.scope!=grant.scope || p.grant.day!=grant.day || p.grant.term!=grant.term ||
        p.grant.valid_from_ns!=grant.valid_from_ns || p.initial_scope!=c.group || inputs.size()!=2 ||
        p.revision!=revision || p.revisions.size()!=(replace?2U:0U) ||
        (history && !std::ranges::equal(p.retired_revoked,mask)) || p.history.size()!=U(history) || p.edits.size()!=U(history)) return false;
    if (history && (p.history.front().cuts.front()!=confirmed->projection() ||
        p.edits.front().tie()!=expected.tie())) return false;
    for (U i=0;i<2;++i) {
      const auto& expected_segment=i?b:a;
      const auto& input=inputs[i];
      if (input.permit.scope!=expected_segment.config.group || input.tariffs.size()!=1 ||
          input.tariffs.front()!=(history?tomorrow:(i?updated:first)) ||
          input.proof.origin.file.crc32!=expected_segment.origin.file.crc32) return false;
    }
    return true;
  };
  std::vector<Venue::Channel> channels;
  U attempt=0;
  bool invalid_directory=false;
  const auto recover=[&](const S::DailyAuthority& check) {
    ++attempt;
    for (auto& arc:segments) arc.fresh=arc.local.parent_path()/("retry"+std::to_string(attempt));
    if (invalid_directory) segments.back().fresh/="missing";
    return SupervisorV1::recover_daily(segments,plan,pool,check,channels);
  };
  auto reject=[&](const S::DailyAuthority& check,const char* message){
    require(!recover(check) && channels.empty() && a.venue.cut() && b.venue.cut(),message);
  };
  const auto accept=[](auto,const auto&){return true;};
  reject({},"no independent authority");
  if (!history) {
    const auto version=b.rate.version;
    b.rate.version=first.version-1;
    reject(accept,"regressed tariff version");
    b.rate.version=version;
  } else {
    plan.retired_revoked={};
    reject(accept,"missing retired binding evidence");
    plan.retired_revoked=mask;
    if (replace) {
      revisions.back().predecessor=1;
      reject(accept,"skipped revision");
      revisions.back().predecessor=2;
    }
    plan.receipts={};
    reject(approve,"no historical receipt");
    plan.receipts={&receipt,1};
    reader.missing=true;
    reject(approve,"missing downstream receipt");
    reader.missing=false;
    reader.conflict=true;
    reject(approve,"conflicting downstream receipt");
    reader.conflict=false;
    require(reader.queries>=2 && !reader.submissions,"failed recovery is lookup-only");
    confirmed=old.receipt(pool,true);
    receipt.delivery=confirmed.get();
    cuts[0]=confirmed->projection();
  }
  invalid_directory=true;
  reject(approve,"missing writer directory");
  invalid_directory=false;
  ++b.rate.open_fee; // same reserve ceiling, different exact terms
  reject(approve,"changed terms");
  --b.rate.open_fee;
  auto latest=segments.front().latest;
  segments.front().latest=[] {return std::nullopt;};
  reject(approve,"missing independent old tip");
  segments.front().latest=latest;
  ++cash.risk.available;
  reject(approve,"cash mismatch");
  --cash.risk.available;
  ++position.lots;
  reject(approve,"position mismatch");
  --position.lots;
  if (history) {
    // Even if upstream mistakenly authorizes duplicate or stale changes,
    // the economic replay still has to check each target and predecessor.
    const std::array duplicate{edit,edit};
    plan.edits=duplicate;
    reject(accept,"duplicate correction");
    plan.edits={&edit,1};
    ++edit.predecessor_revision;
    reject(accept,"stale correction predecessor");
    --edit.predecessor_revision;
  }
  if (history) {
    // A cached confirmation does not replace the final fresh lookup.
    require(confirmed->status()==D::Status::Confirmed,"prior confirmation cached");
    reader.conflict=true;
    reject(approve,"receipt no longer matches during final lookup");
    reader.conflict=false;
  }
  U reads=0;
  reject([&](auto inputs,const auto& p){return approve(inputs,p) && ++reads==1;},
         "approval expired during restore");
  require(reads>1,"rechecked approval");
  reads=0;
  reject([&](auto inputs,const auto& p){return approve(inputs,p) && ++reads<3;},
         "approval expired during final receipt verification");
  require(reads==3,"final approval check");
  auto next=recover(approve);
  require(next && channels.size()==1 && next->exposure(10)->available==available &&
          next->position(10,7,99)==lots && next->settled().revision()==revision &&
          a.venue.cut() && !b.venue.cut(),"fresh grant only on active segment");
  if (history) {
    const auto row=next->settled().statement().value();
    require(!reader.submissions && confirmed->status()==D::Status::Confirmed &&
            row.available==std::int64_t(base) && row.position==std::int64_t(replace) &&
            cuts.front()->cut->lines.front().effective_lots==1 &&
            cuts.front()->cut->lines.front().effective_price_ticks==99,"one independent historical correction");
  }
  for (auto* seg:{&a,&b})
    require(seg->venue.try_command(seg->channel,4,seg->p.scope,seg->command,{},401)
            ==CounterDispatchV1::Fenced,"no command under previous channel");
  if (revoked) {
    check_blocked(*next,b);
    return;
  }
  b.submit(*next,channels.front(),4,2,410);
  const auto held=next->exposure(10).value();
  require(held.frozen_fees==9 && held.frozen_margin==150 && held.held==1 &&
          held.available==available-159,"current tariff used after restart");
  b.fill(*next,415);
  const auto filled=next->exposure(10).value();
  require(filled.commission==fee+9 && filled.used_margin==margin+150 &&
          filled.available==available-159 && !filled.held && filled.filled==3 &&
          next->position(10,7,99)==lots+1,"continued trading and balances");
  const auto seal=std::async(std::launch::async,[&,src=next->source(b.config.group.generation).value()] {
    b.origin=src.copy(root/"continued-origin").value();
    return src.copy(root/"continued").value();
  }).get();
  next.reset();
  auto replay=R::open(b.config,root/"continued",seal,&pool);
  require(bool(replay),"continued archive");
  replay->advance(UINT64_MAX);
  const std::vector<U> expected=history?std::vector<U>{3,4}:std::vector<U>{1,3};
  require(replay->execution_sequence()==expected,"continued joint fill sequence");
  replay.reset();

  // Repeat cold recovery using the new origin and the same immutable
  // historical event. The correction must never be charged a second time.
  if (history) {
    confirmed=old.receipt(pool,true);
    receipt.delivery=confirmed.get();
    cuts[0]=confirmed->projection();
  }
  const auto& command=b.command.plan;
  const std::array orders{b.closed,R::OrderCut{10,7,99,command.order_id,command.reservation_id,
      command.intent_id,{0,1,0,99,0,1,true,false,false,false,false,0}}};
  b.account.cash={b.origin.cut.attempted,2,0,opening-18,opening-318,300,0,18,0};
  b.position.lots=2;
  b.permit=grant;
  auto& active=segments.back();
  active=b.archive();
  active.local=root/"continued";
  active.origin_path=root/"continued-origin";
  active.seal=seal;
  active.prior=channels;
  active.proof.orders=orders;
  for (auto& seg:segments) seg.fresh=seg.local.parent_path()/"restart-again";
  grant.term=5;
  grant.valid_from_ns=500;
  plan.grant=grant;
  cash.risk={0,3,fee+9,margin+150,0,0,available-159};
  position.lots=lots+1;
  std::vector<Venue::Channel> renewed;
  // The replacement and subsequent margin revisions must also replay from
  // a stream. The original authority separately approves the pinned page.
  S::DailyHistoryStream source{1,[&](U) {
    return std::make_shared<S::DailyPage>(S::DailyPage{previous,{&receipt,1}});
  },[&](U i,const S::DailyPage& page) {
    return i==0 && page.history.cuts.front()==confirmed->projection();
  }};
  if (replace) {
    plan.stream=&source;
    plan.history={};
    plan.receipts={};
  }
  auto authority=[&](auto items,const S::DailyRestart& p) {
    if (!replace) return approve(items,p);
    if (p.stream!=&source || !p.history.empty() || !p.receipts.empty()) return false;
    auto equivalent=p;
    equivalent.history={&previous,1};
    equivalent.receipts={&receipt,1};
    return approve(items,equivalent);
  };
  const auto again=SupervisorV1::recover_daily(segments,plan,pool,authority,renewed);
  require(again && renewed.size()==1 && again->exposure(10)==cash.risk &&
          again->position(10,7,99)==lots+1 && again->settled().revision()==revision &&
          !reader.submissions && a.venue.cut() &&
          b.venue.try_command(channels.front(),5,b.p.scope,b.command,{},501)==CounterDispatchV1::Fenced,
          "second restart fenced previous authority without duplicate economic effect");
}
}

int main() try {
  char root[]="/tmp/daily-restart-XXXXXX";
  require(mkdtemp(root)!=nullptr,"test directory");
  try {
    unresolved(Path(root)/"unresolved");
    unresolved(Path(root)/"partial",true);
    completed_change(Path(root)/"plain-restart",false);
    completed_change(Path(root)/"changed-restart",true);
    change_cut(Path(root)/"amend-pending",ChangeCut::Pending);
    change_cut(Path(root)/"amend-cancel",ChangeCut::PendingCancel);
    change_cut(Path(root)/"amend-excess",ChangeCut::Overfill);
    change_cut(Path(root)/"amend-reduced",ChangeCut::ReducedFull);
    amend_history(Path(root)/"history-plain",false);
    amend_history(Path(root)/"history-amended",true);
    idle_restart(Path(root)/"idle",false);
    idle_restart(Path(root)/"revoked",true);
    stream_restart(Path(root)/"stream");
    exercise(Path(root)/"retired",Scenario::RetiredRevocation);
    exercise(Path(root)/"detached-primary",Scenario::DetachedPrimary);
    exercise(Path(root)/"failed-primary",Scenario::FailedPrimary);
    exercise(Path(root)/"intraday",Scenario::Intraday);
    exercise(Path(root)/"reverse",Scenario::Reverse);
    exercise(Path(root)/"replace",Scenario::Replace);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
