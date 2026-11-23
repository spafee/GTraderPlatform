#include <gtrader/execution/ingress_journal.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> inject_failure{false};
std::atomic<int> injected_calls{0};
std::atomic<bool> inject_short_write{false};
std::atomic<int> injected_writes{0};
dev_t target_device{};
ino_t target_inode{};
}

extern "C" ssize_t write(int descriptor, const void* buffer, size_t count) {
  struct stat info {};
  if (inject_short_write.load() && ::fstat(descriptor, &info) == 0 &&
      info.st_dev == target_device && info.st_ino == target_inode) {
    const int call = ++injected_writes;
    if (call == 1) {
      using Write = ssize_t (*)(int, const void*, size_t);
      static const Write real_write = [] {
        const void* symbol = ::dlsym(RTLD_NEXT, "write");
        Write result{};
        static_assert(sizeof(result) == sizeof(symbol));
        std::memcpy(&result, &symbol, sizeof(result));
        return result;
      }();
      return real_write ? real_write(descriptor, buffer,
                                     std::min<size_t>(count, 9)) : -1;
    }
    if (call == 2) {
      errno = ENOSPC;
      return -1;
    }
  }
  using Write = ssize_t (*)(int, const void*, size_t);
  static const Write real_write = [] {
    const void* symbol = ::dlsym(RTLD_NEXT, "write");
    Write result{};
    static_assert(sizeof(result) == sizeof(symbol));
    std::memcpy(&result, &symbol, sizeof(result));
    return result;
  }();
  return real_write ? real_write(descriptor, buffer, count) : -1;
}

