#include <gtrader/execution/ingress_journal.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gtrader::execution {
namespace {

constexpr std::array<std::uint8_t, 4> kMagic{'G', 'T', 'W', '1'};
constexpr std::uint16_t kFormatVersion = 1;
constexpr std::uint32_t kCommitMarker = 0x434f4d54;
constexpr std::size_t kHeaderSize = 18;
constexpr std::size_t kPayloadSize = 133;
constexpr std::size_t kTrailerSize = 8;
constexpr std::size_t kFrameSize = kHeaderSize + kPayloadSize + kTrailerSize;

void put_u8(std::vector<std::uint8_t>& bytes, std::uint8_t value) {
  bytes.push_back(value);
}

void put_u16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
  bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
  bytes.push_back(static_cast<std::uint8_t>(value));
}

void put_u32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
  }
}

void put_u64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
  }
}

void put_i64(std::vector<std::uint8_t>& bytes, std::int64_t value) {
  put_u64(bytes, static_cast<std::uint64_t>(value));
}

bool get_u8(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
            std::uint8_t& value) {
  if (cursor >= bytes.size()) return false;
  value = bytes[cursor++];
  return true;
}

bool get_u16(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
             std::uint16_t& value) {
  if (bytes.size() - cursor < 2) return false;
  value = static_cast<std::uint16_t>(bytes[cursor]) << 8U;
  value |= bytes[cursor + 1];
  cursor += 2;
  return true;
}

bool get_u32(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
             std::uint32_t& value) {
  if (bytes.size() - cursor < 4) return false;
  value = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    value = (value << 8U) | bytes[cursor++];
  }
  return true;
}

bool get_u64(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
             std::uint64_t& value) {
  if (bytes.size() - cursor < 8) return false;
  value = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    value = (value << 8U) | bytes[cursor++];
  }
  return true;
}

bool get_i64(const std::vector<std::uint8_t>& bytes, std::size_t& cursor,
             std::int64_t& value) {
  std::uint64_t bits{};
  if (!get_u64(bytes, cursor, bits)) return false;
  value = static_cast<std::int64_t>(bits);
  return true;
}

std::uint32_t checksum(const std::uint8_t* bytes, std::size_t size) noexcept {
  std::uint32_t crc = 0xffffffffU;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; ++bit) {
      const std::uint32_t mask = 0U - (crc & 1U);
      crc = (crc >> 1U) ^ (0xedb88320U & mask);
    }
  }
  return ~crc;
}

std::vector<std::uint8_t> encode(const TradeReportV1& report,
                                std::uint64_t epoch) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kFrameSize);
  bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
  put_u32(bytes, static_cast<std::uint32_t>(kFrameSize));
  put_u16(bytes, kFormatVersion);
  put_u64(bytes, epoch);

  const auto& envelope = report.envelope;
  put_u64(bytes, envelope.event_id);
  put_u64(bytes, envelope.tenant_id);
  put_u64(bytes, envelope.partition_key);
  put_u64(bytes, envelope.producer_id);
  put_u64(bytes, envelope.producer_sequence);
  put_u64(bytes, envelope.correlation_id);
  put_u64(bytes, envelope.causation_id);
  put_u32(bytes, envelope.schema_version);
  put_u64(bytes, report.execution_id);
  put_u64(bytes, report.order_id);
  put_u64(bytes, report.order_revision);
  put_u64(bytes, report.account_id);
  put_u64(bytes, report.venue_session_id);
  put_u64(bytes, report.venue_id);
  put_u64(bytes, report.instrument_id);
  put_u8(bytes, static_cast<std::uint8_t>(report.side));
  put_u64(bytes, report.quantity_lots);
  put_i64(bytes, report.price_ticks);

  put_u32(bytes, checksum(bytes.data(), bytes.size()));
  put_u32(bytes, kCommitMarker);
  return bytes;
}

bool decode(const std::vector<std::uint8_t>& bytes, std::uint64_t& epoch,
            TradeReportV1& report) {
  if (bytes.size() != kFrameSize) return false;
  std::size_t cursor = 10;
  if (!get_u64(bytes, cursor, epoch)) return false;
  auto& envelope = report.envelope;
  std::uint8_t side{};
  if (!get_u64(bytes, cursor, envelope.event_id) ||
      !get_u64(bytes, cursor, envelope.tenant_id) ||
      !get_u64(bytes, cursor, envelope.partition_key) ||
      !get_u64(bytes, cursor, envelope.producer_id) ||
      !get_u64(bytes, cursor, envelope.producer_sequence) ||
      !get_u64(bytes, cursor, envelope.correlation_id) ||
      !get_u64(bytes, cursor, envelope.causation_id) ||
      !get_u32(bytes, cursor, envelope.schema_version) ||
      !get_u64(bytes, cursor, report.execution_id) ||
      !get_u64(bytes, cursor, report.order_id) ||
      !get_u64(bytes, cursor, report.order_revision) ||
      !get_u64(bytes, cursor, report.account_id) ||
      !get_u64(bytes, cursor, report.venue_session_id) ||
      !get_u64(bytes, cursor, report.venue_id) ||
      !get_u64(bytes, cursor, report.instrument_id) || !get_u8(bytes, cursor, side)) {
    return false;
  }
  report.side = static_cast<contracts::Side>(side);
  return get_u64(bytes, cursor, report.quantity_lots) &&
         get_i64(bytes, cursor, report.price_ticks) &&
         cursor == kFrameSize - kTrailerSize;
}

