#pragma once
#include "daily_restart_fixture_v1.hpp"

namespace {
// Reopen real business rows. Feed their executions into a ledger-only
// settlement fixture, independently of the owner's conservative live hold.
void amend_history(const Path& root,bool changed) {
  require(std::filesystem::create_directory(root),"amend history directory");
  auto c=initial();
  c.amendment_capacity=1;
  auto& p=c.partitions.front();
  p.strategy.threshold_ticks=99;
  p.limit=p.strategy.lots=changed ? 4 : 3;
  Segment s(c,1,first,root,16);
  auto owner=S::start_daily(c,s.permit,limits,s.account.terms,first,s.dir/"primary");
  require(bool(owner),"amended history owner");
  s.submit(*owner,s.channel,1,1,100);
  auto report=[&](const Fact& fact,U now) {
    require(s.venue.try_report(p.scope,fact)==CounterDispatchV1::Applied &&
            owner->report(s.order,p.scope,fact,now)==B::Reported,"amended history fill");
  };
  const auto& plan=s.command.plan;
  using Kind=MemoryRouteKindV1;
  report({0,Kind::Accepted,plan,1,2,702},105);
  const S::Amendment change{940,1,3,98};
  if (changed)
    require(owner->request_amend(s.order,p.scope,change,0,106)==B::AmendRequested,"change");
  report({0,Kind::Fill,plan,1,3,703,501,0,1,98},107);
  if (changed)
    require(owner->resolve_amend(s.order,p.scope,change,1,S::AmendOutcome::Accepted,108)==
            B::AmendAccepted,"confirmed reduction");
  report({0,Kind::Fill,plan,1,4,704,502,0,2,98},109);
  s.snapshot(*owner);
  const auto held=owner->exposure(10).value();
  require(held.filled==3 && held.held==p.limit-3 && held.available==opening-102*p.limit,
          "a reduction never releases the original cash hold");
  owner.reset();
  R::BudgetPool pool(1<<26);
  auto replay=R::open(c,s.dir/"copy",s.local,&pool);
  require(bool(replay),"amended history replay");
  replay->advance(UINT64_MAX);
  auto cut=std::make_unique<R::JointHandoff>();
  cut->consumer=18;
  cut->projection_version=2;
  cut->origin=s.origin;
  cut->trading_day=day;
  cut->lines=replay->settlement_lines().value();
  require(cut->lines.size()==2,"both price versions retained");
  require(cut->lines[0].fill_limit_ticks==(changed ? 99 : 0) &&
          cut->lines[1].fill_limit_ticks==(changed ? 98 : 0) &&
          cut->lines[0].final_order_lots==(changed ? 3U : 0U) &&
          cut->lines[1].final_order_lots==(changed ? 3U : 0U),"amendment constraints after replay");
  // Synthetic settled quantities only. This is not a grant or a release
  // of the residual reservation in the live account tested above.
  cut->accounts.push_back({s.account.terms,{s.origin.cut.attempted,3,0,opening-6,opening-306,
                                           300,0,6,0},p.limit});
  const R::Projection projection{std::move(cut),{},{}};
  const std::array cuts{&projection};
  const std::array marks{Book::Mark{p.reference.instrument,99}};
  const std::array sequence{std::pair<U,U>{0,0},std::pair<U,U>{0,1}};
  const std::array terms{Book::DayEnd{first,100,1,Book::Rounding::HalfUp}};
  const Book::HistoryDay history{cuts,marks,sequence,terms};
  Book book;
  require(book.settle_day(cuts,marks,sequence,terms),"original settlement");
  const auto prior=book.statement().value();
  auto replace=[&](U n,U lots,std::int64_t ticks) {
    return Edit{901+n,1,7,91,43,n+1,1001+n,703+n,{1,7,31,501+n},0,1,
                execution::CorrectionKindV2::Replace,{1,91,7,43,901+n},{1,90,7,42,703+n},
                contracts::ReplacementTradeV2{10,99,contracts::Side::Buy,s.order.order,1,lots,ticks}};
  };
  auto correct=[&](const auto& edits) {return book.corrected_history(0,{&history,1},edits);};
  const auto earlier=correct(std::array{replace(0,1,99)});
  require(earlier && earlier->statement()->balance==prior.balance-100,
          "execution before acceptance keeps the original limit");
  const auto later=correct(std::array{replace(1,2,99)});
  if (changed) {
    require(!later,"later execution cannot reuse the original price");
    require(!correct(std::array{replace(0,2,98)}),"aggregate exceeds the reduced total");
    auto resize=std::array{replace(1,1,98),replace(0,2,98)};
    require(bool(correct(resize)),"reduce the second fill before increasing the first");
    std::swap(resize[0],resize[1]);
    require(!correct(resize),"later reduction cannot excuse an intervening overfill");
    auto reversal=replace(0,1,98);
    reversal.kind=execution::CorrectionKindV2::Reverse;
    reversal.replacement.reset();
    require(bool(correct(std::array{reversal,replace(1,3,98)})),
            "reversal makes room within the reduced total");
    const auto legal=correct(std::array{replace(1,1,97)});
    require(legal && legal->statement()->position==2 && legal->statement()->commission==4,
            "price improvement and partial correction");
  } else require(later && later->statement()->balance==prior.balance-200,
                 "unused amendment capacity preserves ordinary history");
  require(book.statement()==prior && projection.cut->lines[1].effective_lots==2 &&
          projection.cut->lines[1].effective_price_ticks==98,"immutable source cut");
}
}