// Test executable interposition: production code still calls ::fsync(fd).
extern "C" int fsync(int descriptor) {
  struct stat info {};
  if (inject_failure.load() && ::fstat(descriptor, &info) == 0 &&
      info.st_dev == target_device && info.st_ino == target_inode) {
    ++injected_calls;
    errno = EIO;
    return -1;
  }
  using Sync = int (*)(int);
  static const Sync real_sync = [] {
    const void* symbol = ::dlsym(RTLD_NEXT, "fsync");
    Sync result{};
    static_assert(sizeof(result) == sizeof(symbol));
    std::memcpy(&result, &symbol, sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(descriptor) : -1;
}

int main() {
  std::string pattern = "/tmp/gtrader-fsync-fault-XXXXXX";
  const char* directory = ::mkdtemp(pattern.data());
  assert(directory != nullptr);
  const auto path = std::filesystem::path(directory) / "fault.wal";
  const auto other_path = std::filesystem::path(directory) / "healthy.wal";
  const gtrader::execution::TradeReportV1 report{
      {1, 1, 7, 90, 10, 800, 700, 1}, 500, 101, 3, 10, 4001,
      7, 99, gtrader::contracts::Side::Buy, 4, 12345};
  auto other_report = report;
  other_report.envelope.partition_key = 8;
  other_report.envelope.event_id = 2;
  other_report.execution_id = 501;
  {
    gtrader::execution::ExecutionIngressJournal journal(path, {1, 90, 7, 42});
    gtrader::execution::ExecutionIngressJournal other(other_path, {1, 90, 8, 42});
    assert(journal.healthy());
    assert(other.healthy());
    struct stat wal_info {};
    assert(::stat(path.c_str(), &wal_info) == 0);
    target_device = wal_info.st_dev;
    target_inode = wal_info.st_ino;
    inject_failure = true;
    const auto other_result = other.append(other_report);
    assert(other_result.ack == gtrader::execution::AckLevel::BusinessApplied);
    assert(other.ledger().size() == 1);
    const auto result = journal.append(report);
    inject_failure = false;
    assert(injected_calls == 1);
    assert(result.status == gtrader::execution::IngressAppendStatus::IoError);
    assert(result.ack == gtrader::execution::AckLevel::TransportAccepted);
    assert(!journal.healthy());
    assert(journal.last_durable_sequence() == 0);
    assert(journal.ledger().size() == 0);
  }
  {
    gtrader::execution::ExecutionIngressJournal other(other_path, {1, 90, 8, 42});
    assert(other.healthy());
    assert(other.last_durable_sequence() == 10);
    assert(other.ledger().size() == 1);
  }
  for (int recovery = 0; recovery < 3; ++recovery) {
    gtrader::execution::ExecutionIngressJournal journal(path, {1, 90, 7, 42});
    assert(journal.healthy());
    assert(journal.last_durable_sequence() == 10);
    assert(journal.ledger().size() == 1);
    const auto replay = journal.append(report);
    assert(replay.status == gtrader::execution::IngressAppendStatus::Replay);
    assert(replay.ack == gtrader::execution::AckLevel::BusinessApplied);
    assert(journal.ledger().size() == 1);
  }
  const auto lost_path = std::filesystem::path(directory) / "lost.wal";
  {
    gtrader::execution::ExecutionIngressJournal journal(lost_path,
                                                         {1, 90, 7, 42});
    assert(journal.healthy());
    struct stat wal_info {};
    assert(::stat(lost_path.c_str(), &wal_info) == 0);
    target_device = wal_info.st_dev;
    target_inode = wal_info.st_ino;
    injected_calls = 0;
    inject_failure = true;
    const auto result = journal.append(report);
    inject_failure = false;
    assert(injected_calls == 1);
    assert(result.status == gtrader::execution::IngressAppendStatus::IoError);
    assert(result.ack == gtrader::execution::AckLevel::TransportAccepted);
    assert(journal.ledger().size() == 0);
  }
  // Model a crash that lost the unacknowledged frame after fsync failed.
  std::filesystem::resize_file(lost_path, 0);
  {
    gtrader::execution::ExecutionIngressJournal journal(lost_path,
                                                         {1, 90, 7, 42});
    assert(journal.healthy());
    assert(journal.last_durable_sequence() == 0);
    assert(journal.ledger().size() == 0);
    const auto retry = journal.append(report);
    assert(retry.ack == gtrader::execution::AckLevel::BusinessApplied);
    assert(journal.ledger().size() == 1);
  }

  const auto short_path = std::filesystem::path(directory) / "short.wal";
  auto short_report = other_report;
  short_report.envelope.partition_key = 9;
  auto next_report = short_report;
  next_report.envelope.event_id = 3;
  next_report.envelope.producer_sequence = 11;
  next_report.execution_id = 502;
  {
    gtrader::execution::ExecutionIngressJournal journal(short_path,
                                                         {1, 90, 9, 42});
    assert(journal.healthy());
    assert(journal.append(short_report).ack ==
           gtrader::execution::AckLevel::BusinessApplied);
    assert(journal.last_durable_sequence() == 10);
    assert(journal.ledger().size() == 1);
    struct stat wal_info {};
    assert(::stat(short_path.c_str(), &wal_info) == 0);
    target_device = wal_info.st_dev;
    target_inode = wal_info.st_ino;
    injected_writes = 0;
    inject_short_write = true;
    const auto result = journal.append(next_report);
    inject_short_write = false;
    assert(injected_writes == 2);
    assert(result.status ==
           gtrader::execution::IngressAppendStatus::IoError);
    assert(result.ack ==
           gtrader::execution::AckLevel::TransportAccepted);
    assert(!journal.healthy() && journal.ledger().size() == 1);
  }
  {
    gtrader::execution::ExecutionIngressJournal recovered(short_path,
                                                            {1, 90, 9, 42});
    assert(recovered.healthy());
    assert(recovered.last_durable_sequence() == 10);
    assert(recovered.ledger().size() == 1);
    const auto replay = recovered.append(short_report);
    assert(replay.status == gtrader::execution::IngressAppendStatus::Replay);
    assert(recovered.ledger().size() == 1);
    const auto retry = recovered.append(next_report);
    assert(retry.ack == gtrader::execution::AckLevel::BusinessApplied);
    assert(recovered.last_durable_sequence() == 11);
    assert(recovered.ledger().size() == 2);
  }
  std::filesystem::remove_all(directory);
}
