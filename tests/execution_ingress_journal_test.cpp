#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>

#include <cassert>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using gtrader::contracts::Side;
using gtrader::execution::AckLevel;
using gtrader::execution::ExecutionIngressJournal;
using gtrader::execution::IngressAppendStatus;
using gtrader::execution::IngressReconciliationWitnessV1;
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

std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}

void test_exact_durable_report_query_is_read_only_and_fails_closed() {
  TempDirectory temp;
  const auto path=temp.path/"report-proof.wal";
  const auto exact=report(1,10,500);
  {
    ExecutionIngressJournal journal(path,stream);
    assert(journal.commit_durable(exact).ack==AckLevel::DurableCommitted);
    const auto original=read_bytes(path);
    const auto cut=journal.validated_wal_cut();
    assert(cut && cut->first==original.size());
    const auto check=[&](const TradeReportV1& candidate,bool expected) {
      const auto before=read_bytes(path);
      const auto count=journal.ledger().size();
      assert(journal.durable_report_matches(candidate)==expected);
      assert(read_bytes(path)==before && journal.ledger().size()==count);
      assert(journal.validated_wal_cut()==cut);
    };
    check(exact,true);
    auto changed=exact;
    changed.execution_id++;
    check(changed,false);
    changed=exact;
    changed.quantity_lots++;
    check(changed,false);
    changed=exact;
    changed.price_ticks++;
    check(changed,false);
    check(report(2,11,501),false);
    assert(journal.apply_committed().ack==AckLevel::BusinessApplied);
    check(exact,true);
    assert(read_bytes(path)==original);
  }
  {
    ExecutionIngressJournal recovered(path,stream);
    assert(recovered.healthy() && recovered.ledger().size()==1);
    const auto cut=recovered.validated_wal_cut();
    assert(cut && recovered.durable_report_matches(exact));
    const auto original=read_bytes(path);
    assert(read_bytes(path)==original && recovered.ledger().size()==1);
    std::filesystem::resize_file(path,0); // same inode, changed byte cut
    const auto truncated=read_bytes(path);
    assert(!recovered.durable_report_matches(exact));
    assert(!recovered.validated_wal_cut());
    assert(read_bytes(path)==truncated && recovered.ledger().size()==1);
  }
  const auto replaced_path=temp.path/"replaced-report.wal";
  {
    ExecutionIngressJournal journal(replaced_path,stream);
    assert(journal.commit_durable(exact).ack==AckLevel::DurableCommitted);
    const auto original=read_bytes(replaced_path);
    const auto moved=temp.path/"original-report.wal";
    std::filesystem::rename(replaced_path,moved);
    std::filesystem::copy_file(moved,replaced_path);
    assert(!journal.durable_report_matches(exact));
    assert(!journal.validated_wal_cut());
    assert(read_bytes(replaced_path)==original && journal.ledger().size()==0);
  }
}

void test_wal_rechecks_recovered_and_appended_bytes() {
  TempDirectory temp;
  const auto path=temp.path/"exact.wal";
  const auto other=temp.path/"alternate.wal";
  {
    ExecutionIngressJournal journal(path,stream),alternate(other,stream);
    assert(journal.append(report(1,10,500)).ack==AckLevel::BusinessApplied);
    assert(alternate.append(report(1,10,900)).ack==AckLevel::BusinessApplied);
  }
  const auto replacement=read_bytes(other);
  ExecutionIngressJournal reopened(path,stream);
  assert(reopened.healthy() && reopened.validated_wal_cut());
  assert(reopened.append(report(2,11,501)).ack==AckLevel::BusinessApplied);
  const auto cut=reopened.validated_wal_cut();
  const auto bytes=read_bytes(path);
  assert(cut && cut->first==bytes.size() && bytes.size()==2*replacement.size());
  std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
  const auto write_at=[&](std::size_t offset,const std::uint8_t* data,std::size_t count) {
    file.seekp(static_cast<std::streamoff>(offset));
    file.write(reinterpret_cast<const char*>(data),static_cast<std::streamsize>(count));
    file.flush();
    assert(file && std::filesystem::file_size(path)==bytes.size());
  };
  // Replace an old frame with a different valid record on the same inode.
  write_at(0,replacement.data(),replacement.size());
  assert(!reopened.observed_wal_matches_disk(*cut) && !reopened.validated_wal_cut());
  write_at(0,bytes.data(),replacement.size());
  assert(reopened.validated_wal_cut()==cut);
  const auto changed=static_cast<std::uint8_t>(bytes.back()^1U);
  write_at(bytes.size()-1,&changed,1);
  assert(!reopened.observed_wal_matches_disk(*cut) && !reopened.validated_wal_cut());
  write_at(bytes.size()-1,&bytes.back(),1);
  assert(reopened.validated_wal_cut()==cut);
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
  const auto before=read_bytes(path);
  assert(recovered.durable_report_matches(report(1,10,500)));
  assert(recovered.validated_wal_cut() && read_bytes(path)==before);
  assert(recovered.ledger().size()==1);
}

void test_process_crash_after_durable_ack_replays_once() {
  TempDirectory temp;
  const auto path = temp.path / "crash.wal";
  const auto child = ::fork();
  assert(child >= 0);
  if (child == 0) {
    ExecutionIngressJournal journal(path, stream);
    const auto result = journal.commit_durable(report(1, 10, 500));
    if (result.status != IngressAppendStatus::DurableCommitted ||
        result.ack != AckLevel::DurableCommitted) {
      ::_exit(1);
    }
    ::raise(SIGKILL);
    ::_exit(2);
  }
  int status = 0;
  assert(::waitpid(child, &status, 0) == child);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.last_durable_sequence() == 10);
  assert(recovered.ledger().size() == 1);
  assert(recovered.append(report(1, 10, 500)).status ==
         IngressAppendStatus::Replay);
}

void test_non_economic_message_consumes_raw_sequence_and_replays() {
  TempDirectory temp;
  const auto path = temp.path / "mixed.wal";
  const auto informational = EventEnvelopeV1{2, 1, 7, 90, 11, 801, 701, 1};
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.append(report(3, 12, 502)).status ==
           IngressAppendStatus::SequenceGap);
    const auto classified = journal.append_non_economic(informational);
    assert(classified.status == IngressAppendStatus::ClassifiedNonEconomic);
    assert(classified.ack == AckLevel::BusinessApplied);
    assert(journal.ledger().size() == 1);
    auto reused_identity = report(2, 12, 502);
    assert(journal.append(reused_identity).status ==
           IngressAppendStatus::IdentityConflict);
    assert(journal.append(report(3, 12, 502)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.last_durable_sequence() == 12);
    assert(journal.last_classified_sequence() == 12);
    assert(journal.ledger().size() == 2);
  }
  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.last_durable_sequence() == 12);
  assert(recovered.last_classified_sequence() == 12);
  assert(recovered.ledger().size() == 2);
  assert(recovered.append_non_economic(informational).status ==
         IngressAppendStatus::Replay);
  assert(recovered.append(report(3, 12, 502)).status ==
         IngressAppendStatus::Replay);
  assert(recovered.ledger().size() == 2);
}

void test_strict_raw_trade_cannot_replay_informational_record() {
  TempDirectory temp;
  const auto path=temp.path/"strict-informational.wal";
  const EventEnvelopeV1 informational{2,1,7,90,11,801,701,1};
  const auto admit=[](const TradeReportV1&) { return true; };
  const auto assert_conflict=[&](ExecutionIngressJournal& journal) {
    assert(journal.healthy());
    const auto original=read_bytes(path);
    TradeReportV1 raw{};
    raw.envelope=informational;
    const auto result=journal.commit_raw_trade(raw);
    assert(result.status==IngressAppendStatus::IdentityConflict &&
           result.ack==AckLevel::TransportAccepted);
    ++raw.envelope.event_id;
    const auto different_id=journal.commit_raw_trade(raw);
    assert(different_id.status==IngressAppendStatus::OutOfOrder &&
           different_id.ack==AckLevel::TransportAccepted);
    assert(journal.append_non_economic(informational).status==
           IngressAppendStatus::Replay);
    assert(read_bytes(path)==original && journal.ledger().size()==0 &&
           journal.last_durable_sequence()==11 &&
           journal.last_classified_sequence()==11);
  };
  {
    ExecutionIngressJournal journal(path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},admit);
    assert(journal.enable_strict_trade_admission());
    assert(journal.append_non_economic(informational).status==
           IngressAppendStatus::ClassifiedNonEconomic);
    assert_conflict(journal);
  }
  ExecutionIngressJournal recovered(path,stream,{},
      gtrader::execution::IngressOpenMode::RecoverExisting,{},admit);
  assert_conflict(recovered);
}