bool read_exact(int descriptor, std::uint64_t offset, std::uint8_t* target,
                std::size_t size) noexcept {
  std::size_t total = 0;
  while (total < size) {
    const auto result = ::pread(descriptor, target + total, size - total,
                                static_cast<off_t>(offset + total));
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return false;
    total += static_cast<std::size_t>(result);
  }
  return true;
}

bool write_all(int descriptor, const std::uint8_t* source,
               std::size_t size) noexcept {
  std::size_t total = 0;
  while (total < size) {
    const auto result = ::write(descriptor, source + total, size - total);
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return false;
    total += static_cast<std::size_t>(result);
  }
  return true;
}

bool sync_parent_directory(const std::filesystem::path& path) noexcept {
  const auto parent = path.has_parent_path() ? path.parent_path()
                                             : std::filesystem::path(".");
  const int descriptor = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) return false;
  const bool synced = ::fsync(descriptor) == 0;
  ::close(descriptor);
  return synced;
}

bool matches_stream(const TradeReportV1& report,
                    const IngressStreamV1& stream) noexcept {
  return report.envelope.tenant_id == stream.tenant_id &&
         report.envelope.producer_id == stream.producer_id &&
         report.envelope.partition_key == stream.partition_key;
}

IngressAppendStatus status_for(AppendStatus status) noexcept {
  switch (status) {
  case AppendStatus::Replay: return IngressAppendStatus::Replay;
  case AppendStatus::Invalid: return IngressAppendStatus::Invalid;
  case AppendStatus::OutOfOrder: return IngressAppendStatus::OutOfOrder;
  case AppendStatus::SequenceGap: return IngressAppendStatus::SequenceGap;
  case AppendStatus::Added: return IngressAppendStatus::BusinessApplied;
  case AppendStatus::IdentityConflict:
    return IngressAppendStatus::IdentityConflict;
  case AppendStatus::ExecutionConflict:
    return IngressAppendStatus::ExecutionConflict;
  }
  return IngressAppendStatus::CorruptJournal;
}

} // namespace

ExecutionIngressJournal::ExecutionIngressJournal(std::filesystem::path path,
                                                 IngressStreamV1 stream)
    : path_(std::move(path)), stream_(stream) {
  if (stream_.tenant_id == 0 || stream_.producer_id == 0 ||
      stream_.partition_key == 0 || stream_.epoch == 0) {
    fail(JournalRecoveryStatus::CorruptJournal);
    return;
  }
  descriptor_ = ::open(path_.c_str(), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC |
                                          O_NOFOLLOW,
                       S_IRUSR | S_IWUSR);
  if (descriptor_ < 0 || !sync_parent_directory(path_)) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }
  recover();
}

ExecutionIngressJournal::~ExecutionIngressJournal() {
  if (descriptor_ >= 0) ::close(descriptor_);
}

void ExecutionIngressJournal::fail(JournalRecoveryStatus status) noexcept {
  healthy_ = false;
  recovery_status_ = status;
  if (descriptor_ >= 0) {
    ::close(descriptor_);
    descriptor_ = -1;
  }
}

