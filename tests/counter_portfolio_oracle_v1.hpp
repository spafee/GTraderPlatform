#pragma once

#include <gtrader/execution_projection/rolling_accounts_v1.hpp>
#include <array>

namespace gtrader::test {

// Price a confirmed segment against the live per-account rate schedule.
// The
// inputs below apply to business deltas, excluding the separate synthetic
// initial inventory used by the native closing-position fixtures.
inline bool verify_counter_daily_v1(
    const execution_projection::MemoryBusinessGroupV1::Replay::Projection& projection,
    const execution_projection::BusinessGroupConfigV1& config,
    std::uint64_t lots,std::span<const execution_projection::MemoryBusinessGroupV1::Replay::Funding> funding) {
  using Book=execution_projection::RollingAccountsV1;
  using U=std::uint64_t;
  using I=std::int64_t;
  const auto& cut=projection.cut;
  const auto n=config.partitions.size();
  if (!cut || n<2 || !lots || lots>U(INT64_MAX)/100000 ||
      funding.size()!=n || cut->origin.cut.scope!=config.group ||
      cut->accounts.size()!=n || cut->positions.size()!=n) return false;
  std::vector<Book::DayEnd> rates;
  std::vector<Book::Mark> marks;
  std::vector<std::pair<U,U>> order;
  order.reserve(cut->lines.size());
  for (U i=0;i<cut->lines.size();++i) {
    const auto& line=cut->lines[i];
    if (line.original.side!=contracts::Side::Buy || line.effective_price_ticks!=99 ||
        !line.effective_lots) return false;
    order.emplace_back(0,i);
  }
  // Pin the test's per-market mark offsets in ticks. Marks are deliberately
  // both profitable and loss-making, with distinct settlement margins.
  for (U i=0;i<n;++i) {
    const auto& p=config.partitions[i];
    const auto& s=p.scope;
    if (s.trading_day!=cut->trading_day) return false;
    marks.push_back({p.reference.instrument,99+(i%2 ? -1 : 1)*I(1+(i/2)%3)});
    rates.push_back({{i+1,s.account_id,s.trading_day,99,100+7*i,2+i,1+i,i,s.venue_id,s.instrument_id},
                     90+(i%10),1,Book::Rounding::HalfEven});
  }
  Book book;
  if (!book.settle_day(std::array{&projection},marks,order,rates) ||
      book.daily_size()!=n || book.accounts().size()!=n) return false;
  std::vector<Book::RevisionDay> edits;
  for (U i=0;i<n;++i) {
    const auto& p=config.partitions[i];
    const auto& t=rates[i].tariff;
    const auto statement=book.statement(t.key());
    if (!statement) return false;
    const auto& a=book.accounts().at(t.account);
    // Independent fixture arithmetic. CNY 0.2 x 100, USD 0.25 x 50,
    // both using two minor units of precision.
    const I tick=p.reference.currency.id==2 ? 2000 : 1250;
    const I mtm=(marks[i].price_ticks-99)*tick*I(lots);
    const U capital=funding[i].opening_balance;
    if (capital>U(INT64_MAX)/2 || funding[i].account!=t.account ||
        funding[i].margin_per_lot!=t.risk_margin || funding[i].fee_per_lot!=t.open_fee) return false;
    const I fee=I(lots*(2+i)),margin=I(lots*(90+(i%10)));
    const I balance=I(capital)+mtm-fee;
    const Book::Account expected{I(capital),mtm,0,fee,margin,0,0,balance,balance,balance-margin,lots,0};
    if (a!=expected || statement->opened!=lots || statement->position!=I(lots) ||
        statement->mtm_pnl!=mtm || statement->closed_pnl || statement->commission!=fee ||
        statement->available!=balance-margin || statement->used_margin!=margin) return false;
    edits.push_back({config.group.generation,t.version,rates[i],marks[i].price_ticks+1});
  }
  const auto revised=book.revised(0,edits);
  if (!revised || revised->revision()!=1 || book.revision()) return false;
  for (U i=0;i<n;++i) {
    const auto& t=rates[i].tariff;
    const I tick=config.partitions[i].reference.currency.id==2 ? 2000 : 1250;
    auto expected=book.accounts().at(t.account);
    const auto change=tick*I(lots);
    expected.realized+=change;
    expected.balance+=change;
    expected.equity+=change;
    expected.available+=change;
    if (revised->accounts().at(t.account)!=expected) return false;
  }
  return true;
}
} // namespace gtrader::test
