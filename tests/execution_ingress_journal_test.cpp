#include <gtrader/execution/ingress_journal.hpp>

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

using gtrader::contracts::Side;
using gtrader::execution::AckLevel;
using gtrader::execution::ExecutionIngressJournal;
using gtrader::execution::IngressAppendStatus;
using gtrader::execution::IngressStreamV1;
using gtrader::execution::JournalRecoveryStatus;
using gtrader::execution::TradeReportV1;
using gtrader::runtime::EventEnvelopeV1;

namespace {

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    std::string pattern = "/tmp/gtrader-ingress-test-XXXXXX";
    char* created = ::mkdtemp(pattern.data());
    assert(created != nullptr);
    path = created;
  }

  ~TempDirectory() { std::filesystem::remove_all(path); }
};

constexpr IngressStreamV1 stream{1, 90, 7, 42};

TradeReportV1 report(std::uint64_t event_id, std::uint64_t sequence,
                     std::uint64_t execution_id) {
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

void test_durable_append_replays_once_after_restart() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    const auto result = journal.append(report(1, 10, 500));
    assert(result.status == IngressAppendStatus::DurableCommitted);
    assert(result.ack == AckLevel::BusinessApplied);
    assert(journal.last_durable_sequence() == 10);
    assert(journal.ledger().size() == 1);
    const auto conflict = journal.append(report(1, 10, 999));
    assert(conflict.status == IngressAppendStatus::IdentityConflict);
    assert(conflict.ack == AckLevel::TransportAccepted);
    assert(journal.ledger().size() == 1);
  }

  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.healthy());
    assert(journal.recovery_status() == JournalRecoveryStatus::Ready);
    assert(journal.last_durable_sequence() == 10);
    assert(journal.ledger().size() == 1);
    const auto replay = journal.append(report(1, 10, 500));
    assert(replay.status == IngressAppendStatus::Replay);
    assert(replay.ack == AckLevel::BusinessApplied);
    assert(journal.ledger().size() == 1);
  }
}

void test_durable_ack_before_business_apply_is_replayed_after_restart() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    const auto committed = journal.commit_durable(report(1, 10, 500));
    assert(committed.status == IngressAppendStatus::DurableCommitted);
    assert(committed.ack == AckLevel::DurableCommitted);
    assert(journal.ledger().size() == 0);
    assert(journal.last_durable_sequence() == 10);
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.last_durable_sequence() == 10);
  assert(recovered.ledger().size() == 1);
}

void test_business_apply_is_a_separate_acknowledgment_stage() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path / "ingress.wal", stream);
  const auto committed = journal.commit_durable(report(1, 10, 500));
  assert(committed.ack == AckLevel::DurableCommitted);
  assert(journal.ledger().size() == 0);
  const auto blocked = journal.commit_durable(report(2, 11, 501));
  assert(blocked.status == IngressAppendStatus::BusinessPending);
  assert(blocked.ack == AckLevel::TransportAccepted);

  const auto applied = journal.apply_committed();
  assert(applied.status == IngressAppendStatus::BusinessApplied);
  assert(applied.ack == AckLevel::BusinessApplied);
  assert(journal.ledger().size() == 1);
}

void test_gap_does_not_change_durable_journal() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  ExecutionIngressJournal journal(path, stream);
  assert(journal.append(report(1, 10, 500)).status ==
         IngressAppendStatus::DurableCommitted);
  const auto committed_size = std::filesystem::file_size(path);

  const auto gap = journal.append(report(3, 12, 502));
  assert(gap.status == IngressAppendStatus::SequenceGap);
  assert(gap.ack == AckLevel::TransportAccepted);
  assert(journal.last_durable_sequence() == 10);
  assert(std::filesystem::file_size(path) == committed_size);
  assert(journal.append(report(2, 11, 501)).status ==
         IngressAppendStatus::DurableCommitted);
  assert(journal.append(report(3, 12, 502)).status ==
         IngressAppendStatus::DurableCommitted);
  const auto committed_size_after_gap_fill = std::filesystem::file_size(path);
  const auto stale = journal.append(report(4, 11, 503));
  assert(stale.status == IngressAppendStatus::OutOfOrder);
  assert(stale.ack == AckLevel::TransportAccepted);
  assert(std::filesystem::file_size(path) == committed_size_after_gap_fill);
}

void test_torn_final_frame_is_truncated_to_last_commit() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  std::uintmax_t committed_size = 0;
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    committed_size = std::filesystem::file_size(path);
  }
  {
    std::ofstream tail(path, std::ios::binary | std::ios::app);
    tail.write("GTW", 3);
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.recovery_status() ==
         JournalRecoveryStatus::RecoveredTornTail);
  assert(recovered.last_durable_sequence() == 10);
  assert(recovered.ledger().size() == 1);
  assert(std::filesystem::file_size(path) == committed_size);
}

void test_committed_checksum_corruption_fails_closed() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  {
    std::fstream wal(path, std::ios::binary | std::ios::in | std::ios::out);
    wal.seekg(-8, std::ios::end);
    char value{};
    wal.read(&value, 1);
    value ^= 0x01;
    wal.seekp(-8, std::ios::end);
    wal.write(&value, 1);
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::CorruptJournal);
  assert(recovered.ledger().size() == 0);
  assert(recovered.append(report(2, 11, 501)).status ==
         IngressAppendStatus::NotHealthy);
}

void test_committed_marker_corruption_fails_closed() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  {
    std::fstream wal(path, std::ios::binary | std::ios::in | std::ios::out);
    wal.seekg(-1, std::ios::end);
    char value{};
    wal.read(&value, 1);
    value ^= 0x01;
    wal.seekp(-1, std::ios::end);
    wal.write(&value, 1);
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::CorruptJournal);
  assert(recovered.ledger().size() == 0);
}

void test_unknown_record_version_fails_closed() {
  TempDirectory temp;
  const auto path = temp.path / "ingress.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  {
    std::fstream wal(path, std::ios::binary | std::ios::in | std::ios::out);
    wal.seekp(8, std::ios::beg);
    const char version[] = {0, 2};
    wal.write(version, sizeof(version));
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() ==
         JournalRecoveryStatus::UnsupportedVersion);
  assert(recovered.ledger().size() == 0);
}

void test_open_failure_never_reports_durable_ack() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path, stream);
  assert(!journal.healthy());
  const auto result = journal.append(report(1, 10, 500));
  assert(result.status == IngressAppendStatus::NotHealthy);
  assert(result.ack == AckLevel::TransportAccepted);
  assert(journal.last_durable_sequence() == 0);
}

} // namespace

int main() {
  test_durable_append_replays_once_after_restart();
  test_durable_ack_before_business_apply_is_replayed_after_restart();
  test_business_apply_is_a_separate_acknowledgment_stage();
  test_gap_does_not_change_durable_journal();
  test_torn_final_frame_is_truncated_to_last_commit();
  test_committed_checksum_corruption_fails_closed();
  test_committed_marker_corruption_fails_closed();
  test_unknown_record_version_fails_closed();
  test_open_failure_never_reports_durable_ack();
  std::cout << "execution ingress journal contract tests passed\n";
}
