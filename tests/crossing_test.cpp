#include <gtrader/crossing/crossing.hpp>

#include <cassert>
#include <iostream>

using gtrader::contracts::ExecutionIntentV1;
using gtrader::contracts::Side;
using namespace gtrader::crossing;

int main() {
  const ExecutionIntentV1 buy{101, 1, 10, 501, 7, 99, Side::Buy, 110, 80, 3101};
  const ExecutionIntentV1 sell{102, 1, 20, 502, 7, 99, Side::Sell, 90, 60, 3102};
  const PolicySnapshotV1 policy{5, {{1, 10, 20, 7, 99}}};
  const ReferencePriceV1 price{7, 99, 100, 11, 5};
  const gtrader::runtime::EventEnvelopeV1 env{90, 1, 99, 45, 1, 5, 6, 1};
  auto evaluate = [&](ExecutionIntentV1 a, ExecutionIntentV1 b) {
    return propose(a, b, policy, price, env);
  };
  auto r = evaluate(buy, sell);
  assert(r.decision == Decision::Candidate && r.proposal);
  assert(r.proposal->buy_intent_id == 101 && r.proposal->sell_intent_id == 102);
  assert(r.proposal->tenant_id == 1 && r.proposal->buy_account_id == 10);
  assert(r.proposal->sell_account_id == 20 && r.proposal->instrument_id == 99);
  assert(r.proposal->quantity_lots == 60 && r.proposal->reference_price_ticks == 100);
  assert(r.proposal->policy_version == 5 && r.proposal->price_snapshot_id == 11);
  assert(gtrader::runtime::identity_of(r.proposal->audit_envelope) ==
         (gtrader::runtime::EventIdentityV1{1, 45, 99, 90}));
  assert(evaluate(sell, buy).proposal->buy_intent_id == 101);
  auto x = sell;
  x.tenant_id = 2;
  assert(evaluate(buy, x).decision == Decision::ScopeMismatch);
  x = sell; x.account_id = 10;
  assert(evaluate(buy, x).decision == Decision::SameAccount);
  x = sell; x.instrument_id = 100;
  assert(evaluate(buy, x).decision == Decision::InstrumentMismatch);
  x = sell; x.venue_id = 8;
  assert(evaluate(buy, x).decision == Decision::InstrumentMismatch);
  x = sell; x.side = Side::Buy;
  assert(evaluate(buy, x).decision == Decision::SameSide);
  x = sell; x.risk_admission_token = 0;
  assert(evaluate(buy, x).decision == Decision::RiskNotAdmitted);
  x = sell; x.intent_id = buy.intent_id;
  assert(evaluate(buy, x).decision == Decision::InvalidInput);
  x = sell; x.open_quantity_lots = 0;
  assert(evaluate(buy, x).decision == Decision::InvalidInput);
  x = sell; x.limit_price_ticks = 0;
  assert(evaluate(buy, x).decision == Decision::InvalidInput);
  assert(propose(buy, sell, PolicySnapshotV1{5, {}}, price, env).decision == Decision::UnauthorizedPair);
  assert(propose(buy, sell, PolicySnapshotV1{6, policy.permitted_pairs}, price, env).decision ==
         Decision::InvalidReferencePrice);
  auto px = price; px.snapshot_id = 0;
  assert(propose(buy, sell, policy, px, env).decision == Decision::InvalidReferencePrice);
  px = price; px.price_ticks = 111;
  assert(propose(buy, sell, policy, px, env).decision == Decision::NotMarketable);
  px = price; px.price_ticks = 89;
  assert(propose(buy, sell, policy, px, env).decision == Decision::NotMarketable);
  px = price; px.instrument_id = 100;
  assert(propose(buy, sell, policy, px, env).decision == Decision::InvalidReferencePrice);
  auto e = env; e.producer_id = 0;
  assert(propose(buy, sell, policy, price, e).decision == Decision::InvalidInput);
  e = env; e.tenant_id = 2;
  assert(propose(buy, sell, policy, price, e).decision == Decision::InvalidInput);
  e = env; e.partition_key = 8;
  assert(propose(buy, sell, policy, price, e).decision == Decision::InvalidInput);
  const auto twice = evaluate(buy, sell);
  assert(r.proposal->buy_intent_id == twice.proposal->buy_intent_id &&
         gtrader::runtime::identity_of(r.proposal->audit_envelope) ==
         gtrader::runtime::identity_of(twice.proposal->audit_envelope));
  std::cout << "crossing contract tests passed\n";
}