void test_v1_trade_frame_remains_readable() {
  TempDirectory temp;
  const auto path = temp.path / "legacy.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  std::ifstream input(path, std::ios::binary);
  std::vector<std::uint8_t> frame((std::istreambuf_iterator<char>(input)),
                                  std::istreambuf_iterator<char>());
  assert(frame.size() == 160);
  frame.erase(frame.begin() + 18); // V1 has no record-kind byte.
  frame[7] = 159;
  frame[9] = 1;
  std::uint32_t crc = 0xffffffffU;
  for (std::size_t i = 0; i < frame.size() - 8; ++i) {
    crc ^= frame[i];
    for (int bit = 0; bit < 8; ++bit) {
      const auto mask = 0U - (crc & 1U);
      crc = (crc >> 1U) ^ (0xedb88320U & mask);
    }
  }
  crc = ~crc;
  for (int i = 0; i < 4; ++i) {
    frame[frame.size() - 8 + i] =
        static_cast<std::uint8_t>(crc >> (24 - i * 8));
  }
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(frame.data()),
                 static_cast<std::streamsize>(frame.size()));
  }
  {
    ExecutionIngressJournal recovered(path, stream);
    assert(recovered.healthy());
    assert(recovered.last_durable_sequence() == 10);
    assert(recovered.ledger().size() == 1);
    assert(recovered.append(report(1, 10, 500)).status ==
           IngressAppendStatus::Replay);
    const auto informational = EventEnvelopeV1{2, 1, 7, 90, 11, 801, 701, 1};
    assert(recovered.append_non_economic(informational).status ==
           IngressAppendStatus::ClassifiedNonEconomic);
    assert(recovered.append(report(3, 12, 502)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  ExecutionIngressJournal mixed(path, stream);
  assert(mixed.healthy());
  assert(mixed.last_durable_sequence() == 12);
  assert(mixed.ledger().size() == 2);
}

void test_business_apply_is_a_separate_acknowledgment_stage() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path / "ingress.wal", stream);
  const auto empty = journal.apply_committed();
  assert(empty.status == IngressAppendStatus::BusinessPending);
  assert(empty.ack == AckLevel::TransportAccepted);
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

void test_gap_backfill_budget_survives_restart() {
  TempDirectory temp;
  const auto path = temp.path / "gap.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.append(report(3, 12, 502)).status ==
           IngressAppendStatus::SequenceGap);
    assert(journal.gap_state().has_value());
    assert(journal.gap_state()->expected_sequence == 11);
    assert(journal.gap_state()->observed_sequence == 12);
    assert(journal.next_backfill_request(0) ==
           gtrader::execution::BackfillStatus::Wait);
    assert(journal.next_backfill_request(100) ==
           gtrader::execution::BackfillStatus::Request);
    assert(journal.gap_state()->attempts == 1);
  }
  {
    ExecutionIngressJournal recovered(path, stream);
    assert(recovered.healthy());
    assert(recovered.gap_state()->attempts == 1);
    assert(recovered.next_backfill_request(101) ==
           gtrader::execution::BackfillStatus::Wait);
    assert(recovered.next_backfill_request(105) ==
           gtrader::execution::BackfillStatus::Request);
    assert(recovered.next_backfill_request(110) ==
           gtrader::execution::BackfillStatus::Request);
    assert(recovered.next_backfill_request(115) ==
           gtrader::execution::BackfillStatus::Exhausted);
    assert(recovered.next_backfill_request(161) ==
           gtrader::execution::BackfillStatus::TimedOut);
    assert(recovered.append(report(3, 12, 502)).status ==
           IngressAppendStatus::SequenceGap);
    assert(recovered.append(report(2, 11, 501)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(!recovered.gap_state().has_value());
    assert(recovered.append(report(3, 12, 502)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  ExecutionIngressJournal complete(path, stream);
  assert(complete.healthy());
  assert(!complete.gap_state().has_value());
  assert(complete.ledger().size() == 3);
}

void test_corrupt_gap_state_fails_closed() {
  TempDirectory temp;
  const auto path = temp.path / "corrupt-gap.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.append(report(3, 12, 502)).status ==
           IngressAppendStatus::SequenceGap);
  }
  {
    std::fstream state(path.string() + ".gap",
                       std::ios::binary | std::ios::in | std::ios::out);
    state.seekp(-1, std::ios::end);
    state.put('x');
  }
  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::CorruptJournal);
}

void test_simulated_backfill_adapter_fills_missing_range() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path / "adapter.wal", stream);
  assert(journal.append(report(1, 10, 500)).status ==
         IngressAppendStatus::DurableCommitted);
  assert(journal.append(report(3, 12, 502)).status ==
         IngressAppendStatus::SequenceGap);
  struct Adapter : gtrader::execution::BackfillTransport {
    ExecutionIngressJournal& journal;
    explicit Adapter(ExecutionIngressJournal& value) : journal(value) {}
    bool request_range(const IngressStreamV1& key, std::uint64_t from,
                       std::uint64_t through) override {
      assert(key.epoch == stream.epoch);
      assert(from == 11 && through == 11);
      return journal.append(report(2, 11, 501)).status ==
             IngressAppendStatus::DurableCommitted;
    }
    void alert(const IngressStreamV1&, gtrader::execution::BackfillStatus) override {
      assert(false);
    }
  } adapter(journal);
  assert(journal.service_gap(adapter, 100) ==
         gtrader::execution::BackfillStatus::Request);
  assert(!journal.gap_state().has_value());
  assert(journal.append(report(3, 12, 502)).status ==
         IngressAppendStatus::DurableCommitted);
}

void test_backfill_transport_failure_and_exhaustion_alert() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path / "failed-adapter.wal", stream);
  assert(journal.append(report(1, 10, 500)).status ==
         IngressAppendStatus::DurableCommitted);
  assert(journal.append(report(3, 12, 502)).status ==
         IngressAppendStatus::SequenceGap);
  struct FailingAdapter : gtrader::execution::BackfillTransport {
    int requests{};
    int alerts{};
    bool request_range(const IngressStreamV1&, std::uint64_t,
                       std::uint64_t) override {
      ++requests;
      return false;
    }
    void alert(const IngressStreamV1&,
               gtrader::execution::BackfillStatus status) override {
      assert(status == gtrader::execution::BackfillStatus::TransportFailed ||
             status == gtrader::execution::BackfillStatus::Exhausted);
      ++alerts;
    }
  } adapter;
  for (auto time : {100U, 105U, 110U}) {
    assert(journal.service_gap(adapter, time) ==
           gtrader::execution::BackfillStatus::TransportFailed);
  }
  assert(journal.service_gap(adapter, 115) ==
         gtrader::execution::BackfillStatus::Exhausted);
  assert(adapter.requests == 3);
  assert(adapter.alerts == 4);
  assert(journal.last_durable_sequence() == 10);
  assert(journal.ledger().size() == 1);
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
    const char version[] = {0, 127};
    wal.write(version, sizeof(version));
  }

  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() ==
         JournalRecoveryStatus::UnsupportedVersion);
  assert(recovered.ledger().size() == 0);
}

void test_different_epoch_cannot_reuse_journal() {
  TempDirectory temp;
  const auto path = temp.path / "epoch.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  auto reconnect = stream;
  ++reconnect.epoch;
  ExecutionIngressJournal recovered(path, reconnect);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::CorruptJournal);
  assert(recovered.append(report(2, 11, 501)).status ==
         IngressAppendStatus::NotHealthy);
}

void test_open_failure_never_reports_durable_ack() {
  TempDirectory temp;
  ExecutionIngressJournal journal(temp.path, stream);
  assert(!journal.healthy());
  assert(journal.apply_committed().ack == AckLevel::TransportAccepted);
  const auto result = journal.append(report(1, 10, 500));
  assert(result.status == IngressAppendStatus::NotHealthy);
  assert(result.ack == AckLevel::TransportAccepted);
  assert(journal.last_durable_sequence() == 0);
}