void ExecutionIngressJournal::recover() {
  struct stat info {};
  if (::fstat(descriptor_, &info) != 0 || info.st_size < 0) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }
  const auto file_size = static_cast<std::uint64_t>(info.st_size);
  std::uint64_t cursor = 0;
  bool truncated_tail = false;

  while (cursor < file_size) {
    const std::uint64_t remaining = file_size - cursor;
    if (remaining < 8) {
      truncated_tail = true;
      break;
    }

    std::array<std::uint8_t, 8> prefix{};
    if (!read_exact(descriptor_, cursor, prefix.data(), prefix.size())) {
      fail(JournalRecoveryStatus::IoError);
      return;
    }
    if (!std::equal(kMagic.begin(), kMagic.end(), prefix.begin())) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    std::size_t prefix_cursor = 4;
    std::uint32_t frame_size{};
    if (!get_u32(std::vector<std::uint8_t>(prefix.begin(), prefix.end()),
                 prefix_cursor, frame_size) || frame_size != kFrameSize) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    if (remaining < kHeaderSize) {
      truncated_tail = true;
      break;
    }

    std::array<std::uint8_t, kHeaderSize> header{};
    if (!read_exact(descriptor_, cursor, header.data(), header.size())) {
      fail(JournalRecoveryStatus::IoError);
      return;
    }
    std::size_t header_cursor = 8;
    std::uint16_t version{};
    const std::vector<std::uint8_t> header_bytes(header.begin(), header.end());
    if (!get_u16(header_bytes, header_cursor, version)) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    if (version != kFormatVersion) {
      fail(JournalRecoveryStatus::UnsupportedVersion);
      return;
    }
    if (remaining < kFrameSize) {
      truncated_tail = true;
      break;
    }

    std::vector<std::uint8_t> frame(kFrameSize);
    if (!read_exact(descriptor_, cursor, frame.data(), frame.size())) {
      fail(JournalRecoveryStatus::IoError);
      return;
    }
    std::size_t trailer_cursor = kFrameSize - kTrailerSize;
    std::uint32_t stored_checksum{};
    std::uint32_t marker{};
    if (!get_u32(frame, trailer_cursor, stored_checksum) ||
        !get_u32(frame, trailer_cursor, marker) || marker != kCommitMarker ||
        stored_checksum != checksum(frame.data(), kFrameSize - kTrailerSize)) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }

    std::uint64_t record_epoch{};
    TradeReportV1 report{};
    if (!decode(frame, record_epoch, report) || record_epoch != stream_.epoch ||
        !matches_stream(report, stream_) || !report.envelope.valid()) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    if (last_durable_sequence_ != 0 &&
        (report.envelope.producer_sequence <= last_durable_sequence_ ||
         report.envelope.producer_sequence - last_durable_sequence_ != 1)) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    const auto applied = ledger_.append(report);
    if (applied != AppendStatus::Added) {
      fail(JournalRecoveryStatus::BusinessConflict);
      return;
    }
    last_durable_sequence_ = report.envelope.producer_sequence;
    cursor += kFrameSize;
  }

  if (truncated_tail) {
    if (::ftruncate(descriptor_, static_cast<off_t>(cursor)) != 0 ||
        ::fsync(descriptor_) != 0) {
      fail(JournalRecoveryStatus::IoError);
      return;
    }
    recovery_status_ = JournalRecoveryStatus::RecoveredTornTail;
  } else {
    recovery_status_ = JournalRecoveryStatus::Ready;
  }
  healthy_ = true;
}

IngressAppendResult ExecutionIngressJournal::append(
    const TradeReportV1& report) {
  const auto committed = commit_durable(report);
  if (committed.status != IngressAppendStatus::DurableCommitted) {
    return committed;
  }
  auto applied = apply_committed();
  if (applied.status == IngressAppendStatus::BusinessApplied) {
    applied.status = IngressAppendStatus::DurableCommitted;
  }
  return applied;
}

IngressAppendResult ExecutionIngressJournal::commit_durable(
    const TradeReportV1& report) {
  if (!healthy_ || descriptor_ < 0) {
    return {IngressAppendStatus::NotHealthy, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (pending_) {
    if (encode(*pending_, stream_.epoch) == encode(report, stream_.epoch)) {
      return {IngressAppendStatus::DurableCommitted, AckLevel::DurableCommitted,
              AppendStatus::Invalid};
    }
    return {IngressAppendStatus::BusinessPending, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!report.envelope.valid() || !matches_stream(report, stream_)) {
    return {IngressAppendStatus::Invalid, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }

  const auto sequence = report.envelope.producer_sequence;
  if (sequence <= last_durable_sequence_) {
    const auto replay = ledger_.append(report);
    const auto ack = replay == AppendStatus::Replay
                         ? AckLevel::BusinessApplied
                         : AckLevel::TransportAccepted;
    return {status_for(replay), ack, replay};
  }
  if (last_durable_sequence_ != 0 &&
      sequence - last_durable_sequence_ > 1) {
    return {IngressAppendStatus::SequenceGap, AckLevel::TransportAccepted,
            AppendStatus::SequenceGap};
  }

  const auto frame = encode(report, stream_.epoch);
  if (frame.size() != kFrameSize) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!write_all(descriptor_, frame.data(), frame.size())) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (::fsync(descriptor_) != 0) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  last_durable_sequence_ = sequence;
  pending_ = report;
  return {IngressAppendStatus::DurableCommitted, AckLevel::DurableCommitted,
          AppendStatus::Invalid};
}

IngressAppendResult ExecutionIngressJournal::apply_committed() {
  if (!healthy_ || descriptor_ < 0) {
    return {IngressAppendStatus::NotHealthy, AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  if (!pending_) {
    return {IngressAppendStatus::BusinessApplied, AckLevel::BusinessApplied,
            AppendStatus::Added};
  }
  const auto applied = ledger_.append(*pending_);
  if (applied != AppendStatus::Added) {
    fail(JournalRecoveryStatus::BusinessConflict);
    return {status_for(applied), AckLevel::DurableCommitted, applied};
  }
  pending_.reset();
  return {IngressAppendStatus::BusinessApplied, AckLevel::BusinessApplied,
          applied};
}

std::uint64_t ExecutionIngressJournal::last_durable_sequence() const noexcept {
  return last_durable_sequence_;
}

const ExecutionFactLedger& ExecutionIngressJournal::ledger() const noexcept {
  return ledger_;
}

bool ExecutionIngressJournal::healthy() const noexcept { return healthy_; }

JournalRecoveryStatus ExecutionIngressJournal::recovery_status() const noexcept {
  return recovery_status_;
}

} // namespace gtrader::execution
