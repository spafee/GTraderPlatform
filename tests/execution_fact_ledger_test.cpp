#include <gtrader/execution/fact_ledger.hpp>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <thread>

using gtrader::contracts::Side;
using gtrader::execution::AppendStatus;
using gtrader::execution::ExecutionFactLedger;
using gtrader::execution::TradeReportV1;
using gtrader::runtime::EventEnvelopeV1;

namespace {

TradeReportV1 report(std::uint64_t event_id = 1,
                     std::uint64_t sequence = 1,
                     std::uint64_t execution_id = 500) {
  return TradeReportV1{
      EventEnvelopeV1{event_id, 1, 7, 90, sequence, 800, 700, 1},
      execution_id,
      101,
      3,
      10,
      4001,
      7,
      99,
      Side::Buy,
      4,
      12345};
}

void test_append_read_replay_and_identity_conflict() {
  ExecutionFactLedger ledger;
  auto first = report();
  assert(ledger.append(first) == AppendStatus::Added);
  assert(ledger.size() == 1);

  const auto identity = gtrader::runtime::identity_of(first.envelope);
  const auto stored = ledger.find(identity);
  assert(stored);
  assert(stored->execution_id == first.execution_id);
  assert(stored->quantity_lots == first.quantity_lots);
  assert(stored->price_ticks == first.price_ticks);

  assert(ledger.append(first) == AppendStatus::Replay);
  assert(ledger.size() == 1);

  auto conflicting = first;
  conflicting.quantity_lots = 5;
  assert(ledger.append(conflicting) == AppendStatus::IdentityConflict);
  conflicting.quantity_lots = 0;
  assert(ledger.append(conflicting) == AppendStatus::IdentityConflict);
  assert(ledger.size() == 1);

  assert(ledger.append(report(2, 2, 501)) == AppendStatus::Added);
  assert(ledger.size() == 2);
}

void test_execution_identity_and_sequence_scope() {
  ExecutionFactLedger ledger;
  assert(ledger.append(report(1, 10, 500)) == AppendStatus::Added);

  // The same venue execution cannot be counted again under a new event ID.
  assert(ledger.append(report(2, 11, 500)) == AppendStatus::ExecutionConflict);
  assert(ledger.size() == 1);

  // A rejected execution conflict does not consume sequence 11.
  assert(ledger.append(report(3, 11, 501)) == AppendStatus::Added);
  assert(ledger.append(report(4, 13, 502)) == AppendStatus::SequenceGap);
  assert(ledger.size() == 2);
  assert(ledger.append(report(5, 12, 503)) == AppendStatus::Added);
  assert(ledger.append(report(4, 13, 502)) == AppendStatus::Added);
  assert(ledger.append(report(6, 12, 504)) == AppendStatus::OutOfOrder);
  assert(ledger.append(report(7, 13, 505)) == AppendStatus::OutOfOrder);
  assert(ledger.size() == 4);

  // Execution IDs are scoped by tenant, venue, and venue session.
  auto other_session = report(8, 14, 500);
  other_session.venue_session_id = 4002;
  assert(ledger.append(other_session) == AppendStatus::Added);
  assert(ledger.size() == 5);

  auto other_tenant = report(1, 10, 500);
  other_tenant.envelope.tenant_id = 2;
  assert(ledger.append(other_tenant) == AppendStatus::Added);
  assert(ledger.size() == 6);
}

void test_invalid_reports_do_not_mutate_ledger() {
  ExecutionFactLedger ledger;
  const auto valid = report();
  assert(ledger.append(valid) == AppendStatus::Added);

  auto invalid = report(2, 2, 501);
  invalid.execution_id = 0;
  assert(ledger.append(invalid) == AppendStatus::Invalid);
  invalid = report(2, 2, 501);
  invalid.quantity_lots = 0;
  assert(ledger.append(invalid) == AppendStatus::Invalid);
  invalid = report(2, 2, 501);
  invalid.price_ticks = 0;
  assert(ledger.append(invalid) == AppendStatus::Invalid);
  invalid = report(2, 2, 501);
  invalid.side = static_cast<Side>(0);
  assert(ledger.append(invalid) == AppendStatus::Invalid);
  invalid = report(2, 2, 501);
  invalid.envelope.schema_version = 2;
  assert(ledger.append(invalid) == AppendStatus::Invalid);
  assert(ledger.size() == 1);
  assert(ledger.append(report(2, 2, 501)) == AppendStatus::Added);
  assert(ledger.size() == 2);
}

void test_concurrent_duplicate_append_is_applied_once() {
  ExecutionFactLedger ledger;
  const auto value = report();
  std::atomic<int> added{0};
  std::atomic<int> replayed{0};

  std::thread first([&] {
    const auto status = ledger.append(value);
    if (status == AppendStatus::Added) ++added;
    else if (status == AppendStatus::Replay) ++replayed;
  });
  std::thread second([&] {
    const auto status = ledger.append(value);
    if (status == AppendStatus::Added) ++added;
    else if (status == AppendStatus::Replay) ++replayed;
  });
  first.join();
  second.join();

  assert(added == 1);
  assert(replayed == 1);
  assert(ledger.size() == 1);
}

} // namespace

int main() {
  test_append_read_replay_and_identity_conflict();
  test_execution_identity_and_sequence_scope();
  test_invalid_reports_do_not_mutate_ledger();
  test_concurrent_duplicate_append_is_applied_once();
  std::cout << "execution fact ledger contract tests passed\n";
}