void test_second_writer_is_rejected_until_first_closes() {
  TempDirectory temp;
  const auto path = temp.path / "single-writer.wal";
  {
    ExecutionIngressJournal first(path, stream);
    assert(first.healthy());
    ExecutionIngressJournal second(path, stream);
    assert(!second.healthy());
    assert(second.recovery_status() == JournalRecoveryStatus::WriterBusy);
    assert(second.append(report(1, 10, 500)).ack ==
           AckLevel::TransportAccepted);
    assert(first.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.ledger().size() == 1);
}

void test_file_size_limit_never_acknowledges_partial_frame() {
  TempDirectory temp;
  const auto path = temp.path / "limited.wal";
  const auto child = ::fork();
  assert(child >= 0);
  if (child == 0) {
    ::signal(SIGXFSZ, SIG_IGN);
    const rlimit limit{32, 32};
    if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) ::_exit(1);
    ExecutionIngressJournal journal(path, stream);
    const auto result = journal.append(report(1, 10, 500));
    if (result.status != IngressAppendStatus::IoError ||
        result.ack != AckLevel::TransportAccepted || journal.healthy()) {
      ::_exit(2);
    }
    ::_exit(0);
  }
  int status = 0;
  assert(::waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  ExecutionIngressJournal recovered(path, stream);
  assert(recovered.healthy());
  assert(recovered.recovery_status() ==
         JournalRecoveryStatus::RecoveredTornTail);
  assert(recovered.last_durable_sequence() == 0);
  assert(recovered.ledger().size() == 0);
}

void test_injected_sync_failure_never_acknowledges_durable_commit() {
  TempDirectory temp;
  const auto path = temp.path / "sync-failure.wal";
  int sync_calls = 0;
  ExecutionIngressJournal journal(path, stream, [&](int) {
    ++sync_calls;
    return -1;
  });
  assert(journal.healthy());
  const auto result = journal.commit_durable(report(1, 10, 500));
  assert(sync_calls == 1);
  assert(result.status == IngressAppendStatus::IoError);
  assert(result.ack == AckLevel::TransportAccepted);
  assert(!journal.healthy());
  assert(journal.ledger().size() == 0);
}

void test_replaced_wal_path_never_acknowledges_durable_commit() {
  TempDirectory temp;
  const auto path = temp.path / "replaced.wal";
  ExecutionIngressJournal journal(path, stream);
  assert(journal.healthy());
  std::filesystem::rename(path, temp.path / "old.wal");
  const auto result = journal.commit_durable(report(1, 10, 500));
  assert(result.status == IngressAppendStatus::IoError);
  assert(result.ack == AckLevel::TransportAccepted);
  assert(!journal.healthy());
  assert(journal.ledger().size() == 0);
  assert(std::filesystem::file_size(temp.path / "old.wal") == 0);
}

void test_path_replacement_during_sync_never_acknowledges_commit() {
  TempDirectory temp;
  const auto path = temp.path / "during-sync.wal";
  int sync_calls = 0;
  ExecutionIngressJournal journal(path, stream, [&](int) {
    ++sync_calls;
    std::filesystem::rename(path, temp.path / "old.wal");
    return 0;
  });
  const auto result = journal.commit_durable(report(1, 10, 500));
  assert(sync_calls == 1);
  assert(result.status == IngressAppendStatus::IoError);
  assert(result.ack == AckLevel::TransportAccepted);
  assert(!journal.healthy());
  assert(journal.ledger().size() == 0);
}

void test_durable_business_conflict_is_inspectable_after_restart() {
  TempDirectory temp;
  const auto path = temp.path / "conflict.wal";
  const auto quarantine_path = std::filesystem::path(path.string() + ".quarantine");
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    const auto committed = journal.commit_durable(report(2, 11, 500));
    assert(committed.ack == AckLevel::DurableCommitted);
    const auto failed = journal.apply_committed();
    assert(failed.status == IngressAppendStatus::ExecutionConflict);
    assert(journal.quarantined_report().has_value());
    assert(journal.quarantined_report()->envelope.event_id == 2);
    assert(journal.quarantine_reason() == gtrader::execution::AppendStatus::ExecutionConflict);
    assert(std::filesystem::file_size(quarantine_path) == 36);
  }
  const auto marker_size = std::filesystem::file_size(quarantine_path);
  for (int attempt = 0; attempt < 3; ++attempt) {
    ExecutionIngressJournal recovered(path, stream);
    assert(!recovered.healthy());
    assert(recovered.recovery_status() == JournalRecoveryStatus::BusinessConflict);
    assert(recovered.quarantined_report().has_value());
    assert(recovered.quarantined_report()->envelope.event_id == 2);
    assert(recovered.quarantine_reason() == gtrader::execution::AppendStatus::ExecutionConflict);
    assert(recovered.ledger().size() == 1);
    assert(recovered.append(report(3, 12, 502)).status == IngressAppendStatus::NotHealthy);
    assert(std::filesystem::file_size(quarantine_path) == marker_size);
  }
}

void test_stale_quarantine_marker_fails_closed() {
  TempDirectory temp;
  const auto path = temp.path / "stale.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
  }
  std::ofstream marker(path.string() + ".quarantine", std::ios::binary);
  marker << "stale";
  marker.close();
  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::CorruptJournal);
}

void test_restart_creates_quarantine_after_committed_conflict() {
  TempDirectory temp;
  const auto path = temp.path / "pending-conflict.wal";
  const auto quarantine_path = path.string() + ".quarantine";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.commit_durable(report(2, 11, 500)).ack ==
           AckLevel::DurableCommitted);
    assert(!std::filesystem::exists(quarantine_path));
  }
  ExecutionIngressJournal recovered(path, stream);
  assert(!recovered.healthy());
  assert(recovered.recovery_status() == JournalRecoveryStatus::BusinessConflict);
  assert(recovered.quarantine_reason() ==
         gtrader::execution::AppendStatus::ExecutionConflict);
  assert(std::filesystem::file_size(quarantine_path) == 36);
}

void test_operator_prepares_corrected_replay_without_changing_source() {
  TempDirectory temp;
  const auto path = temp.path / "source.wal";
  const auto candidate = temp.path / "candidate.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.commit_durable(report(2, 11, 500)).ack ==
           AckLevel::DurableCommitted);
    assert(journal.apply_committed().status ==
           IngressAppendStatus::ExecutionConflict);
  }
  const auto source_size = std::filesystem::file_size(path);
  ExecutionIngressJournal quarantined(path, stream);
  assert(!quarantined.healthy());
  assert(quarantined.prepare_repair_candidate(report(99, 11, 501), candidate) ==
         gtrader::execution::RepairStatus::InvalidCorrection);
  assert(!std::filesystem::exists(candidate));
  auto correction = report(2, 11, 501);
  assert(quarantined.prepare_repair_candidate(correction, candidate) ==
         gtrader::execution::RepairStatus::Prepared);
  assert(std::filesystem::file_size(path) == source_size);
  assert(std::filesystem::exists(path.string() + ".quarantine"));
  ExecutionIngressJournal repaired(candidate, stream);
  assert(repaired.healthy());
  assert(repaired.ledger().size() == 2);
  assert(repaired.last_durable_sequence() == 11);
  assert(repaired.append(report(3, 12, 502)).status ==
         IngressAppendStatus::DurableCommitted);
  assert(quarantined.prepare_repair_candidate(correction, candidate) ==
         gtrader::execution::RepairStatus::IoError);
}

void test_repair_rejects_changed_quarantined_source() {
  TempDirectory temp;
  const auto path = temp.path / "changed-source.wal";
  const auto candidate = temp.path / "candidate.wal";
  {
    ExecutionIngressJournal journal(path, stream);
    assert(journal.append(report(1, 10, 500)).status ==
           IngressAppendStatus::DurableCommitted);
    assert(journal.commit_durable(report(2, 11, 500)).ack ==
           AckLevel::DurableCommitted);
    assert(journal.apply_committed().status ==
           IngressAppendStatus::ExecutionConflict);
  }
  ExecutionIngressJournal quarantined(path, stream);
  assert(!quarantined.healthy());
  {
    std::fstream wal(path, std::ios::binary | std::ios::in | std::ios::out);
    wal.seekp(-9, std::ios::end);
    wal.put('x');
  }
  assert(quarantined.prepare_repair_candidate(report(2, 11, 501), candidate) ==
         gtrader::execution::RepairStatus::IoError);
  assert(!std::filesystem::exists(candidate));
}

void test_recovery_mode_never_creates_missing_wal() {
  TempDirectory temp;
  const auto path=temp.path/"missing.wal";
  ExecutionIngressJournal missing(path,stream,{},
      gtrader::execution::IngressOpenMode::RecoverExisting);
  assert(!missing.healthy());
  assert(!std::filesystem::exists(path));
  { std::ofstream existing(path,std::ios::binary); }
  ExecutionIngressJournal recovered(path,stream,{},
      gtrader::execution::IngressOpenMode::RecoverExisting);
  assert(recovered.healthy());
}

