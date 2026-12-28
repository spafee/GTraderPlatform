#include "daily_restart_fixture_v1.hpp"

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
void unresolved(const Path& dir) {
  require(std::filesystem::create_directory(dir),"unresolved directory");
  auto config=initial();
  auto& p=config.partitions.front();
  p.strategy.threshold_ticks=99;
  p.order_capacity=p.strategy.max_sequence=2;
  Segment pending(config,1,first,dir);
  auto session=S::start_daily(config,pending.permit,limits,pending.account.terms,first,
                              pending.dir/"primary");
  require(bool(session),"pending session");
  pending.submit(*session,pending.channel,1,1,100);
  pending.snapshot(*session);
  session.reset();
  pending.account.cash={pending.origin.cut.attempted,0,1,opening,opening-102,0,100,0,2};
  pending.account.available_lots=p.limit-1;
  pending.position.lots=0;
  pending.closed.balance={0,0,1,0,0,0,true,false,false,false,false,0};
  auto archive=pending.archive();
  archive.fresh=dir/"new";
  R::BudgetPool pool(1<<26);
  const S::DailyCash cash{10,{1,0,0,0,100,2,opening-102}};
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
          h.cut.orders==1 && h.cut.facts==1 && !std::filesystem::exists(archive.fresh),
          "verified hold survives with no new dispatch, recovery output or blind resend");
}

enum class Scenario { Intraday, Reverse, Replace };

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
  auto prior=S::start_daily(c,old.permit,limits,old.account.terms,first,old.dir/"primary");
  require(bool(prior),"start daily owner");
  old.submit(*prior,old.channel,1,1,100);
  if (history) old.fill(*prior,105);
  tail.roll(*prior);
  tail.submit(*prior,tail.channel,2,1,200);
  tail.fill(*prior,205);
  if (!history) old.fill(*prior,210); // after the successor's first fill
  old.snapshot(*prior);
  tail.snapshot(*prior);
  std::unique_ptr<Segment> tomorrow_segment;
  if (history) {
    require(old.venue.revoke(old.channel),"close prior receiver");
    auto ticket=prior->capture_retirement(c.group.generation);
    auto archive=old.receipt(pool,false);
    const D* receipt=archive.get();
    require(ticket && S::prepare_retirement(*ticket,{&receipt,1},marks,terms) &&
            prior->publish_retirement(*ticket) && prior->settled().statement()->available==9701,
            "settled opening carry");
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
  const U base=replace?9901:opening;
  const U fee=history?18:11,margin=history?300:250,available=base-margin-fee;
  const std::int64_t lots=replace?3:2;
  S::DailyCash cash{10,{0,2,fee,margin,0,0,available}};
  R::PositionCut position{10,7,99,lots};
  S::Permit grant{b.config.group,b.permit.day,4,400};
  S::DailyRestart plan{grant,limits,c.group,65536,{&previous,U(history)},{&edit,U(history)},
                       U(history),{&cash,1},{&position,1},{&receipt,U(history)}};

  const S::DailyAuthority approve=[&,expected=edit](auto inputs,const S::DailyRestart& p) {
    if (p.grant.scope!=grant.scope || p.grant.day!=grant.day || p.grant.term!=grant.term ||
        p.grant.valid_from_ns!=grant.valid_from_ns || p.initial_scope!=c.group || inputs.size()!=2 ||
        p.revision!=U(history) || p.history.size()!=U(history) || p.edits.size()!=U(history)) return false;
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
          next->position(10,7,99)==lots && next->settled().revision()==U(history) &&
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
  const auto again=SupervisorV1::recover_daily(segments,plan,pool,approve,renewed);
  require(again && renewed.size()==1 && again->exposure(10)==cash.risk &&
          again->position(10,7,99)==lots+1 && again->settled().revision()==U(history) &&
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