void test_raw_correction_shares_trade_sequence_watermark() {
  using namespace gtrader::execution;
  TempDirectory temp;
  const auto path=temp.path/"mixed.wal";
  ExecutionCorrectionV2 reverse{
      2,1,7,90,42,11,900,1,{1,7,4001,500},0,1,
      CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,42,2};
  reverse.target_source_key={1,90,7,42,1};
  {
    ExecutionIngressJournal journal(path,stream);
    assert(journal.append(report(1,10,500)).ack==AckLevel::BusinessApplied);
    auto gap=reverse;
    gap.producer_sequence=12;
    assert(journal.commit_raw_correction(gap).status==
           IngressAppendStatus::SequenceGap);
    assert(journal.last_durable_sequence()==10);
    const auto committed=journal.commit_raw_correction(reverse);
    assert(committed.status==IngressAppendStatus::DurableCommitted);
    assert(committed.ack==AckLevel::DurableCommitted);
    assert(journal.last_durable_sequence()==11);
    assert(journal.last_classified_sequence()==10);
    assert(journal.raw_corrections().size()==1);
    assert(journal.append(report(4,11,503)).status==
           IngressAppendStatus::OutOfOrder);
    assert(journal.commit_raw_correction(reverse).status==
           IngressAppendStatus::Replay);
    auto conflict=reverse;
    conflict.correction_id=901;
    assert(journal.commit_raw_correction(conflict).status==
           IngressAppendStatus::IdentityConflict);
    assert(journal.append(report(3,12,501)).ack==AckLevel::BusinessApplied);
    assert(journal.last_classified_sequence()==10);
  }
  {
    ExecutionIngressJournal recovered(path,stream);
    assert(recovered.healthy());
    assert(recovered.last_durable_sequence()==12);
    assert(recovered.last_classified_sequence()==10);
    assert(recovered.ledger().size()==2);
    assert(recovered.raw_corrections().size()==1);
    assert(recovered.raw_corrections()[0].tie()==reverse.tie());
    assert(recovered.commit_raw_correction(reverse).status==
           IngressAppendStatus::Replay);
  }
  const auto corrupt_path=temp.path/"corrupt-v3.wal";
  std::filesystem::copy_file(path,corrupt_path);
  {
    std::fstream corrupt(corrupt_path,std::ios::in|std::ios::out|
                                     std::ios::binary);
    corrupt.seekp(160+35);
    corrupt.put('x');
  }
  {
    ExecutionIngressJournal corrupt(corrupt_path,stream);
    assert(!corrupt.healthy());
    assert(corrupt.recovery_status()==JournalRecoveryStatus::CorruptJournal);
  }
  const auto torn_path=temp.path/"torn-after-v3.wal";
  std::filesystem::copy_file(path,torn_path);
  std::filesystem::resize_file(torn_path,
                               std::filesystem::file_size(torn_path)-4);
  {
    ExecutionIngressJournal torn(torn_path,stream);
    assert(torn.healthy());
    assert(torn.recovery_status()==JournalRecoveryStatus::RecoveredTornTail);
    assert(torn.last_durable_sequence()==11);
    assert(torn.raw_corrections().size()==1);
  }
  const auto early_path=temp.path/"correction-first.wal";
  {
    ExecutionIngressJournal journal(early_path,stream);
    auto early=reverse;
    early.producer_sequence=10;
    assert(journal.commit_raw_correction(early).ack==
           AckLevel::DurableCommitted);
    assert(journal.append(report(1,11,500)).ack==AckLevel::BusinessApplied);
    assert(journal.last_classified_sequence()==0);
  }
  {
    ExecutionIngressJournal recovered(early_path,stream);
    assert(recovered.healthy());
    assert(recovered.last_classified_sequence()==0);
  }
  const auto uncertain_path=temp.path/"uncertain-v3.wal";
  {
    bool fail=false;
    ExecutionIngressJournal journal(uncertain_path,stream,[&](int) {
      if (fail) { fail=false; return -1; }
      return 0;
    });
    assert(journal.append(report(1,10,500)).ack==AckLevel::BusinessApplied);
    fail=true;
    const auto uncertain=journal.commit_raw_correction(reverse);
    assert(uncertain.status==IngressAppendStatus::IoError);
    assert(uncertain.ack==AckLevel::TransportAccepted);
    assert(!journal.healthy());
  }
  {
    ExecutionIngressJournal recovered(uncertain_path,stream);
    assert(recovered.healthy());
    assert(recovered.raw_corrections().size()==1);
    assert(recovered.commit_raw_correction(reverse).status==
           IngressAppendStatus::Replay);
  }
}

void test_unclassified_raw_blocks_fact_replay_until_marked() {
  TempDirectory temp;
  const auto path=temp.path/"raw-first.gtw";
  const auto first=report(301,1,901);
  {
    ExecutionIngressJournal journal(path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return false; });
    assert(journal.healthy());
    assert(journal.commit_durable(first).status==
           IngressAppendStatus::AdmissionUnavailable &&
           read_bytes(path).empty());
    const auto raw=journal.commit_raw_trade(first);
    assert(raw.status==IngressAppendStatus::RawDurable &&
           raw.ack==AckLevel::DurableCommitted);
    assert(journal.ledger().snapshot().empty() &&
           journal.last_durable_sequence()==1 &&
           journal.last_classified_sequence()==0 &&
           !journal.validated_complete_prefix_cut());
    assert(journal.unclassified_raw_report() &&
           journal.unclassified_raw_report()->execution_id==901);
    assert(journal.validated_unclassified_raw_cut());
    const auto raw_bytes=read_bytes(path);
    assert(journal.commit_raw_trade(first).status==
           IngressAppendStatus::RawDurable &&
           read_bytes(path)==raw_bytes);
    auto changed=first;
    changed.execution_id=902;
    assert(journal.commit_raw_trade(changed).status==
           IngressAppendStatus::BusinessPending &&
           read_bytes(path)==raw_bytes);
    assert(journal.commit_raw_trade(report(302,2,902)).status==
           IngressAppendStatus::BusinessPending);
    assert(journal.classify_raw_trade().status==
           IngressAppendStatus::AdmissionUnavailable);
    assert(!journal.healthy() &&
           journal.commit_raw_trade(report(302,2,902)).status==
               IngressAppendStatus::NotHealthy);
  }
  {
    ExecutionIngressJournal recovered(path,stream);
    assert(!recovered.healthy() &&
           recovered.recovery_status()==
               JournalRecoveryStatus::UnclassifiedRaw &&
           recovered.unclassified_raw_report() &&
           recovered.unclassified_raw_report()->execution_id==901 &&
           recovered.ledger().snapshot().empty() &&
           !recovered.validated_complete_prefix_cut() &&
           !recovered.validated_classified_prefix_cut(1));
    const auto raw_cut=recovered.validated_unclassified_raw_cut();
    assert(raw_cut && raw_cut->event_id==301 && raw_cut->sequence==1 &&
           raw_cut->byte_size==read_bytes(path).size() &&
           raw_cut->file.device && raw_cut->file.inode);
    const auto original=read_bytes(path);
    auto changed=original;
    changed[32]^=1;
    {
      std::ofstream output(path,std::ios::binary|std::ios::trunc);
      output.write(reinterpret_cast<const char*>(changed.data()),
                   static_cast<std::streamsize>(changed.size()));
    }
    assert(!recovered.validated_unclassified_raw_cut());
    {
      std::ofstream output(path,std::ios::binary|std::ios::trunc);
      output.write(reinterpret_cast<const char*>(original.data()),
                   static_cast<std::streamsize>(original.size()));
    }
    assert(recovered.validated_unclassified_raw_cut());
    const auto replacement=temp.path/"replacement.gtw";
    {
      std::ofstream duplicate(replacement,std::ios::binary);
      duplicate.write(reinterpret_cast<const char*>(original.data()),
                      static_cast<std::streamsize>(original.size()));
    }
    std::filesystem::rename(replacement,path);
    assert(!recovered.validated_unclassified_raw_cut());
  }
}

void test_pending_reconciliation_rechecks_wal_after_each_locked_verifier() {
  TempDirectory temp;
  const auto first=report(351,1,951);
  auto repriced=first;
  ++repriced.price_ticks;
  const auto replacement_path=temp.path/"replacement.gtw";
  {
    ExecutionIngressJournal replacement(replacement_path,stream);
    assert(replacement.append(repriced).ack==AckLevel::BusinessApplied);
  }
  const auto replacement=read_bytes(replacement_path);
  for (const unsigned rewrite_at:{2U,3U}) {
    const auto path=temp.path/("callback-"+std::to_string(rewrite_at)+".gtw");
    {
      ExecutionIngressJournal writer(path,stream);
      assert(writer.append(first).ack==AckLevel::BusinessApplied);
    }
    {
      ExecutionIngressJournal writer(path,stream,{},
          gtrader::execution::IngressOpenMode::RecoverExisting,{},
          [](const TradeReportV1&) { return true; });
      assert(writer.commit_raw_trade(report(352,2,952)).status==
             IngressAppendStatus::RawDurable);
    }
    const auto initial_size=std::filesystem::file_size(path);
    unsigned calls{};
    ExecutionIngressJournal pending(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},
        [&](const TradeReportV1&,const IngressReconciliationWitnessV1&) {
          if (++calls==rewrite_at) {
            std::fstream output(path,std::ios::binary|std::ios::in|std::ios::out);
            output.write(reinterpret_cast<const char*>(replacement.data()),
                         static_cast<std::streamsize>(replacement.size()));
            output.close();
            assert(output);
          }
          return true;
        });
    const auto cut=pending.validated_unclassified_raw_cut();
    assert(cut);
    const auto result=pending.reconcile_unclassified_raw({1,*cut,{1}});
    assert(calls==rewrite_at);
    assert(result.status==IngressAppendStatus::AdmissionUnavailable &&
           pending.ledger().snapshot().empty());
    const auto final_size=std::filesystem::file_size(path);
    assert(rewrite_at==2 ? final_size==initial_size : final_size>initial_size);
  }
}

void test_strict_policy_wal_validation() {
  TempDirectory temp;
  using gtrader::execution::IngressOpenMode;
  const auto path=temp.path/"policy.gtw";
  const auto admit=[](const TradeReportV1&) { return true; };
  gtrader::execution::IngressFileIdentityV1 identity{};
  {
    ExecutionIngressJournal interrupted(path,stream,[](int) {
      errno=EIO;
      return -1;
    },IngressOpenMode::CreateIfMissing,{},admit);
    assert(interrupted.validated_empty_source_cut());
    identity=*interrupted.file_identity();
    assert(!interrupted.enable_strict_trade_admission());
    assert(!interrupted.healthy() && !interrupted.validated_empty_source_cut());
  }
  const auto policy=read_bytes(path);
  assert(!policy.empty());
  {
    ExecutionIngressJournal reopened(path,stream);
    assert(reopened.validated_empty_source_cut());
    assert(reopened.append(report(1,1,1)).status==
           IngressAppendStatus::AdmissionUnavailable);
    assert(read_bytes(path)==policy);
  }
  {
    auto wrong=stream;
    ++wrong.producer_id;
    ExecutionIngressJournal reopened(path,wrong);
    assert(!reopened.healthy());
    assert(!ExecutionIngressJournal::observed_raw_corrections(
        path,wrong,identity));
    assert(read_bytes(path)==policy);
  }
  const auto legacy_path=temp.path/"legacy.gtw";
  const auto first=report(1,1,1);
  {
    ExecutionIngressJournal legacy(legacy_path,stream);
    assert(legacy.append(first).ack==AckLevel::BusinessApplied);
  }
  const auto legacy=read_bytes(legacy_path);
  {
    std::ofstream output(path,std::ios::binary|std::ios::app);
    output.write(reinterpret_cast<const char*>(legacy.data()),legacy.size());
  }
  ExecutionIngressJournal forged(path,stream,{},IngressOpenMode::RecoverExisting,
                                 identity,admit);
  assert(!forged.healthy() && forged.ledger().snapshot().empty());
  assert(!ExecutionIngressJournal::observed_raw_corrections(
      path,stream,identity,{},admit,&first));
}

void test_strict_policy_recovery_rechecks_reconciliation_after_sync() {
  TempDirectory temp;
  using gtrader::execution::IngressOpenMode;
  const auto path=temp.path/"reconciled-policy.gtw";
  const auto deny=[](const TradeReportV1&) { return false; };
  bool eligible=true;
  const auto verifier=[&](const TradeReportV1&,
                          const IngressReconciliationWitnessV1&) {
    return eligible;
  };
  {
    ExecutionIngressJournal writer(path,stream,{},IngressOpenMode::CreateIfMissing,
                                    {},deny,verifier);
    assert(writer.enable_strict_trade_admission() &&
           writer.commit_raw_trade(report(1,1,1)).status==
               IngressAppendStatus::RawDurable);
  }
  {
    ExecutionIngressJournal pending(path,stream,{},
        IngressOpenMode::RecoverExisting,{},{},verifier);
    const auto cut=pending.validated_unclassified_raw_cut();
    assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
                      IngressAppendStatus::ReconciliationCommitted);
  }
  {
    ExecutionIngressJournal recovered(path,stream,{},
        IngressOpenMode::RecoverExisting,{},deny,verifier);
    assert(recovered.healthy() && recovered.recovered_via_reconciliation(1));
    const auto first=report(1,1,1);
    assert(ExecutionIngressJournal::observed_raw_corrections(
        path,stream,*recovered.file_identity(),verifier,deny,&first));
  }
  ExecutionIngressJournal reopened(path,stream,
      [&](int) { eligible=false; return 0; },
      IngressOpenMode::RecoverExisting,{},deny,verifier);
  assert(reopened.recovery_status()==JournalRecoveryStatus::SourceMismatch &&
         reopened.ledger().snapshot().empty() &&
         !reopened.validated_complete_prefix_cut());
}

void test_reopened_strict_source_cannot_fall_back_to_legacy_admission() {
  TempDirectory temp;
  using gtrader::execution::IngressOpenMode;
  for (const bool mixed:{false,true}) {
    const auto path=temp.path/(mixed ? "mixed.gtw" : "strict.gtw");
    const auto legacy=report(361,1,961);
    const auto historical=report(362,mixed ? 2 : 1,962);
    const auto next=report(363,mixed ? 3 : 2,963);
    if (mixed) {
      ExecutionIngressJournal writer(path,stream);
      assert(writer.append(legacy).ack==AckLevel::BusinessApplied);
    }
    const auto admit=[&](const TradeReportV1& item) {
      return item.execution_id==legacy.execution_id ||
             item.execution_id==next.execution_id;
    };
    const auto verify=[&](const TradeReportV1& item,
                          const IngressReconciliationWitnessV1& witness) {
      return item.execution_id==historical.execution_id &&
             witness.authority_bytes==std::vector<std::uint8_t>{1};
    };
    gtrader::execution::IngressFileIdentityV1 identity{};
    {
      ExecutionIngressJournal writer(path,stream,{},IngressOpenMode::CreateIfMissing,
                                      {},admit);
      assert(writer.healthy() &&
             writer.commit_raw_trade(historical).status==IngressAppendStatus::RawDurable);
      identity=*writer.file_identity();
    }
    {
      ExecutionIngressJournal pending(path,stream,{},IngressOpenMode::RecoverExisting,
                                       {},{},verify);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
                    IngressAppendStatus::ReconciliationCommitted);
    }
    const auto committed=read_bytes(path);
    assert(ExecutionIngressJournal::observed_raw_corrections(
        path,stream,identity,verify,{},&historical).has_value()==!mixed);
    assert(ExecutionIngressJournal::observed_raw_corrections(
        path,stream,identity,verify,admit,&historical));
    const auto deny=[](const TradeReportV1&) { return false; };
    assert(ExecutionIngressJournal::observed_raw_corrections(
        path,stream,identity,verify,deny,&historical).has_value()==!mixed);
    {
      ExecutionIngressJournal witness_only(path,stream,{},
          IngressOpenMode::RecoverExisting,{}, {},verify);
      if (mixed) {
        assert(!witness_only.healthy() &&
               witness_only.recovery_status()==JournalRecoveryStatus::SourceMismatch &&
               witness_only.ledger().snapshot().empty() &&
               !witness_only.validated_complete_prefix_cut());
      } else {
        assert(witness_only.healthy() && witness_only.ledger().size()==1);
        const auto result=witness_only.append(next);
        assert(result.status==IngressAppendStatus::AdmissionUnavailable &&
               result.ack==AckLevel::TransportAccepted);
      }
      assert(read_bytes(path)==committed);
    }
    {
      ExecutionIngressJournal authorized(path,stream,{},
          IngressOpenMode::RecoverExisting,{},admit,verify);
      assert(authorized.healthy() &&
             authorized.ledger().size()==(mixed ? 2U : 1U));
      assert(authorized.commit_raw_trade(next).status==IngressAppendStatus::RawDurable &&
             authorized.classify_raw_trade().ack==AckLevel::BusinessApplied);
    }
  }
}

void test_historical_v7_requires_durable_reconciliation_witness() {
  TempDirectory temp;
  const auto path=temp.path/"reconciled.gtw";
  const auto first=report(351,1,951);
  {
    ExecutionIngressJournal journal(path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return false; });
    assert(journal.healthy());
    assert(journal.commit_raw_trade(first).status==
           IngressAppendStatus::RawDurable);
  }
  const auto raw_bytes=read_bytes(path);
  IngressReconciliationWitnessV1 witness{};
  {
    ExecutionIngressJournal pending(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting);
    assert(!pending.healthy() &&
           pending.recovery_status()==JournalRecoveryStatus::UnclassifiedRaw);
    witness.raw=*pending.validated_unclassified_raw_cut();
    witness.authority_bytes={0x47,0x52,0x4f,0x32};
    assert(pending.reconcile_unclassified_raw(witness).status==
           IngressAppendStatus::AdmissionUnavailable);
    assert(read_bytes(path)==raw_bytes && pending.ledger().snapshot().empty());
  }
  const auto verifies=[](const TradeReportV1& candidate,
                         const IngressReconciliationWitnessV1& evidence) {
    return candidate.execution_id==951 &&
           evidence.authority_bytes==
               std::vector<std::uint8_t>({0x47,0x52,0x4f,0x32});
  };
  {
    ExecutionIngressJournal pending(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(!pending.healthy() &&
           pending.recovery_status()==JournalRecoveryStatus::UnclassifiedRaw);
    auto wrong_cut=witness;
    wrong_cut.raw.prefix_crc32^=1;
    assert(pending.reconcile_unclassified_raw(wrong_cut).status==
           IngressAppendStatus::AdmissionUnavailable &&
           read_bytes(path)==raw_bytes);
    auto wrong_authority=witness;
    wrong_authority.authority_bytes[0]^=1;
    assert(pending.reconcile_unclassified_raw(wrong_authority).status==
           IngressAppendStatus::AdmissionUnavailable &&
           read_bytes(path)==raw_bytes);
    assert(pending.reconcile_unclassified_raw(witness).status==
           IngressAppendStatus::ReconciliationCommitted);
    assert(!pending.healthy() && pending.ledger().snapshot().empty() &&
           read_bytes(path).size()>raw_bytes.size());
  }
  {
    ExecutionIngressJournal missing_verifier(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting);
    assert(!missing_verifier.healthy() &&
           missing_verifier.ledger().snapshot().empty());
  }
  {
    ExecutionIngressJournal recovered(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(recovered.healthy() && recovered.ledger().snapshot().size()==1 &&
           recovered.validated_complete_prefix_cut());
  }
  const auto marked_bytes=read_bytes(path);
  assert(!gtrader::execution::ExecutionIngressJournal::
      observed_raw_corrections(path,stream,witness.raw.file));
  const auto observed=gtrader::execution::ExecutionIngressJournal::
      observed_raw_corrections(path,stream,witness.raw.file,verifies);
  assert(observed && observed->empty());
  {
    ExecutionIngressJournal denied(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},
        [](const TradeReportV1&,
           const IngressReconciliationWitnessV1&) { return false; });
    assert(!denied.healthy() &&
           denied.recovery_status()==JournalRecoveryStatus::SourceMismatch &&
           denied.ledger().snapshot().empty() &&
           read_bytes(path)==marked_bytes);
  }
  const auto torn_path=temp.path/"torn-reconciled.gtw";
  std::filesystem::copy_file(path,torn_path);
  std::filesystem::resize_file(torn_path,marked_bytes.size()-1);
  {
    ExecutionIngressJournal torn(torn_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(!torn.healthy() &&
           torn.recovery_status()==JournalRecoveryStatus::UnclassifiedRaw &&
           torn.ledger().snapshot().empty() &&
           read_bytes(torn_path)==raw_bytes);
  }
  const auto corrupt_path=temp.path/"corrupt-reconciled.gtw";
  std::filesystem::copy_file(path,corrupt_path);
  {
    std::fstream output(corrupt_path,
        std::ios::binary|std::ios::in|std::ios::out);
    output.seekp(static_cast<std::streamoff>(raw_bytes.size()+30));
    const char changed=0x5a;
    output.write(&changed,1);
  }
  {
    ExecutionIngressJournal corrupt(corrupt_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(!corrupt.healthy() &&
           corrupt.recovery_status()==JournalRecoveryStatus::CorruptJournal &&
           corrupt.ledger().snapshot().empty());
  }
  const auto uncertain_path=temp.path/"uncertain-reconciled.gtw";
  {
    ExecutionIngressJournal raw(uncertain_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return false; });
    assert(raw.commit_raw_trade(first).status==IngressAppendStatus::RawDurable);
  }
  {
    ExecutionIngressJournal pending(uncertain_path,stream,
        [](int) { return -1; },
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(!pending.healthy() && pending.unclassified_raw_report());
    IngressReconciliationWitnessV1 uncertain{1,
        *pending.validated_unclassified_raw_cut(),
        {0x47,0x52,0x4f,0x32}};
    assert(pending.reconcile_unclassified_raw(uncertain).status==
           IngressAppendStatus::IoError &&
           pending.ledger().snapshot().empty());
  }
  {
    ExecutionIngressJournal recovered(uncertain_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(recovered.healthy() && recovered.ledger().snapshot().size()==1);
  }
  const auto crash_path=temp.path/"crashed-after-v9-sync.gtw";
  {
    ExecutionIngressJournal raw(crash_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return false; });
    assert(raw.commit_raw_trade(first).status==IngressAppendStatus::RawDurable);
  }
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    bool marker_written=false;
    ExecutionIngressJournal pending(crash_path,stream,
        [&](int) {
          marker_written=true;
          return 0;
        },
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},
        [&](const TradeReportV1& candidate,
            const IngressReconciliationWitnessV1& evidence) {
          if (!verifies(candidate,evidence)) return false;
          // After the sync hook, this verifier runs only after the journal's
          // fsync and WAL recheck have both succeeded.
          if (marker_written) {
            ::kill(::getpid(),SIGKILL);
            ::_exit(2);
          }
          return true;
        });
    const auto cut=pending.validated_unclassified_raw_cut();
    if (!cut) ::_exit(3);
    const IngressReconciliationWitnessV1 crash_witness{1,*cut,
        witness.authority_bytes};
    (void)pending.reconcile_unclassified_raw(crash_witness);
    ::_exit(4);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child &&
         WIFSIGNALED(child_status) && WTERMSIG(child_status)==SIGKILL);
  const auto crashed_bytes=read_bytes(crash_path);
  assert(crashed_bytes.size()>raw_bytes.size());
  {
    ExecutionIngressJournal rejected(crash_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting);
    assert(!rejected.healthy() && rejected.ledger().snapshot().empty() &&
           !rejected.validated_complete_prefix_cut() &&
           read_bytes(crash_path)==crashed_bytes);
  }
  for (int restart=0;restart<2;++restart) {
    ExecutionIngressJournal recovered(crash_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},verifies);
    assert(recovered.healthy());
    const auto facts=recovered.ledger().snapshot();
    const auto cut=recovered.validated_complete_prefix_cut();
    assert(facts.size()==1 &&
           facts.front().execution_id==first.execution_id &&
           facts.front().envelope.event_id==first.envelope.event_id &&
           cut && cut->sequence==first.envelope.producer_sequence &&
           cut->byte_size==crashed_bytes.size() &&
           read_bytes(crash_path)==crashed_bytes);
  }
  {
    using namespace gtrader::execution;
    bool authority_valid=true;
    ExecutionIngressJournal recovered(path,stream,{},
        IngressOpenMode::RecoverExisting,{}, {},
        [&](const TradeReportV1& candidate,
            const IngressReconciliationWitnessV1& evidence) {
          return authority_valid && verifies(candidate,evidence);
        });
    ExecutionCorrectionV2 reverse{
        352,1,7,90,42,2,952,351,{1,7,4001,951},0,1,
        CorrectionKindV2::Reverse};
    reverse.source_key={1,90,7,42,352};
    reverse.target_source_key={1,90,7,42,351};
    DurableCorrectionJournalV2 logical(temp.path/"reconciled.gtc");
    assert(recovered.healthy() &&
           recovered.commit_raw_correction(reverse).ack==
               AckLevel::DurableCommitted &&
           logical.commit(reverse)==CorrectionStatusV2::DurableCommitted);
    assert(recovered.classify_raw_correction(reverse,logical)==
           RawCorrectionClassificationStatusV1::Classified);
    assert(recovered.validated_raw_correction_cut(reverse) &&
           recovered.validated_classification_cut(reverse));
    authority_valid=false;
    assert(!recovered.validated_raw_correction_cut(reverse) &&
           !recovered.validated_classification_cut(reverse));
  }
  bool replaced{};
  const auto replacement=temp.path/"replaced-during-verify.gtw";
  {
    ExecutionIngressJournal raced(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{}, {},
        [&](const TradeReportV1& candidate,
            const IngressReconciliationWitnessV1& evidence) {
          if (!replaced) {
            std::filesystem::copy_file(path,replacement);
            std::filesystem::rename(replacement,path);
            replaced=true;
          }
          return verifies(candidate,evidence);
        });
    assert(replaced && !raced.healthy() &&
           raced.ledger().snapshot().empty());
  }
}

void test_marked_raw_requires_strict_recovery_authority() {
  TempDirectory temp;
  const auto path=temp.path/"marked.gtw";
  const auto first=report(401,1,1001);
  {
    ExecutionIngressJournal journal(path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.healthy());
    assert(journal.commit_raw_trade(first).status==
           IngressAppendStatus::RawDurable);
    assert(journal.classify_raw_trade().status==
           IngressAppendStatus::BusinessApplied);
    assert(journal.ledger().snapshot().size()==1 &&
           journal.validated_complete_prefix_cut());
    const auto marked_bytes=read_bytes(path);
    assert(journal.commit_raw_trade(first).status==
           IngressAppendStatus::Replay && read_bytes(path)==marked_bytes);
    auto changed=first;
    ++changed.execution_id;
    assert(journal.commit_raw_trade(changed).status==
           IngressAppendStatus::IdentityConflict &&
           read_bytes(path)==marked_bytes);
  }
  {
    ExecutionIngressJournal legacy(path,stream);
    assert(!legacy.healthy() && legacy.ledger().snapshot().empty());
  }
  {
    ExecutionIngressJournal denied(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return false; });
    assert(!denied.healthy() && denied.ledger().snapshot().empty());
  }
  {
    bool authority_current=true;
    ExecutionIngressJournal allowed(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [&](const TradeReportV1&) { return authority_current; });
    assert(allowed.healthy() && allowed.ledger().snapshot().size()==1 &&
           allowed.validated_complete_prefix_cut());
    const auto marked_bytes=read_bytes(path);
    authority_current=false;
    const auto revoked_replay=allowed.commit_raw_trade(first);
    assert(revoked_replay.status==IngressAppendStatus::AdmissionUnavailable &&
           revoked_replay.ack==AckLevel::TransportAccepted &&
           read_bytes(path)==marked_bytes);
    authority_current=true;
    assert(allowed.commit_raw_trade(first).status==IngressAppendStatus::Replay);
    const auto replacement=temp.path/"replacement.gtw";
    std::filesystem::copy_file(path,replacement);
    std::filesystem::rename(replacement,path);
    const auto replaced_replay=allowed.commit_raw_trade(first);
    assert(replaced_replay.status==IngressAppendStatus::IoError &&
           replaced_replay.ack==AckLevel::TransportAccepted && !allowed.healthy() &&
           read_bytes(path)==marked_bytes);
  }
}

void test_raw_and_marker_sync_uncertainty_fail_closed() {
  TempDirectory temp;
  const auto raw_path=temp.path/"raw-sync.gtw";
  {
    ExecutionIngressJournal journal(raw_path,stream,
        [](int) { return -1; },
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.healthy());
    const auto failed=journal.commit_raw_trade(report(501,1,1101));
    assert(failed.status==IngressAppendStatus::IoError &&
           failed.ack==AckLevel::TransportAccepted && !journal.healthy());
  }
  {
    ExecutionIngressJournal recovered(raw_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!recovered.healthy() &&
           recovered.recovery_status()==
               JournalRecoveryStatus::UnclassifiedRaw &&
           recovered.unclassified_raw_report() &&
           recovered.ledger().snapshot().empty());
  }
  const auto marker_path=temp.path/"marker-sync.gtw";
  {
    int sync_count{};
    ExecutionIngressJournal journal(marker_path,stream,
        [&](int) { return ++sync_count==2 ? -1 : 0; },
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.healthy());
    assert(journal.commit_raw_trade(report(601,1,1201)).status==
           IngressAppendStatus::RawDurable);
    const auto failed=journal.classify_raw_trade();
    assert(failed.status==IngressAppendStatus::IoError &&
           failed.ack==AckLevel::DurableCommitted && !journal.healthy() &&
           journal.ledger().snapshot().empty());
  }
  {
    ExecutionIngressJournal recovered(marker_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(recovered.healthy() &&
           recovered.ledger().snapshot().size()==1 &&
           recovered.validated_complete_prefix_cut());
  }
}

void test_torn_marker_and_orphan_marker_do_not_create_fact() {
  TempDirectory temp;
  const auto torn_path=temp.path/"torn-marker.gtw";
  {
    ExecutionIngressJournal journal(torn_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.commit_raw_trade(report(701,1,1301)).status==
           IngressAppendStatus::RawDurable);
  }
  const auto raw_size=read_bytes(torn_path).size();
  {
    std::ofstream output(torn_path,std::ios::binary|std::ios::app);
    output.write("GTW",3);
  }
  {
    ExecutionIngressJournal recovered(torn_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!recovered.healthy() &&
           recovered.recovery_status()==
               JournalRecoveryStatus::UnclassifiedRaw &&
           recovered.ledger().snapshot().empty() &&
           read_bytes(torn_path).size()==raw_size);
  }
  const auto marked_path=temp.path/"marked-source.gtw";
  {
    ExecutionIngressJournal journal(marked_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.commit_raw_trade(report(801,1,1401)).status==
           IngressAppendStatus::RawDurable);
    assert(journal.classify_raw_trade().status==
           IngressAppendStatus::BusinessApplied);
  }
  const auto marked=read_bytes(marked_path);
  constexpr std::size_t marker_size=18+1+4*8+8;
  const auto orphan_path=temp.path/"orphan-marker.gtw";
  {
    std::ofstream output(orphan_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(marked.data()+
                     marked.size()-marker_size),marker_size);
  }
  {
    ExecutionIngressJournal orphan(orphan_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!orphan.healthy() && orphan.recovery_status()==
           JournalRecoveryStatus::CorruptJournal &&
           orphan.ledger().snapshot().empty());
  }
}

void test_exact_current_and_prior_ingress_cuts() {
  TempDirectory temp;
  const auto path=temp.path/"exact-cuts.gtw";
  ExecutionIngressJournal journal(path,stream);
  assert(journal.append(report(1,1,901)).ack==AckLevel::BusinessApplied);
  const auto first=journal.validated_complete_prefix_cut();
  assert(first && journal.validates_complete_prefix_cut(*first));
  assert(journal.append(report(2,2,902)).ack==AckLevel::BusinessApplied);
  const auto current=journal.validated_complete_prefix_cut();
  assert(current && journal.validates_complete_prefix_cut(*current));
  auto forged=*current;
  forged.crc32^=1;
  assert(!journal.validates_complete_prefix_cut(forged));
  forged=*first;
  forged.byte_size=current->byte_size;
  forged.crc32=current->crc32;
  assert(!journal.validates_complete_prefix_cut(forged));
  const auto original=read_bytes(path);
  for (auto offset:{std::size_t{0},original.size()-1}) {
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    file.seekp(offset);
    file.put(static_cast<char>(original[offset]^1));
    file.flush();
    assert(file && !journal.validates_complete_prefix_cut(*current) &&
           !journal.validates_complete_prefix_cut(*first));
    file.seekp(offset);
    file.put(static_cast<char>(original[offset]));
    file.flush();
    assert(file && journal.validates_complete_prefix_cut(*current) &&
           journal.validates_complete_prefix_cut(*first));
  }
}

void test_prefix_cut_validation_brackets_admission() {
  using gtrader::execution::IngressOpenMode;
  TempDirectory temp;
  const auto path=temp.path/"callback-cuts.gtw";
  gtrader::execution::IngressClassifiedPrefixCutV1 first{},current{};
  {
    ExecutionIngressJournal writer(path,stream);
    assert(writer.append(report(1,1,901)).ack==AckLevel::BusinessApplied);
    first=writer.validated_complete_prefix_cut().value();
    assert(writer.append(report(2,2,902)).ack==AckLevel::BusinessApplied);
    current=writer.validated_complete_prefix_cut().value();
  }
  const auto original=read_bytes(path);
  auto requested=current;
  unsigned calls{};
  enum class Action { None, RepairCrc, ReplaceCut, ChangeWal };
  auto action=Action::None;
  const auto admit=[&](const TradeReportV1&) {
    ++calls;
    if (action==Action::RepairCrc) requested.crc32=current.crc32;
    if (action==Action::ReplaceCut) requested.sequence=0;
    if (action==Action::ChangeWal) {
      std::fstream file(path,std::ios::binary|std::ios::out|std::ios::in);
      file.put(static_cast<char>(original.front()^1));
      file.flush();
      assert(file);
    }
    return true;
  };
  ExecutionIngressJournal recovered(path,stream,{},
      IngressOpenMode::RecoverExisting,{},admit);
  assert(recovered.healthy());
  for (const auto cut:{first,current}) {
    calls=0;
    requested=cut;
    requested.crc32^=1;
    action=Action::RepairCrc;
    assert(!recovered.validates_complete_prefix_cut(requested) && calls==0);
    requested=cut;
    action=Action::None;
    assert(recovered.validates_complete_prefix_cut(requested) && calls>0);
    calls=0;
    action=Action::ReplaceCut;
    assert(!recovered.validates_complete_prefix_cut(requested) && calls>0);
  }
  requested=current;
  calls=0;
  action=Action::ChangeWal;
  assert(!recovered.validates_complete_prefix_cut(requested) && calls>0);
}

void test_pending_raw_revokes_historical_cuts() {
  TempDirectory temp;
  const auto path=temp.path/"pending-cuts.gtw";
  ExecutionIngressJournal journal(path,stream,{},
      gtrader::execution::IngressOpenMode::CreateIfMissing,{},
      [](const TradeReportV1&) { return true; });
  assert(journal.healthy());
  assert(journal.commit_raw_trade(report(901,1,1501)).status==
         IngressAppendStatus::RawDurable);
  assert(journal.classify_raw_trade().status==
         IngressAppendStatus::BusinessApplied);
  const auto old_cut=journal.validated_complete_prefix_cut();
  assert(old_cut && journal.validates_complete_prefix_cut(*old_cut));
  assert(journal.commit_raw_trade(report(902,2,1502)).status==
         IngressAppendStatus::RawDurable);
  assert(!journal.validated_complete_prefix_cut() &&
         !journal.validated_classified_prefix_cut(1) &&
         !journal.validated_classified_prefix_cuts() &&
         !journal.validates_complete_prefix_cut(*old_cut));
}

void test_marker_does_not_skip_unclassified_correction() {
  using namespace gtrader::execution;
  TempDirectory temp;
  const auto path=temp.path/"correction-gap.gtw";
  const auto first=report(1001,10,1601);
  ExecutionCorrectionV2 reverse{
      1002,1,7,90,42,11,1701,1001,{1,7,4001,1601},0,1,
      CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,42,1002};
  reverse.target_source_key={1,90,7,42,1001};
  {
    ExecutionIngressJournal legacy(path,stream);
    assert(legacy.append(first).ack==AckLevel::BusinessApplied);
  }
  {
    ExecutionIngressJournal journal(path,stream,{},
        IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.healthy());
    assert(journal.commit_raw_correction(reverse).ack==
           AckLevel::DurableCommitted);
    assert(journal.commit_raw_trade(report(1003,12,1603)).status==
           IngressAppendStatus::RawDurable);
    assert(journal.classify_raw_trade().status==
           IngressAppendStatus::BusinessApplied);
    assert(journal.last_classified_sequence()==10 &&
           !journal.validated_complete_prefix_cut() &&
           !journal.validated_classified_prefix_cut(12));
  }
  {
    ExecutionIngressJournal legacy(path,stream,{},
        IngressOpenMode::RecoverExisting);
    assert(!legacy.healthy() && legacy.ledger().snapshot().empty() &&
           !legacy.validated_complete_prefix_cut());
  }
  {
    ExecutionIngressJournal recovered(path,stream,{},
        IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(recovered.healthy() && recovered.last_durable_sequence()==12 &&
           recovered.last_classified_sequence()==10 &&
           !recovered.validated_complete_prefix_cut() &&
           !recovered.validated_classified_prefix_cut(12));
  }
  const auto corrupt_path=temp.path/"corrupt-after-prior-fact.gtw";
  auto corrupt=read_bytes(path);
  corrupt[corrupt.size()-12]^=1;
  {
    std::ofstream output(corrupt_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(corrupt.data()),corrupt.size());
  }
  {
    ExecutionIngressJournal damaged(corrupt_path,stream,{},
        IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!damaged.healthy() && damaged.recovery_status()==
           JournalRecoveryStatus::CorruptJournal &&
           damaged.ledger().snapshot().empty());
  }
}

void test_authority_change_after_marker_stays_fail_closed() {
  TempDirectory temp;
  const auto path=temp.path/"authority-after-marker.gtw";
  int checks{};
  {
    ExecutionIngressJournal journal(path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [&](const TradeReportV1&) { return ++checks==1; });
    assert(journal.commit_raw_trade(report(1101,1,1701)).status==
           IngressAppendStatus::RawDurable);
    const auto withheld=journal.classify_raw_trade();
    assert(checks==2 && withheld.status==
           IngressAppendStatus::AdmissionUnavailable &&
           withheld.ack==AckLevel::DurableCommitted &&
           !journal.healthy() && journal.ledger().snapshot().empty() &&
           !journal.validated_complete_prefix_cut());
  }
  {
    ExecutionIngressJournal denied(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return false; });
    assert(!denied.healthy() && denied.ledger().snapshot().empty());
  }
  {
    ExecutionIngressJournal allowed(path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(allowed.healthy() && allowed.ledger().snapshot().size()==1 &&
           allowed.validated_complete_prefix_cut());
  }
}

void test_complete_raw_and_marker_corruption_fail_closed() {
  TempDirectory temp;
  const auto raw_path=temp.path/"corrupt-raw.gtw";
  {
    ExecutionIngressJournal journal(raw_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.commit_raw_trade(report(1201,1,1801)).status==
           IngressAppendStatus::RawDurable);
  }
  auto bytes=read_bytes(raw_path);
  bytes[40]^=1;
  {
    std::ofstream output(raw_path,std::ios::binary|std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
  }
  {
    ExecutionIngressJournal recovered(raw_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!recovered.healthy() &&
           recovered.recovery_status()==JournalRecoveryStatus::CorruptJournal &&
           recovered.ledger().snapshot().empty());
  }
  const auto marker_path=temp.path/"corrupt-marker.gtw";
  {
    ExecutionIngressJournal journal(marker_path,stream,{},
        gtrader::execution::IngressOpenMode::CreateIfMissing,{},
        [](const TradeReportV1&) { return true; });
    assert(journal.commit_raw_trade(report(1301,1,1901)).status==
           IngressAppendStatus::RawDurable);
    assert(journal.classify_raw_trade().status==
           IngressAppendStatus::BusinessApplied);
  }
  bytes=read_bytes(marker_path);
  bytes[bytes.size()-12]^=1;
  {
    std::ofstream output(marker_path,std::ios::binary|std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
  }
  {
    ExecutionIngressJournal recovered(marker_path,stream,{},
        gtrader::execution::IngressOpenMode::RecoverExisting,{},
        [](const TradeReportV1&) { return true; });
    assert(!recovered.healthy() &&
           recovered.recovery_status()==JournalRecoveryStatus::CorruptJournal &&
           recovered.ledger().snapshot().empty());
  }
}

} // namespace

int main() {
  test_strict_policy_wal_validation();
  test_strict_policy_recovery_rechecks_reconciliation_after_sync();
  test_reopened_strict_source_cannot_fall_back_to_legacy_admission();
  test_pending_reconciliation_rechecks_wal_after_each_locked_verifier();
  test_historical_v7_requires_durable_reconciliation_witness();
  test_unclassified_raw_blocks_fact_replay_until_marked();
  test_marked_raw_requires_strict_recovery_authority();
  test_raw_and_marker_sync_uncertainty_fail_closed();
  test_torn_marker_and_orphan_marker_do_not_create_fact();
  test_exact_current_and_prior_ingress_cuts();
  test_prefix_cut_validation_brackets_admission();
  test_pending_raw_revokes_historical_cuts();
  test_marker_does_not_skip_unclassified_correction();
  test_authority_change_after_marker_stays_fail_closed();
  test_complete_raw_and_marker_corruption_fail_closed();
  test_exact_durable_report_query_is_read_only_and_fails_closed();
  test_wal_rechecks_recovered_and_appended_bytes();
  test_durable_append_replays_once_after_restart();
  test_durable_ack_before_business_apply_is_replayed_after_restart();
  test_process_crash_after_durable_ack_replays_once();
  test_non_economic_message_consumes_raw_sequence_and_replays();
  test_strict_raw_trade_cannot_replay_informational_record();
  test_v1_trade_frame_remains_readable();
  test_business_apply_is_a_separate_acknowledgment_stage();
  test_gap_does_not_change_durable_journal();
  test_gap_backfill_budget_survives_restart();
  test_corrupt_gap_state_fails_closed();
  test_simulated_backfill_adapter_fills_missing_range();
  test_backfill_transport_failure_and_exhaustion_alert();
  test_torn_final_frame_is_truncated_to_last_commit();
  test_committed_checksum_corruption_fails_closed();
  test_committed_marker_corruption_fails_closed();
  test_unknown_record_version_fails_closed();
  test_different_epoch_cannot_reuse_journal();
  test_open_failure_never_reports_durable_ack();
  test_second_writer_is_rejected_until_first_closes();
  test_file_size_limit_never_acknowledges_partial_frame();
  test_injected_sync_failure_never_acknowledges_durable_commit();
  test_replaced_wal_path_never_acknowledges_durable_commit();
  test_path_replacement_during_sync_never_acknowledges_commit();
  test_durable_business_conflict_is_inspectable_after_restart();
  test_stale_quarantine_marker_fails_closed();
  test_restart_creates_quarantine_after_committed_conflict();
  test_operator_prepares_corrected_replay_without_changing_source();
  test_repair_rejects_changed_quarantined_source();
  test_recovery_mode_never_creates_missing_wal();
  test_raw_correction_shares_trade_sequence_watermark();
  std::cout << "execution ingress journal contract tests passed\n";
}
