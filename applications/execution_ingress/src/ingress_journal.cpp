#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <new>
#include <set>
#include <span>
#include <string>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>
#include <type_traits>
#include <utility>
#include <vector>

namespace gtrader::execution {
namespace {

using runtime::journal_read_exact_v1;
using runtime::journal_write_exact_v1;
using runtime::JournalFrameStatusV1;

// A protected caller may not acquire the publication fence or touch the
// journal. Denial leaves the writer and any existing pending fact intact.
constexpr IngressAppendResult denied_on_hot_path{
    IngressAppendStatus::AdmissionUnavailable,AckLevel::TransportAccepted,
    AppendStatus::Invalid};

int ingress_commit_sync_v1(void* context,int descriptor) noexcept {
  const auto& before_sync=*
      static_cast<const std::function<int(int)>*>(context);
  try {
    if (before_sync && before_sync(descriptor)!=0) return -1;
  } catch (...) {
    errno=EIO;
    return -1;
  }
  return ::fsync(descriptor);
}

constexpr std::array<std::uint8_t, 4> kMagic{'G', 'T', 'W', '1'};
constexpr std::uint16_t kCurrentFormatVersion = 2;
constexpr std::uint8_t kTradeKind = 1;
constexpr std::uint8_t kNonEconomicKind = 2;
constexpr std::uint8_t kCorrectionKind = 3;
constexpr std::uint8_t kCancelKind = 4;
constexpr std::uint8_t kCorrectionClassificationKind = 5;
constexpr std::uint8_t kRawUnclassifiedKind = 6;
constexpr std::uint8_t kEconomicAuthorizedKind = 7;
constexpr std::uint8_t kReconciledEconomicKind = 8;
constexpr std::uint8_t kStrictTradePolicyKind = 9;
constexpr std::uint32_t kCommitMarker=runtime::kJournalCommitMarkerV1;
constexpr std::size_t kHeaderSize = 18;
constexpr std::size_t kPayloadSize = 133;
constexpr std::size_t kTrailerSize = 8;
constexpr std::size_t kV1FrameSize = kHeaderSize + kPayloadSize + kTrailerSize;
constexpr std::size_t kV2FrameSize = kV1FrameSize + 1;
constexpr std::size_t kCorrectionFields = 24;
constexpr std::size_t kV3FrameSize = kHeaderSize + 1 +
                                      kCorrectionFields*8 + 1 + kTrailerSize;
constexpr std::size_t kV4FrameSize=kV3FrameSize+7*8;
constexpr std::size_t kCancelFields=19;
constexpr std::size_t kV5FrameSize=kHeaderSize+1+kCancelFields*8+kTrailerSize;
constexpr std::size_t kV6FrameSize=kHeaderSize+1+6*8+kTrailerSize;
constexpr std::size_t kV7FrameSize=kV2FrameSize;
constexpr std::size_t kV8FrameSize=kHeaderSize+1+4*8+kTrailerSize;
constexpr std::size_t kMaxReconciliationAuthorityBytes=4096;
constexpr std::size_t kV9FixedSize=kHeaderSize+1+2+9*8+2*4+4+kTrailerSize;
constexpr std::size_t kV10FrameSize=kHeaderSize+1+3*8+kTrailerSize;
JournalFrameStatusV1 validate_frame(std::uint16_t version,
                                    std::uint32_t size) noexcept {
  constexpr std::array sizes{std::size_t{},kV1FrameSize,kV2FrameSize,
      kV3FrameSize,kV4FrameSize,kV5FrameSize,kV6FrameSize,kV7FrameSize,
      kV8FrameSize,std::size_t{},kV10FrameSize};
  if (version==0 || version>=sizes.size())
    return JournalFrameStatusV1::UnsupportedVersion;
  const bool valid=version==9 ?
      size>kV9FixedSize && size<=kV9FixedSize+kMaxReconciliationAuthorityBytes :
      size==sizes[version];
  return valid ? JournalFrameStatusV1::Frame : JournalFrameStatusV1::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kJournalLayout{
    kMagic,8,kHeaderSize,kV9FixedSize+kMaxReconciliationAuthorityBytes,
    validate_frame};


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

std::uint32_t checksum(const std::uint8_t* bytes,std::size_t size) noexcept {
  return runtime::journal_crc32_v1({bytes,size});
}
// The framed CRC has a fixed residue for equal-length valid frames.
// Keep an independent in-memory fingerprint alongside the protocol CRC.
constexpr std::uint64_t kFingerprintSeed=14695981039346656037ULL;
constexpr std::size_t kWalImageLimit=8U*1024U*1024U;
using WalImage=std::optional<std::vector<std::uint8_t>>;

// Allocate before checking an append, so updating the image after its last
// disk check never calls the allocator. Loss of this optimization is safe
// because every commit still maintains the independent CRC and fingerprint.
void prepare_image_space(WalImage& image,std::size_t additional) noexcept {
  if (!image) return;
  if (additional>kWalImageLimit-image->size()) {
    image.reset();
    return;
  }
  const auto required=image->size()+additional;
  if (required<=image->capacity()) return;
  try {
    image->reserve(std::max(required,std::min(kWalImageLimit,2*image->capacity())));
  } catch (const std::bad_alloc&) {
    image.reset();
  }
}

bool matches_wal_image(int fd,std::span<const std::uint8_t> image,
                       std::uint64_t file_size,std::span<const std::uint8_t> tail={}) {
  struct stat info{};
  const auto same_size=[&] {
    return ::fstat(fd,&info)==0 && info.st_size>=0 &&
           static_cast<std::uint64_t>(info.st_size)==file_size;
  };
  if (!same_size()) return false;
  std::array<std::uint8_t,64*1024> bytes;
  const auto matches=[&](std::uint64_t offset,std::span<const std::uint8_t> expected) {
    return runtime::journal_compare_range_v1(fd,offset,expected,bytes).status==
           runtime::JournalCompareStatusV1::Equal;
  };
  // A post-sync prefix check can deliberately omit the just-written tail.
  return matches(0,image) && matches(image.size(),tail) && same_size();
}

void update_fingerprint(std::uint64_t& fingerprint,const std::uint8_t* bytes,
                        std::size_t size) noexcept {
  for (std::size_t i=0;i<size;++i) {
    fingerprint^=bytes[i];
    fingerprint*=1099511628211ULL;
  }
}
std::optional<std::uint32_t> checksum_prefix(int descriptor,
                                             std::uint64_t size,
                                             std::uint64_t* fingerprint=nullptr) {
  struct stat info{};
  if (::fstat(descriptor,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_size)<size) return std::nullopt;
  runtime::JournalCrc32V1 crc;
  if (fingerprint) *fingerprint=kFingerprintSeed;
  std::array<std::uint8_t,64*1024> bytes;
  std::uint64_t at{};
  while (at<size) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(bytes.size(),size-at));
    const auto count=::pread(descriptor,bytes.data(),wanted,
                            static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return std::nullopt;
    const auto read=static_cast<std::size_t>(count);
    crc.update({bytes.data(),read});
    if (fingerprint) update_fingerprint(*fingerprint,bytes.data(),read);
    at+=static_cast<std::uint64_t>(count);
  }
  if (::fstat(descriptor,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_size)<size) return std::nullopt;
  return crc.value();
}

std::vector<std::uint8_t> encode(const TradeReportV1& report,
                                std::uint64_t epoch, bool economic) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV2FrameSize);
  bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
  put_u32(bytes, static_cast<std::uint32_t>(kV2FrameSize));
  put_u16(bytes, kCurrentFormatVersion);
  put_u64(bytes, epoch);
  put_u8(bytes, economic ? kTradeKind : kNonEconomicKind);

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

std::vector<std::uint8_t> encode_raw_trade(
    const TradeReportV1& report,std::uint64_t epoch) {
  auto bytes=encode(report,epoch,true);
  bytes[8]=0;
  bytes[9]=7;
  bytes[kHeaderSize]=kRawUnclassifiedKind;
  const auto crc=checksum(bytes.data(),bytes.size()-kTrailerSize);
  for (std::size_t i=0;i<4;++i)
    bytes[bytes.size()-kTrailerSize+i]=
        static_cast<std::uint8_t>(crc>>(24U-8U*i));
  return bytes;
}

std::vector<std::uint8_t> encode_economic_marker(
    std::uint64_t epoch,std::uint64_t event_id,std::uint64_t sequence,
    std::uint64_t raw_end,std::uint32_t raw_crc) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV8FrameSize);
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,static_cast<std::uint32_t>(kV8FrameSize));
  put_u16(bytes,8);
  put_u64(bytes,epoch);
  put_u8(bytes,kEconomicAuthorizedKind);
  for (const auto value:{event_id,sequence,raw_end,
                          static_cast<std::uint64_t>(raw_crc)})
    put_u64(bytes,value);
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

bool decode_economic_marker(const std::vector<std::uint8_t>& bytes,
    std::uint64_t& epoch,std::uint64_t& event_id,std::uint64_t& sequence,
    std::uint64_t& raw_end,std::uint32_t& raw_crc) {
  if (bytes.size()!=kV8FrameSize) return false;
  std::size_t cursor=10;
  std::uint8_t kind{};
  std::uint64_t crc{};
  if (!get_u64(bytes,cursor,epoch) || !get_u8(bytes,cursor,kind) ||
      kind!=kEconomicAuthorizedKind ||
      !get_u64(bytes,cursor,event_id) ||
      !get_u64(bytes,cursor,sequence) ||
      !get_u64(bytes,cursor,raw_end) ||
      !get_u64(bytes,cursor,crc) || crc>0xffffffffULL ||
      cursor!=bytes.size()-kTrailerSize || !event_id || !sequence ||
      !raw_end) return false;
  raw_crc=static_cast<std::uint32_t>(crc);
  return true;
}

bool same_raw_cut(const IngressUnclassifiedRawCutV1& a,
                  const IngressUnclassifiedRawCutV1& b) noexcept {
  return a.stream.tenant_id==b.stream.tenant_id &&
      a.stream.producer_id==b.stream.producer_id &&
      a.stream.partition_key==b.stream.partition_key &&
      a.stream.epoch==b.stream.epoch &&
      a.file.device==b.file.device && a.file.inode==b.file.inode &&
      a.event_id==b.event_id && a.sequence==b.sequence &&
      a.byte_size==b.byte_size &&
      a.prefix_crc32==b.prefix_crc32 &&
      a.frame_crc32==b.frame_crc32;
}

std::vector<std::uint8_t> encode_strict_trade_policy(IngressStreamV1 stream) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV10FrameSize);
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,kV10FrameSize);
  put_u16(bytes,10);
  put_u64(bytes,stream.epoch);
  put_u8(bytes,kStrictTradePolicyKind);
  put_u64(bytes,stream.tenant_id);
  put_u64(bytes,stream.producer_id);
  put_u64(bytes,stream.partition_key);
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

bool valid_witness_shape(const IngressReconciliationWitnessV1& witness) {
  const auto& raw=witness.raw;
  return witness.version==1 && !witness.authority_bytes.empty() &&
      witness.authority_bytes.size()<=kMaxReconciliationAuthorityBytes &&
      raw.stream.tenant_id && raw.stream.producer_id &&
      raw.stream.partition_key && raw.stream.epoch &&
      raw.file.device && raw.file.inode && raw.event_id &&
      raw.sequence && raw.byte_size;
}

std::vector<std::uint8_t> encode_reconciliation_marker(
    const IngressReconciliationWitnessV1& witness) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV9FixedSize+witness.authority_bytes.size());
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,static_cast<std::uint32_t>(
      kV9FixedSize+witness.authority_bytes.size()));
  put_u16(bytes,9);
  put_u64(bytes,witness.raw.stream.epoch);
  put_u8(bytes,kReconciledEconomicKind);
  put_u16(bytes,witness.version);
  const auto& raw=witness.raw;
  for (const auto value:{raw.stream.tenant_id,raw.stream.producer_id,
                         raw.stream.partition_key,raw.stream.epoch,
                         raw.file.device,raw.file.inode,raw.event_id,
                         raw.sequence,raw.byte_size})
    put_u64(bytes,value);
  put_u32(bytes,raw.prefix_crc32);
  put_u32(bytes,raw.frame_crc32);
  put_u32(bytes,static_cast<std::uint32_t>(witness.authority_bytes.size()));
  bytes.insert(bytes.end(),witness.authority_bytes.begin(),
               witness.authority_bytes.end());
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

std::optional<IngressReconciliationWitnessV1>
decode_reconciliation_marker(const std::vector<std::uint8_t>& bytes) {
  if (bytes.size()<kV9FixedSize+1 ||
      bytes.size()>kV9FixedSize+kMaxReconciliationAuthorityBytes)
    return std::nullopt;
  std::size_t cursor=10;
  std::uint64_t epoch{};
  std::uint8_t kind{};
  IngressReconciliationWitnessV1 witness{};
  auto& raw=witness.raw;
  std::uint32_t authority_size{};
  if (!get_u64(bytes,cursor,epoch) || !get_u8(bytes,cursor,kind) ||
      kind!=kReconciledEconomicKind ||
      !get_u16(bytes,cursor,witness.version) ||
      !get_u64(bytes,cursor,raw.stream.tenant_id) ||
      !get_u64(bytes,cursor,raw.stream.producer_id) ||
      !get_u64(bytes,cursor,raw.stream.partition_key) ||
      !get_u64(bytes,cursor,raw.stream.epoch) ||
      !get_u64(bytes,cursor,raw.file.device) ||
      !get_u64(bytes,cursor,raw.file.inode) ||
      !get_u64(bytes,cursor,raw.event_id) ||
      !get_u64(bytes,cursor,raw.sequence) ||
      !get_u64(bytes,cursor,raw.byte_size) ||
      !get_u32(bytes,cursor,raw.prefix_crc32) ||
      !get_u32(bytes,cursor,raw.frame_crc32) ||
      !get_u32(bytes,cursor,authority_size) ||
      authority_size==0 || authority_size>kMaxReconciliationAuthorityBytes ||
      cursor+authority_size!=bytes.size()-kTrailerSize ||
      epoch!=raw.stream.epoch) return std::nullopt;
  witness.authority_bytes.assign(bytes.begin()+static_cast<std::ptrdiff_t>(cursor),
                                 bytes.end()-static_cast<std::ptrdiff_t>(kTrailerSize));
  return valid_witness_shape(witness) ? std::optional{std::move(witness)} :
                                        std::nullopt;
}

std::array<std::uint64_t,kCorrectionFields> correction_fields(
    const ExecutionCorrectionV2& e) {
  return {e.source_event_id,e.tenant_id,e.venue_id,e.producer_id,
          e.source_epoch,e.producer_sequence,e.correction_id,
          e.target_source_event_id,e.target.tenant_id,e.target.venue_id,
          e.target.venue_session_id,e.target.execution_id,
          e.predecessor_revision,e.revision,e.source_key.tenant_id,
          e.source_key.producer_id,e.source_key.partition_key,
          e.source_key.epoch,e.source_key.event_id,
          e.target_source_key.tenant_id,e.target_source_key.producer_id,
          e.target_source_key.partition_key,e.target_source_key.epoch,
          e.target_source_key.event_id};
}

std::vector<std::uint8_t> encode_correction(const ExecutionCorrectionV2& e) {
  std::vector<std::uint8_t> bytes;
  const bool replacing=e.kind==CorrectionKindV2::Replace;
  bytes.reserve(replacing ? kV4FrameSize : kV3FrameSize);
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,static_cast<std::uint32_t>(replacing ? kV4FrameSize :
                                           kV3FrameSize));
  put_u16(bytes,replacing ? 4 : 3);
  put_u64(bytes,e.source_epoch);
  put_u8(bytes,kCorrectionKind);
  for (const auto value:correction_fields(e)) put_u64(bytes,value);
  put_u8(bytes,static_cast<std::uint8_t>(e.kind));
  if (replacing) {
    const auto& replacement=*e.replacement;
    for (const auto field:{replacement.account_id,replacement.instrument_id,
                           static_cast<std::uint64_t>(replacement.side),
                           replacement.order_id,replacement.order_revision,
                           replacement.quantity_lots,
                           static_cast<std::uint64_t>(replacement.price_ticks)})
      put_u64(bytes,field);
  }
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

std::vector<std::uint8_t> encode_cancel(
    const contracts::ExternalCancelConfirmedV1& e,
    std::uint64_t epoch) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV5FrameSize);
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,static_cast<std::uint32_t>(kV5FrameSize));
  put_u16(bytes,5);
  put_u64(bytes,epoch);
  put_u8(bytes,kCancelKind);
  for (const auto value:{e.envelope.event_id,e.envelope.tenant_id,
       e.envelope.partition_key,e.envelope.producer_id,
       e.envelope.producer_sequence,e.envelope.correlation_id,
       e.envelope.causation_id,
       static_cast<std::uint64_t>(e.envelope.schema_version),
       e.venue_id,e.venue_session_id,e.cancel_ack_id,e.cancel_request_id,
       e.account_id,e.order_id,e.order_revision,e.reservation_id,
       e.instrument_id,static_cast<std::uint64_t>(e.side),
       e.cancelled_lots}) put_u64(bytes,value);
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

std::vector<std::uint8_t> encode_classification(
    const ExecutionCorrectionV2& event,
    const std::array<std::uint64_t,3>& logical_cut) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(kV6FrameSize);
  bytes.insert(bytes.end(),kMagic.begin(),kMagic.end());
  put_u32(bytes,static_cast<std::uint32_t>(kV6FrameSize));
  put_u16(bytes,6);
  put_u64(bytes,event.source_epoch);
  put_u8(bytes,kCorrectionClassificationKind);
  for (const auto value:{event.producer_sequence,event.source_event_id,
       event.correction_id,logical_cut[0],logical_cut[1],logical_cut[2]})
    put_u64(bytes,value);
  put_u32(bytes,checksum(bytes.data(),bytes.size()));
  put_u32(bytes,kCommitMarker);
  return bytes;
}

bool decode_classification(
    const std::vector<std::uint8_t>& bytes,std::uint64_t& epoch,
    std::uint64_t& sequence,std::uint64_t& event_id,
    std::uint64_t& correction_id,std::array<std::uint64_t,3>& logical_cut) {
  if (bytes.size()!=kV6FrameSize) return false;
  std::size_t cursor=10;
  std::uint8_t kind{};
  if (!get_u64(bytes,cursor,epoch) ||
      !get_u8(bytes,cursor,kind) ||
      kind!=kCorrectionClassificationKind ||
      !get_u64(bytes,cursor,sequence) ||
      !get_u64(bytes,cursor,event_id) ||
      !get_u64(bytes,cursor,correction_id)) return false;
  for (auto& value:logical_cut)
    if (!get_u64(bytes,cursor,value)) return false;
  return cursor==bytes.size()-kTrailerSize && sequence && event_id &&
         correction_id && logical_cut[0] && logical_cut[1] && logical_cut[2];
}

bool decode_cancel(const std::vector<std::uint8_t>& bytes,
                   std::uint64_t& epoch,
                   contracts::ExternalCancelConfirmedV1& e) {
  if (bytes.size()!=kV5FrameSize) return false;
  std::size_t cursor=10;
  std::uint8_t kind{};
  if (!get_u64(bytes,cursor,epoch) ||
      !get_u8(bytes,cursor,kind) || kind!=kCancelKind) return false;
  std::array<std::uint64_t,kCancelFields> f{};
  for (auto& value:f)
    if (!get_u64(bytes,cursor,value)) return false;
  if (cursor!=bytes.size()-kTrailerSize || f[7]!=1) return false;
  e.envelope={f[0],f[1],f[2],f[3],f[4],f[5],f[6],
              static_cast<std::uint32_t>(f[7])};
  e.venue_id=f[8]; e.venue_session_id=f[9];
  e.cancel_ack_id=f[10]; e.cancel_request_id=f[11];
  e.account_id=f[12]; e.order_id=f[13];
  e.order_revision=f[14]; e.reservation_id=f[15];
  e.instrument_id=f[16]; e.side=static_cast<contracts::Side>(f[17]);
  e.cancelled_lots=f[18];
  return e.valid();
}

bool decode_correction(const std::vector<std::uint8_t>& bytes,
                       std::uint64_t& epoch,ExecutionCorrectionV2& e) {
  if (bytes.size()!=kV3FrameSize && bytes.size()!=kV4FrameSize) return false;
  std::size_t cursor=10;
  std::uint8_t kind{};
  if (!get_u64(bytes,cursor,epoch) ||
      !get_u8(bytes,cursor,kind) || kind!=kCorrectionKind) return false;
  std::array<std::uint64_t,kCorrectionFields> f{};
  for (auto& value:f)
    if (!get_u64(bytes,cursor,value)) return false;
  std::uint8_t correction_kind{};
  if (!get_u8(bytes,cursor,correction_kind)) return false;
  e.source_event_id=f[0]; e.tenant_id=f[1]; e.venue_id=f[2];
  e.producer_id=f[3]; e.source_epoch=f[4]; e.producer_sequence=f[5];
  e.correction_id=f[6]; e.target_source_event_id=f[7];
  e.target={f[8],f[9],f[10],f[11]};
  e.predecessor_revision=f[12]; e.revision=f[13];
  e.source_key={f[14],f[15],f[16],f[17],f[18]};
  e.target_source_key={f[19],f[20],f[21],f[22],f[23]};
  e.kind=static_cast<CorrectionKindV2>(correction_kind);
  if ((bytes.size()==kV3FrameSize && e.kind!=CorrectionKindV2::Reverse) ||
      (bytes.size()==kV4FrameSize && e.kind!=CorrectionKindV2::Replace))
    return false;
  if (bytes.size()==kV4FrameSize) {
    std::uint64_t account{},instrument{},side{},order{},revision{},lots{},price{};
    if (!get_u64(bytes,cursor,account) ||
        !get_u64(bytes,cursor,instrument) ||
        !get_u64(bytes,cursor,side) ||
        !get_u64(bytes,cursor,order) ||
        !get_u64(bytes,cursor,revision) ||
        !get_u64(bytes,cursor,lots) ||
        !get_u64(bytes,cursor,price)) return false;
    e.replacement=contracts::ReplacementTradeV2{
        account,instrument,static_cast<contracts::Side>(side),order,revision,
        lots,static_cast<std::int64_t>(price)};
  }
  if (cursor!=bytes.size()-kTrailerSize) return false;
  return ExecutionCorrectionLedgerV2::valid_event(e);
}

bool decode(const std::vector<std::uint8_t>& bytes, std::uint16_t version,
            std::uint64_t& epoch, TradeReportV1& report, bool& economic,
            bool* raw_unclassified=nullptr) {
  if ((version == 1 && bytes.size() != kV1FrameSize) ||
      (version == 2 && bytes.size() != kV2FrameSize) ||
      (version == 7 && bytes.size() != kV7FrameSize)) return false;
  std::size_t cursor = 10;
  if (!get_u64(bytes, cursor, epoch)) return false;
  std::uint8_t kind = kTradeKind;
  if (version != 1 && !get_u8(bytes, cursor, kind)) return false;
  if ((version==7 && kind!=kRawUnclassifiedKind) ||
      (version!=7 && kind!=kTradeKind && kind!=kNonEconomicKind))
    return false;
  economic = kind == kTradeKind;
  if (raw_unclassified) *raw_unclassified=version==7;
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
  if (!get_u64(bytes, cursor, report.quantity_lots) ||
      !get_i64(bytes, cursor, report.price_ticks) ||
      cursor != bytes.size() - kTrailerSize) return false;
  return economic || version==7 ||
         (report.execution_id == 0 && report.order_id == 0 &&
          report.order_revision == 0 && report.account_id == 0 &&
          report.venue_session_id == 0 && report.venue_id == 0 &&
          report.instrument_id == 0 && side == 0 &&
          report.quantity_lots == 0 && report.price_ticks == 0);
}

// Both replay and append reject gaps or duplicate producer sequences.
// Classification markers can arrive out of order and are not producer events.
const ExecutionCorrectionV2* correction_at(
    const std::vector<ExecutionCorrectionV2>& events,std::uint64_t sequence) {
  const auto found=std::ranges::lower_bound(
      events,sequence,{},&ExecutionCorrectionV2::producer_sequence);
  return found!=events.end() && found->producer_sequence==sequence ?
      &*found : nullptr;
}

bool matches_correction(const std::vector<ExecutionCorrectionV2>& events,
                        std::uint64_t sequence,std::uint64_t event_id,
                        std::uint64_t correction_id) {
  const auto* event=correction_at(events,sequence);
  return event && event->source_event_id==event_id &&
         event->correction_id==correction_id;
}

bool sync_parent_directory(const std::filesystem::path& path) noexcept {
  std::filesystem::path parent;
  try {
    parent=path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
  } catch (const std::bad_alloc&) {
    errno=ENOMEM;
    return false;
  }
  const int descriptor = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) return false;
  const bool synced = ::fsync(descriptor) == 0;
  ::close(descriptor);
  return synced;
}

bool same_file_at_path(int descriptor,
                       const std::filesystem::path& path) noexcept {
  struct stat opened {}, named {};
  return ::fstat(descriptor, &opened) == 0 &&
         ::lstat(path.c_str(), &named) == 0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

bool reconciled_raw_matches_file(
    int descriptor,const std::filesystem::path& path,
    const IngressStreamV1& stream,const TradeReportV1& report,
    std::uint64_t raw_end,std::uint32_t raw_frame_crc,
    const IngressReconciliationWitnessV1& witness,bool exact_size) {
  if (!valid_witness_shape(witness) ||
      witness.raw.stream.tenant_id!=stream.tenant_id ||
      witness.raw.stream.producer_id!=stream.producer_id ||
      witness.raw.stream.partition_key!=stream.partition_key ||
      witness.raw.stream.epoch!=stream.epoch ||
      witness.raw.event_id!=report.envelope.event_id ||
      witness.raw.sequence!=report.envelope.producer_sequence ||
      witness.raw.byte_size!=raw_end ||
      witness.raw.frame_crc32!=raw_frame_crc ||
      raw_end<kV7FrameSize || !same_file_at_path(descriptor,path))
    return false;
  struct stat before{},after{};
  if (::fstat(descriptor,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=witness.raw.file.device ||
      static_cast<std::uint64_t>(before.st_ino)!=witness.raw.file.inode ||
      (exact_size ? static_cast<std::uint64_t>(before.st_size)!=raw_end :
                    static_cast<std::uint64_t>(before.st_size)<raw_end))
    return false;
  const auto encoded=encode_raw_trade(report,stream.epoch);
  std::vector<std::uint8_t> stored(encoded.size());
  if (checksum(encoded.data(),encoded.size())!=raw_frame_crc ||
      !journal_read_exact_v1(descriptor,raw_end-kV7FrameSize,stored.data(),stored.size()) ||
      stored!=encoded) return false;
  const auto prefix=checksum_prefix(descriptor,raw_end);
  return prefix && *prefix==witness.raw.prefix_crc32 &&
      same_file_at_path(descriptor,path) &&
      ::fstat(descriptor,&after)==0 &&
      before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
      before.st_size==after.st_size;
}

bool matches_stream(const TradeReportV1& report,
                    const IngressStreamV1& stream) noexcept {
  return report.envelope.tenant_id == stream.tenant_id &&
         report.envelope.producer_id == stream.producer_id &&
         report.envelope.partition_key == stream.partition_key;
}

bool same_envelope(const runtime::EventEnvelopeV1& a,
                   const runtime::EventEnvelopeV1& b) noexcept {
  return a.event_id == b.event_id && a.tenant_id == b.tenant_id &&
         a.partition_key == b.partition_key && a.producer_id == b.producer_id &&
         a.producer_sequence == b.producer_sequence &&
         a.correlation_id == b.correlation_id &&
         a.causation_id == b.causation_id &&
         a.schema_version == b.schema_version;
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
                                                 IngressStreamV1 stream,
                                                 std::function<int(int)> before_sync,
                                                 IngressOpenMode mode,
                                                 std::optional<IngressFileIdentityV1> expected_file,
                                                 std::function<bool(const TradeReportV1&)> recovery_admission,
                                                 IngressReconciliationVerifierV1
                                                     reconciliation_verifier)
    : path_(std::move(path)), before_sync_(std::move(before_sync)),
      recovery_admission_(std::move(recovery_admission)),
      reconciliation_verifier_(std::move(reconciliation_verifier)),
      stream_(stream) {
  if (runtime::HotPathIoScopeV1::active()) return;
  if (stream_.tenant_id == 0 || stream_.producer_id == 0 ||
      stream_.partition_key == 0 || stream_.epoch == 0) {
    fail(JournalRecoveryStatus::CorruptJournal);
    return;
  }
  descriptor_ = ::open(path_.c_str(), O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW |
      (mode==IngressOpenMode::CreateIfMissing ? O_CREAT : 0),
                       S_IRUSR | S_IWUSR);
  if (descriptor_ < 0) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }
  if (::flock(descriptor_, LOCK_EX | LOCK_NB) != 0) {
    fail(errno == EWOULDBLOCK ? JournalRecoveryStatus::WriterBusy
                              : JournalRecoveryStatus::IoError);
    return;
  }
  if (expected_file) {
    struct stat opened{};
    if (::fstat(descriptor_,&opened)!=0 || !S_ISREG(opened.st_mode) ||
        static_cast<std::uint64_t>(opened.st_dev)!=expected_file->device ||
        static_cast<std::uint64_t>(opened.st_ino)!=expected_file->inode ||
        !same_file_at_path(descriptor_,path_)) {
      fail(JournalRecoveryStatus::SourceMismatch);
      return;
    }
  }
  if (!sync_parent_directory(path_)) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }
  recover();
}

ExecutionIngressJournal::~ExecutionIngressJournal() {
  if (descriptor_ >= 0) ::close(descriptor_);
}

std::optional<IngressUnclassifiedRawCutV1>
ExecutionIngressJournal::validated_unclassified_raw_cut() const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  if (!pending_ || !pending_->raw_unclassified || !pending_raw_file_ ||
      pending_raw_end_<kV7FrameSize ||
      !observed_wal_cut_ || observed_wal_cut_->size!=pending_raw_end_)
    return std::nullopt;
  const bool borrowed=descriptor_>=0;
  const int fd=borrowed ? descriptor_ :
      ::open(path_.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return std::nullopt;
  const auto close_fd=[&] { if (!borrowed) ::close(fd); };
  struct stat before{},after{};
  std::vector<std::uint8_t> frame(kV7FrameSize);
  const bool stable=(borrowed || ::flock(fd,LOCK_SH|LOCK_NB)==0) &&
      same_file_at_path(fd,path_) && ::fstat(fd,&before)==0 &&
      S_ISREG(before.st_mode) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_dev)==pending_raw_file_->device &&
      static_cast<std::uint64_t>(before.st_ino)==pending_raw_file_->inode &&
      static_cast<std::uint64_t>(before.st_size)==pending_raw_end_ &&
      journal_read_exact_v1(fd,pending_raw_end_-kV7FrameSize,frame.data(),frame.size()) &&
      frame==encode_raw_trade(pending_->report,stream_.epoch) &&
      checksum(frame.data(),frame.size())==pending_raw_crc_;
  std::uint64_t fingerprint{};
  const auto crc=stable ? checksum_prefix(fd,pending_raw_end_,&fingerprint) :
                          std::nullopt;
  const bool unchanged=crc && *crc==observed_wal_cut_->checksum &&
      fingerprint==observed_wal_fingerprint_ &&
      same_file_at_path(fd,path_) && ::fstat(fd,&after)==0 &&
      before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
      before.st_size==after.st_size;
  close_fd();
  if (!unchanged) return std::nullopt;
  return IngressUnclassifiedRawCutV1{stream_,
      {static_cast<std::uint64_t>(before.st_dev),
       static_cast<std::uint64_t>(before.st_ino)},
      pending_->report.envelope.event_id,
      pending_->report.envelope.producer_sequence,pending_raw_end_,
      *crc,pending_raw_crc_};
}

void ExecutionIngressJournal::fail(JournalRecoveryStatus status) noexcept {
  if ((!healthy_ && (status==JournalRecoveryStatus::IoError ||
                     status==JournalRecoveryStatus::SourceMismatch)) ||
      (pending_ && pending_->raw_unclassified)) {
    ledger_.clear();
    non_economic_.clear();
    complete_prefixes_.clear();
    last_classified_sequence_=0;
  }
  healthy_ = false;
  recovery_status_ = status;
  if (descriptor_ >= 0) {
    ::close(descriptor_);
    descriptor_ = -1;
  }
}

bool ExecutionIngressJournal::wal_cut_matches() const {
  struct stat info{},after{};
  if (!observed_wal_cut_ || descriptor_<0 ||
      !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_size)!=observed_wal_cut_->size)
    return false;
  if (observed_wal_image_) {
    if (observed_wal_image_->size()!=observed_wal_cut_->size ||
        !matches_wal_image(descriptor_,*observed_wal_image_,observed_wal_cut_->size))
      return false;
  } else {
    std::uint64_t fingerprint{};
    const auto crc=checksum_prefix(descriptor_,observed_wal_cut_->size,&fingerprint);
    if (!crc || *crc!=observed_wal_cut_->checksum ||
        fingerprint!=observed_wal_fingerprint_) return false;
  }
  if (!same_file_at_path(descriptor_,path_) || ::fstat(descriptor_,&after)!=0 ||
      info.st_dev!=after.st_dev || info.st_ino!=after.st_ino ||
      info.st_size!=after.st_size) return false;
#ifdef __APPLE__
  return info.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
         info.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
         info.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
         info.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec;
#else
  return info.st_mtim.tv_sec==after.st_mtim.tv_sec &&
         info.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
         info.st_ctim.tv_sec==after.st_ctim.tv_sec &&
         info.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
#endif
}

bool ExecutionIngressJournal::advance_wal_cut(
    const std::vector<std::uint8_t>& expected_frame) {
  prepare_image_space(observed_wal_image_,expected_frame.size());
  struct stat before{},after{};
  if (!observed_wal_cut_ || descriptor_<0 ||
      !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)<observed_wal_cut_->size ||
      static_cast<std::uint64_t>(before.st_size)-observed_wal_cut_->size!=
          expected_frame.size()) return false;
  const auto size=static_cast<std::uint64_t>(before.st_size);
  const auto prior_size=observed_wal_cut_->size;
  // The journal layout already bounds every legal frame. Both post-sync
  // reads must also work when reserving an optional WAL image has failed.
  std::array<std::uint8_t,kJournalLayout.max_frame_size> written;
  if (expected_frame.size()>written.size()) return false;
  const auto frame_matches=[&] {
    return journal_read_exact_v1(descriptor_,prior_size,written.data(),expected_frame.size()) &&
           std::equal(expected_frame.begin(),expected_frame.end(),written.begin());
  };
  auto expected_fingerprint=observed_wal_fingerprint_;
  update_fingerprint(expected_fingerprint,expected_frame.data(),expected_frame.size());
  std::uint32_t full_crc{};
  auto next_crc=image_crc_;
  if (observed_wal_image_) {
    // Keep all three independent disk scans and both direct frame reads.
    const auto& image=*observed_wal_image_;
    if (image.size()!=prior_size || !matches_wal_image(descriptor_,image,size) ||
        !frame_matches() || !matches_wal_image(descriptor_,image,size,expected_frame) ||
        !matches_wal_image(descriptor_,image,size)) return false;
    // Replay and each accepted append feed the same bytes to the image
    // and the CRC. The three comparisons above recheck the entire prefix.
    if (next_crc.value()!=observed_wal_cut_->checksum) return false;
    next_crc.update(expected_frame);
    full_crc=next_crc.value();
  } else {
    std::uint64_t prior_fingerprint{},full_fingerprint{},prior_after_fingerprint{};
    const auto prior=checksum_prefix(descriptor_,prior_size,&prior_fingerprint);
    if (!prior || *prior!=observed_wal_cut_->checksum ||
        prior_fingerprint!=observed_wal_fingerprint_ || !frame_matches()) return false;
    const auto full=checksum_prefix(descriptor_,size,&full_fingerprint);
    const auto prior_after=checksum_prefix(descriptor_,prior_size,&prior_after_fingerprint);
    if (!full || !prior_after || *prior_after!=*prior ||
        full_fingerprint!=expected_fingerprint ||
        prior_after_fingerprint!=prior_fingerprint) return false;
    full_crc=*full;
  }
  if (!frame_matches() || !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&after)!=0 ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return false;
  observed_wal_cut_=WalBoundary{size,full_crc};
  observed_wal_fingerprint_=expected_fingerprint;
  if (observed_wal_image_) {
    observed_wal_image_->insert(observed_wal_image_->end(),
                                expected_frame.begin(),expected_frame.end());
    image_crc_=next_crc;
  }
  return true;
}

bool ExecutionIngressJournal::persist_quarantine(const TradeReportV1& report,
                                                 AppendStatus reason) {
  std::vector<std::uint8_t> marker{'G', 'T', 'Q', '1'};
  put_u64(marker, stream_.epoch);
  put_u64(marker, report.envelope.event_id);
  put_u64(marker, report.envelope.producer_sequence);
  put_u32(marker, static_cast<std::uint32_t>(reason));
  put_u32(marker, checksum(marker.data(), marker.size()));

  auto quarantine_path = path_;
  quarantine_path += ".quarantine";
  const int existing = ::open(quarantine_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (existing >= 0) {
    struct stat info {};
    std::vector<std::uint8_t> stored(marker.size());
    const bool matches = ::fstat(existing, &info) == 0 &&
                         info.st_size == static_cast<off_t>(marker.size()) &&
                         journal_read_exact_v1(existing, 0, stored.data(), stored.size()) &&
                         stored == marker;
    ::close(existing);
    return matches && sync_parent_directory(quarantine_path);
  }
  if (errno != ENOENT) return false;

  auto temporary = quarantine_path;
  temporary += ".tmp." + std::to_string(::getpid());
  const int output = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL |
                                                O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
  if (output < 0) return false;
  const bool written = journal_write_exact_v1(output, marker.data(), marker.size()) &&
                       ::fsync(output) == 0;
  ::close(output);
  if (!written) {
    ::unlink(temporary.c_str());
    return false;
  }
  if (::rename(temporary.c_str(), quarantine_path.c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return sync_parent_directory(quarantine_path);
}

bool ExecutionIngressJournal::persist_gap() {
  if (!gap_state_) return true;
  std::vector<std::uint8_t> bytes{'G', 'T', 'G', '1'};
  put_u64(bytes, stream_.tenant_id);
  put_u64(bytes, stream_.producer_id);
  put_u64(bytes, stream_.partition_key);
  put_u64(bytes, stream_.epoch);
  put_u64(bytes, gap_state_->expected_sequence);
  put_u64(bytes, gap_state_->observed_sequence);
  put_u64(bytes, gap_state_->first_attempt_at);
  put_u64(bytes, gap_state_->last_attempt_at);
  put_u32(bytes, gap_state_->attempts);
  put_u32(bytes, checksum(bytes.data(), bytes.size()));
  auto gap_path = path_;
  gap_path += ".gap";
  auto temporary = gap_path;
  temporary += ".tmp." + std::to_string(::getpid());
  const int output = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL |
                                                O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
  if (output < 0) return false;
  const bool written = journal_write_exact_v1(output, bytes.data(), bytes.size()) &&
                       ::fsync(output) == 0;
  ::close(output);
  if (!written) {
    ::unlink(temporary.c_str());
    return false;
  }
  if (::rename(temporary.c_str(), gap_path.c_str()) != 0) {
    ::unlink(temporary.c_str());
    return false;
  }
  return sync_parent_directory(gap_path);
}

bool ExecutionIngressJournal::clear_gap() noexcept try {
  auto gap_path = path_;
  gap_path += ".gap";
  if (::unlink(gap_path.c_str()) != 0 && errno != ENOENT) return false;
  if (!sync_parent_directory(gap_path)) return false;
  gap_state_.reset();
  return true;
} catch (const std::bad_alloc&) {
  // Removal may already have succeeded. Require recovery before reuse.
  return false;
}

bool ExecutionIngressJournal::recover_gap() {
  auto gap_path = path_;
  gap_path += ".gap";
  const int input = ::open(gap_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (input < 0) return errno == ENOENT;
  struct stat info {};
  std::vector<std::uint8_t> bytes(76);
  const bool readable = ::fstat(input, &info) == 0 &&
                        info.st_size == static_cast<off_t>(bytes.size()) &&
                        journal_read_exact_v1(input, 0, bytes.data(), bytes.size());
  ::close(input);
  if (!readable || bytes[0] != 'G' || bytes[1] != 'T' ||
      bytes[2] != 'G' || bytes[3] != '1') return false;
  std::size_t cursor = 4;
  std::uint64_t tenant{}, producer{}, partition{}, epoch{};
  GapBackfillState state{};
  std::uint32_t stored_crc{};
  if (!get_u64(bytes, cursor, tenant) || !get_u64(bytes, cursor, producer) ||
      !get_u64(bytes, cursor, partition) || !get_u64(bytes, cursor, epoch) ||
      !get_u64(bytes, cursor, state.expected_sequence) ||
      !get_u64(bytes, cursor, state.observed_sequence) ||
      !get_u64(bytes, cursor, state.first_attempt_at) ||
      !get_u64(bytes, cursor, state.last_attempt_at) ||
      !get_u32(bytes, cursor, state.attempts) ||
      !get_u32(bytes, cursor, stored_crc) ||
      stored_crc != checksum(bytes.data(), bytes.size() - 4) ||
      tenant != stream_.tenant_id || producer != stream_.producer_id ||
      partition != stream_.partition_key || epoch != stream_.epoch ||
      state.expected_sequence == 0 ||
      state.observed_sequence <= state.expected_sequence ||
      state.attempts > 3 ||
      (state.attempts == 0 &&
       (state.first_attempt_at != 0 || state.last_attempt_at != 0)) ||
      (state.attempts != 0 &&
       (state.first_attempt_at == 0 ||
        state.last_attempt_at < state.first_attempt_at))) return false;
  gap_state_ = state;
  if (last_durable_sequence_ >= state.expected_sequence) {
    return clear_gap();
  }
  return last_durable_sequence_ != 0 &&
         state.expected_sequence == last_durable_sequence_ + 1;
}

std::optional<std::vector<ExecutionCorrectionV2>>
ExecutionIngressJournal::observed_raw_corrections(
    const std::filesystem::path& path,IngressStreamV1 stream,
    IngressFileIdentityV1 identity,
    IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const TradeReportV1&)> recovery_admission,
    const TradeReportV1* required_trade) {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return std::nullopt;
  const auto close_fd=[&] { ::close(fd); };
  struct stat before{};
  if (::fstat(fd,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=identity.device ||
      static_cast<std::uint64_t>(before.st_ino)!=identity.inode ||
      !same_file_at_path(fd,path)) {
    close_fd(); return std::nullopt;
  }
  const auto size=static_cast<std::uint64_t>(before.st_size);
  std::vector<ExecutionCorrectionV2> corrections;
  ExecutionFactLedger observed_facts;
  std::set<std::uint64_t> classifications;
  std::set<std::uint64_t> event_ids;
  std::uint64_t last_sequence{};
  const auto accept_new=[&](std::uint64_t sequence,
                            std::uint64_t event_id) {
    if (!sequence || !event_id ||
        (last_sequence && (sequence<=last_sequence ||
                           sequence-last_sequence!=1)) ||
        !event_ids.insert(event_id).second) return false;
    last_sequence=sequence;
    return true;
  };
  std::optional<TradeReportV1> pending_raw;
  std::uint64_t pending_raw_end{};
  std::uint32_t pending_raw_crc{};
  std::uint64_t cursor=0;
  bool strict_trade_history=false;
  bool strict_policy=false;
  bool legacy_trade_without_admission=false;
  while (cursor<size) {
    const auto saved=runtime::read_journal_frame_v1(fd,cursor,size,kJournalLayout);
    if (saved.status!=JournalFrameStatusV1::Frame) {
      close_fd(); return std::nullopt;
    }
    const auto& frame=saved.bytes;
    const auto version=saved.version;
    const auto frame_size=static_cast<std::uint32_t>(frame.size());
    if (pending_raw && version!=8 && version!=9) {
      close_fd(); return std::nullopt;
    }
    if (version==10) {
      if (strict_trade_history || corrections.size()!=classifications.size() ||
          frame!=encode_strict_trade_policy(stream)) {
        close_fd(); return std::nullopt;
      }
      strict_policy=true;
      strict_trade_history=true;
    } else if (version==7) {
      TradeReportV1 raw{};
      std::uint64_t epoch{};
      bool economic{},unclassified{};
      if (!decode(frame,version,epoch,raw,economic,&unclassified) ||
          !unclassified || epoch!=stream.epoch ||
          !matches_stream(raw,stream) || !raw.envelope.valid() ||
          !accept_new(raw.envelope.producer_sequence,
              raw.envelope.event_id)) {
        close_fd(); return std::nullopt;
      }
      strict_trade_history=true;
      pending_raw=raw;
      pending_raw_end=cursor+frame_size;
      pending_raw_crc=checksum(frame.data(),frame.size());
    } else if (version==8) {
      std::uint64_t epoch{},event_id{},sequence{},raw_end{};
      std::uint32_t raw_crc{};
      if (!pending_raw ||
          !decode_economic_marker(frame,epoch,event_id,sequence,raw_end,
              raw_crc) || epoch!=stream.epoch || raw_end!=cursor ||
          raw_end!=pending_raw_end || raw_crc!=pending_raw_crc ||
          event_id!=pending_raw->envelope.event_id ||
          sequence!=pending_raw->envelope.producer_sequence ||
          !recovery_admission || !recovery_admission(*pending_raw)) {
        close_fd(); return std::nullopt;
      }
      if (observed_facts.append_internal(*pending_raw,false)!=
          AppendStatus::Added) {
        close_fd(); return std::nullopt;
      }
      pending_raw.reset();
    } else if (version==9) {
      const auto witness=decode_reconciliation_marker(frame);
      if (!pending_raw || !witness || witness->raw.byte_size!=cursor ||
          !reconciled_raw_matches_file(fd,path,stream,*pending_raw,
              pending_raw_end,pending_raw_crc,*witness,false) ||
          !reconciliation_verifier ||
          !reconciliation_verifier(*pending_raw,*witness) ||
          !reconciled_raw_matches_file(fd,path,stream,*pending_raw,
              pending_raw_end,pending_raw_crc,*witness,false)) {
        close_fd(); return std::nullopt;
      }
      if (observed_facts.append_internal(*pending_raw,false)!=
          AppendStatus::Added) {
        close_fd(); return std::nullopt;
      }
      pending_raw.reset();
    } else if (version==1 || version==2) {
      TradeReportV1 report{};
      std::uint64_t epoch{};
      bool economic{};
      if (!decode(frame,version,epoch,report,economic) ||
          epoch!=stream.epoch || !matches_stream(report,stream) ||
          !report.envelope.valid() ||
          !accept_new(report.envelope.producer_sequence,
              report.envelope.event_id) ||
          (economic && (strict_policy ||
              (recovery_admission && !recovery_admission(report))))) {
        close_fd(); return std::nullopt;
      }
      if (economic) {
        legacy_trade_without_admission|=!recovery_admission;
        if (observed_facts.append_internal(report,false)!=AppendStatus::Added) {
          close_fd(); return std::nullopt;
        }
      }
    } else if (version==5) {
      contracts::ExternalCancelConfirmedV1 cancel{};
      std::uint64_t epoch{};
      if (!decode_cancel(frame,epoch,cancel) || epoch!=stream.epoch ||
          cancel.envelope.tenant_id!=stream.tenant_id ||
          cancel.envelope.producer_id!=stream.producer_id ||
          cancel.envelope.partition_key!=stream.partition_key ||
          !accept_new(cancel.envelope.producer_sequence,
              cancel.envelope.event_id) ||
          observed_facts.append_cancel_internal(cancel)!=AppendStatus::Added) {
        close_fd(); return std::nullopt;
      }
    }
    if (version==3 || version==4) {
      ExecutionCorrectionV2 correction;
      std::uint64_t epoch{};
      if (!decode_correction(frame,epoch,correction) || epoch!=stream.epoch ||
          correction.source_epoch!=stream.epoch ||
          correction.tenant_id!=stream.tenant_id ||
          correction.producer_id!=stream.producer_id ||
          correction.source_key.partition_key!=stream.partition_key ||
          !accept_new(correction.producer_sequence,
              correction.source_event_id)) {
        close_fd(); return std::nullopt;
      }
      corrections.push_back(correction);
    } else if (version==6) {
      std::uint64_t epoch{},sequence{},event_id{},correction_id{};
      std::array<std::uint64_t,3> logical_cut{};
      if (!decode_classification(frame,epoch,sequence,event_id,
              correction_id,logical_cut) || epoch!=stream.epoch ||
          !classifications.insert(sequence).second ||
          !matches_correction(corrections,sequence,event_id,correction_id)) {
        close_fd(); return std::nullopt;
      }
    }
    cursor+=frame_size;
  }
  struct stat after{};
  const bool observed_after=::fstat(fd,&after)==0;
#ifdef __APPLE__
  const bool timestamps_stable=before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
      before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
      before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
      before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec;
#else
  const bool timestamps_stable=before.st_mtim.tv_sec==after.st_mtim.tv_sec &&
      before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
      before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
      before.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
#endif
  const bool stable=observed_after &&
      before.st_size==after.st_size &&
      timestamps_stable && same_file_at_path(fd,path);
  close_fd();
  if (!stable || pending_raw ||
      (strict_trade_history && legacy_trade_without_admission))
    return std::nullopt;
  if (required_trade) {
    const auto report=observed_facts.find(
        runtime::identity_of(required_trade->envelope));
    if (!report || encode(*report,stream.epoch,true)!=
                   encode(*required_trade,stream.epoch,true))
      return std::nullopt;
  }
  return corrections;
}

void ExecutionIngressJournal::recover() {
  struct stat info {};
  if (::fstat(descriptor_, &info) != 0 || info.st_size < 0) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }
  const auto file_size = static_cast<std::uint64_t>(info.st_size);
  std::uint64_t cursor = 0;
  runtime::JournalCrc32V1 parsed_crc;
  auto parsed_fingerprint=kFingerprintSeed;
  WalImage parsed_image;
  if (file_size<=kWalImageLimit) {
    parsed_image.emplace();
    prepare_image_space(parsed_image,static_cast<std::size_t>(file_size));
  }
  bool truncated_tail = false;
  bool legacy_trade_without_admission=false;

  while (cursor < file_size) {
    const auto saved=runtime::read_journal_frame_v1(
        descriptor_,cursor,file_size,kJournalLayout);
    if (saved.status==JournalFrameStatusV1::TornTail) {
      truncated_tail=true;
      break;
    }
    if (saved.status!=JournalFrameStatusV1::Frame) {
      fail(saved.status==JournalFrameStatusV1::IoError ?
          JournalRecoveryStatus::IoError :
          saved.status==JournalFrameStatusV1::UnsupportedVersion ?
              JournalRecoveryStatus::UnsupportedVersion :
              JournalRecoveryStatus::CorruptJournal);
      return;
    }
    const auto& frame=saved.bytes;
    const auto version=saved.version;
    const auto frame_size=static_cast<std::uint32_t>(frame.size());
    parsed_crc.update(frame);
    update_fingerprint(parsed_fingerprint,frame.data(),frame.size());
    if (parsed_image)
      parsed_image->insert(parsed_image->end(),frame.begin(),frame.end());

    if (pending_ && pending_->raw_unclassified &&
        version!=8 && version!=9) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    if (version==10) {
      if (strict_trade_history_ ||
          last_classified_sequence_!=last_durable_sequence_ ||
          frame!=encode_strict_trade_policy(stream_)) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      strict_policy_offset_=cursor;
      strict_trade_history_=true;
      cursor+=frame_size;
      continue;
    }
    if (version==8) {
      std::uint64_t epoch{},event_id{},sequence{},raw_end{};
      std::uint32_t raw_crc{};
      if (!decode_economic_marker(frame,epoch,event_id,sequence,raw_end,
              raw_crc) || !pending_ || !pending_->raw_unclassified ||
          epoch!=stream_.epoch ||
          event_id!=pending_->report.envelope.event_id ||
          sequence!=pending_->report.envelope.producer_sequence ||
          raw_end!=cursor || raw_end!=pending_raw_end_ ||
          raw_crc!=pending_raw_crc_) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      if (!recovery_admission_ || !recovery_admission_(pending_->report)) {
        fail(JournalRecoveryStatus::SourceMismatch);
        return;
      }
      if (ledger_.append_internal(pending_->report,false)!=
          AppendStatus::Added) {
        fail(JournalRecoveryStatus::BusinessConflict);
        return;
      }
      pending_.reset();
      recompute_classified_sequence();
      pending_raw_end_=0;
      pending_raw_crc_=0;
      cursor+=frame_size;
      if (last_classified_sequence_==last_durable_sequence_)
        complete_prefixes_[sequence]={cursor,parsed_crc.value()};
      continue;
    }
    if (version==9) {
      const auto witness=decode_reconciliation_marker(frame);
      if (!witness || !pending_ || !pending_->raw_unclassified ||
          witness->raw.byte_size!=cursor ||
          !reconciled_raw_matches_file(descriptor_,path_,stream_,
              pending_->report,pending_raw_end_,pending_raw_crc_,
              *witness,false)) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      if (!reconciliation_verifier_ ||
          !reconciliation_verifier_(pending_->report,*witness)) {
        fail(JournalRecoveryStatus::SourceMismatch);
        return;
      }
      if (!reconciled_raw_matches_file(descriptor_,path_,stream_,
              pending_->report,pending_raw_end_,pending_raw_crc_,
              *witness,false)) {
        fail(JournalRecoveryStatus::SourceMismatch);
        return;
      }
      if (ledger_.append_internal(pending_->report,false)!=
          AppendStatus::Added) {
        fail(JournalRecoveryStatus::BusinessConflict);
        return;
      }
      const auto sequence=pending_->report.envelope.producer_sequence;
      recovered_reconciliations_.emplace_back(pending_->report,*witness);
      pending_.reset();
      recompute_classified_sequence();
      pending_raw_end_=0;
      pending_raw_crc_=0;
      pending_raw_file_.reset();
      cursor+=frame_size;
      if (last_classified_sequence_==last_durable_sequence_)
        complete_prefixes_[sequence]={cursor,parsed_crc.value()};
      continue;
    }

    if (version==6) {
      std::uint64_t record_epoch{},sequence{},event_id{},correction_id{};
      std::array<std::uint64_t,3> logical_cut{};
      if (!decode_classification(frame,record_epoch,sequence,event_id,
              correction_id,logical_cut) || record_epoch!=stream_.epoch ||
          !matches_correction(raw_corrections_,sequence,event_id,correction_id) ||
          !classified_correction_cuts_.emplace(sequence,logical_cut).second) {
        fail(JournalRecoveryStatus::CorruptJournal); return;
      }
      cursor+=frame_size;
      recompute_classified_sequence();
      if (last_durable_sequence_!=0 &&
          last_classified_sequence_==last_durable_sequence_)
        complete_prefixes_[last_durable_sequence_]={cursor,parsed_crc.value()};
      continue;
    }
    if (version==5) {
      std::uint64_t record_epoch{};
      contracts::ExternalCancelConfirmedV1 fact;
      if (!decode_cancel(frame,record_epoch,fact) ||
          record_epoch!=stream_.epoch ||
          fact.envelope.tenant_id!=stream_.tenant_id ||
          fact.envelope.producer_id!=stream_.producer_id ||
          fact.envelope.partition_key!=stream_.partition_key ||
          (last_durable_sequence_!=0 &&
           (fact.envelope.producer_sequence<=last_durable_sequence_ ||
            fact.envelope.producer_sequence-last_durable_sequence_!=1)) ||
          event_sequences_.count(fact.envelope.event_id)!=0 ||
          ledger_.append_cancel_internal(fact)!=AppendStatus::Added) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      last_durable_sequence_=fact.envelope.producer_sequence;
      if ((last_classified_sequence_==0 && raw_corrections_.empty()) ||
          last_durable_sequence_==last_classified_sequence_+1)
        last_classified_sequence_=last_durable_sequence_;
      event_sequences_.emplace(fact.envelope.event_id,
                               fact.envelope.producer_sequence);
      cursor+=frame_size;
      if (last_classified_sequence_==last_durable_sequence_)
        complete_prefixes_[last_durable_sequence_]={cursor,parsed_crc.value()};
      continue;
    }
    if (version==3 || version==4) {
      std::uint64_t record_epoch{};
      ExecutionCorrectionV2 correction;
      if (!decode_correction(frame,record_epoch,correction) ||
          record_epoch!=stream_.epoch ||
          correction.source_epoch!=stream_.epoch ||
          correction.tenant_id!=stream_.tenant_id ||
          correction.producer_id!=stream_.producer_id ||
          correction.source_key.partition_key!=stream_.partition_key ||
          (last_durable_sequence_!=0 &&
           (correction.producer_sequence<=last_durable_sequence_ ||
            correction.producer_sequence-last_durable_sequence_!=1)) ||
          event_sequences_.count(correction.source_event_id)!=0) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      last_durable_sequence_=correction.producer_sequence;
      event_sequences_.emplace(correction.source_event_id,
                               correction.producer_sequence);
      raw_corrections_.push_back(correction);
      cursor+=frame_size;
      continue;
    }

    std::uint64_t record_epoch{};
    TradeReportV1 report{};
    bool economic{},raw_unclassified{};
    if (!decode(frame, version, record_epoch, report, economic,
            &raw_unclassified) ||
        record_epoch != stream_.epoch ||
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
    if (event_sequences_.count(report.envelope.event_id) != 0) {
      fail(JournalRecoveryStatus::CorruptJournal);
      return;
    }
    if (raw_unclassified) {
      strict_trade_history_=true;
      pending_=Record{report,false,true};
      pending_raw_end_=cursor+frame_size;
      pending_raw_crc_=checksum(frame.data(),frame.size());
      struct stat raw_file{};
      if (::fstat(descriptor_,&raw_file)!=0) {
        fail(JournalRecoveryStatus::IoError); return;
      }
      pending_raw_file_=IngressFileIdentityV1{
          static_cast<std::uint64_t>(raw_file.st_dev),
          static_cast<std::uint64_t>(raw_file.st_ino)};
    } else if (economic) {
      if (strict_policy_offset_) {
        fail(JournalRecoveryStatus::CorruptJournal);
        return;
      }
      if (recovery_admission_ && !recovery_admission_(report)) {
        fail(JournalRecoveryStatus::SourceMismatch);
        return;
      }
      legacy_trade_without_admission|=!recovery_admission_;
      const auto applied = ledger_.append_internal(report, false);
      if (applied != AppendStatus::Added) {
        quarantined_report_ = report;
        quarantine_reason_ = applied;
        quarantined_offset_ = cursor;
        quarantine_offset_known_ = true;
        fail(persist_quarantine(report, applied)
                 ? JournalRecoveryStatus::BusinessConflict
                 : JournalRecoveryStatus::IoError);
        return;
      }
    } else {
      non_economic_.emplace(report.envelope.producer_sequence, report.envelope);
    }
    last_durable_sequence_ = report.envelope.producer_sequence;
    if (!raw_unclassified &&
        ((last_classified_sequence_==0 && raw_corrections_.empty()) ||
         last_durable_sequence_==last_classified_sequence_+1))
      last_classified_sequence_ = last_durable_sequence_;
    event_sequences_.emplace(report.envelope.event_id, last_durable_sequence_);
    cursor += frame_size;
    if (last_classified_sequence_==last_durable_sequence_)
      complete_prefixes_[last_durable_sequence_]={cursor,parsed_crc.value()};
  }

  if (strict_trade_history_ && legacy_trade_without_admission &&
      !(pending_ && pending_->raw_unclassified)) {
    fail(JournalRecoveryStatus::SourceMismatch);
    return;
  }

  auto quarantine_path = path_;
  quarantine_path += ".quarantine";
  struct stat quarantine_info {};
  if (::lstat(quarantine_path.c_str(), &quarantine_info) == 0) {
    fail(JournalRecoveryStatus::CorruptJournal);
    return;
  }
  if (errno != ENOENT) {
    fail(JournalRecoveryStatus::IoError);
    return;
  }

  if (truncated_tail) {
    std::uint64_t retained_fingerprint{};
    const auto retained=checksum_prefix(descriptor_,cursor,&retained_fingerprint);
    struct stat current{};
    if (!retained || *retained!=parsed_crc.value() ||
        retained_fingerprint!=parsed_fingerprint ||
        !same_file_at_path(descriptor_,path_) ||
        ::fstat(descriptor_,&current)!=0 || current.st_size!=info.st_size ||
        ::ftruncate(descriptor_, static_cast<off_t>(cursor)) != 0 ||
        ::fsync(descriptor_) != 0) {
      fail(JournalRecoveryStatus::IoError);
      return;
    }
    recovery_status_ = JournalRecoveryStatus::RecoveredTornTail;
  } else {
    recovery_status_ = JournalRecoveryStatus::Ready;
  }
  if ((strict_policy_offset_ || !classified_correction_cuts_.empty()) &&
      ((before_sync_ && before_sync_(descriptor_)!=0) ||
       ::fsync(descriptor_)!=0 || !same_file_at_path(descriptor_,path_))) {
    fail(JournalRecoveryStatus::IoError); return;
  }
  recompute_classified_sequence();
  if (!recover_gap()) {
    fail(JournalRecoveryStatus::CorruptJournal);
    return;
  }
  observed_wal_cut_=WalBoundary{cursor,parsed_crc.value()};
  observed_wal_fingerprint_=parsed_fingerprint;
  observed_wal_image_=std::move(parsed_image);
  if (observed_wal_image_) image_crc_=parsed_crc;
  if (!wal_cut_matches()) {
    fail(JournalRecoveryStatus::IoError); return;
  }
  for (const auto& event:raw_corrections_)
    raw_correction_cuts_.emplace(event.source_key,*observed_wal_cut_);
  if (pending_ && pending_->raw_unclassified) {
    fail(JournalRecoveryStatus::UnclassifiedRaw);
    return;
  }
  if (strict_policy_offset_ &&
      (!recovery_admission_matches() || !reconciliation_authority_matches() ||
       !wal_cut_matches())) {
    fail(JournalRecoveryStatus::SourceMismatch);
    return;
  }
  healthy_ = true;
}

bool ExecutionIngressJournal::enable_strict_trade_admission() {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy() || !recovery_admission_ || pending_ || gap_state_ ||
      last_classified_sequence_!=last_durable_sequence_ ||
      !validated_wal_cut()) return false;
  if (strict_trade_history_) return true;
  // A journal with records must already have a complete cut at its end.
  if (last_durable_sequence_ && !validated_complete_prefix_cut()) return false;
  const auto offset=observed_wal_cut_->size;
  const auto frame=encode_strict_trade_policy(stream_);
  if (!journal_write_exact_v1(descriptor_,frame.data(),frame.size()) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 ||
      !advance_wal_cut(frame)) {
    fail(JournalRecoveryStatus::IoError);
    return false;
  }
  strict_policy_offset_=offset;
  strict_trade_history_=true;
  if (!recovery_admission_matches() || !wal_cut_matches()) {
    healthy_=false;
    fail(JournalRecoveryStatus::SourceMismatch);
    return false;
  }
  return true;
}

std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_empty_source_cut() const {
  if (!healthy() || last_durable_sequence_ || last_classified_sequence_)
    return std::nullopt;
  const auto wal=validated_wal_cut();
  if (!wal || (wal->first &&
               (strict_policy_offset_!=0 || wal->first!=kV10FrameSize)))
    return std::nullopt;
  return IngressClassifiedPrefixCutV1{0,wal->first,wal->second};
}

bool ExecutionIngressJournal::valid_source_genesis_cut(
    IngressStreamV1 stream,const IngressClassifiedPrefixCutV1& cut) {
  if (cut.sequence) return false;
  if (!cut.byte_size) return !cut.crc32;
  if (cut.byte_size!=kV10FrameSize) return false;
  const auto frame=encode_strict_trade_policy(stream);
  return cut.crc32==checksum(frame.data(),frame.size());
}

bool ExecutionIngressJournal::validates_source_genesis_cut(
    const IngressClassifiedPrefixCutV1& cut) const {
  return healthy() && valid_source_genesis_cut(stream_,cut) &&
         (!cut.byte_size || strict_policy_offset_==0) &&
         validated_wal_cut().has_value();
}

IngressAppendResult ExecutionIngressJournal::append(
    const TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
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

IngressAppendResult ExecutionIngressJournal::append_cancel_confirmed(
    const contracts::ExternalCancelConfirmedV1& input) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  const auto fact=input;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || descriptor_<0)
    return {IngressAppendStatus::NotHealthy,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  if (!wal_cut_matches()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (pending_)
    return {IngressAppendStatus::BusinessPending,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  if (!fact.valid() || fact.envelope.tenant_id!=stream_.tenant_id ||
      fact.envelope.producer_id!=stream_.producer_id ||
      fact.envelope.partition_key!=stream_.partition_key)
    return {IngressAppendStatus::Invalid,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  const auto sequence=fact.envelope.producer_sequence;
  const auto prior=ledger_.cancel_snapshot();
  if (sequence<=last_durable_sequence_) {
    const auto old=std::find_if(prior.begin(),prior.end(),
        [sequence](const auto& item) {
          return item.envelope.producer_sequence==sequence;
        });
    if (old!=prior.end() && *old==fact)
      return {IngressAppendStatus::Replay,AckLevel::BusinessApplied,
              AppendStatus::Replay};
    return {event_sequences_.count(fact.envelope.event_id) ||
            old!=prior.end() ? IngressAppendStatus::IdentityConflict :
                               IngressAppendStatus::OutOfOrder,
            AckLevel::TransportAccepted,AppendStatus::IdentityConflict};
  }
  if (last_durable_sequence_!=0 && sequence-last_durable_sequence_>1) {
    if (!gap_state_) {
      gap_state_=GapBackfillState{last_durable_sequence_+1,sequence,0,0,0};
      if (!persist_gap()) {
        fail(JournalRecoveryStatus::IoError);
        return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
                AppendStatus::Invalid};
      }
    }
    return {IngressAppendStatus::SequenceGap,AckLevel::TransportAccepted,
            AppendStatus::SequenceGap};
  }
  if (event_sequences_.count(fact.envelope.event_id))
    return {IngressAppendStatus::IdentityConflict,AckLevel::TransportAccepted,
            AppendStatus::IdentityConflict};
  for (const auto& old:prior)
    if (old.envelope.tenant_id==fact.envelope.tenant_id &&
        old.venue_id==fact.venue_id &&
        old.venue_session_id==fact.venue_session_id &&
        old.cancel_ack_id==fact.cancel_ack_id)
      return {IngressAppendStatus::ExecutionConflict,
              AckLevel::TransportAccepted,AppendStatus::ExecutionConflict};
  const auto frame=encode_cancel(fact,stream_.epoch);
  // Reserve both indexes before writing. No allocation may separate
  // publishing the cancellation in the ledger from its complete prefix.
  decltype(event_sequences_) staged;
  staged.emplace(fact.envelope.event_id,sequence);
  decltype(complete_prefixes_) boundary;
  if ((last_classified_sequence_==0 && raw_corrections_.empty()) ||
      sequence==last_classified_sequence_+1)
    boundary.try_emplace(sequence);
  if (frame.size()!=kV5FrameSize ||
      !same_file_at_path(descriptor_,path_) ||
      !journal_write_exact_v1(descriptor_,frame.data(),frame.size()) ||
      ingress_commit_sync_v1(&before_sync_,descriptor_)!=0 ||
      !same_file_at_path(descriptor_,path_)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!advance_wal_cut(frame)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  last_durable_sequence_=sequence;
  if (!event_sequences_.insert(staged.extract(staged.begin())).inserted) {
    fail(JournalRecoveryStatus::BusinessConflict);
    return {IngressAppendStatus::IdentityConflict,AckLevel::DurableCommitted,
            AppendStatus::IdentityConflict};
  }
  if (gap_state_ && gap_state_->expected_sequence==sequence && !clear_gap()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  AppendStatus applied;
  try {
    applied=ledger_.append_cancel_internal(fact);
  } catch (const std::bad_alloc&) {
    // The frame is durable, but this writer cannot apply it on retry.
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  if (applied!=AppendStatus::Added) {
    fail(JournalRecoveryStatus::BusinessConflict);
    return {status_for(applied),AckLevel::DurableCommitted,applied};
  }
  if (!boundary.empty()) {
    boundary.begin()->second=*observed_wal_cut_;
    auto inserted=complete_prefixes_.insert(boundary.extract(boundary.begin()));
    if (!inserted.inserted) inserted.position->second=*observed_wal_cut_;
    last_classified_sequence_=sequence;
  }
  return {IngressAppendStatus::DurableCommitted,AckLevel::BusinessApplied,
          AppendStatus::Added};
}

IngressAppendResult ExecutionIngressJournal::append_non_economic(
    const runtime::EventEnvelopeV1& envelope) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  TradeReportV1 report{};
  report.envelope = envelope;
  const auto committed = commit_record({report, false});
  if (committed.status != IngressAppendStatus::DurableCommitted) {
    return committed;
  }
  return apply_committed();
}

IngressAppendResult ExecutionIngressJournal::commit_raw_correction(
    const ExecutionCorrectionV2& input) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  const auto correction=input;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || descriptor_<0)
    return {IngressAppendStatus::NotHealthy,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  if (!wal_cut_matches()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (pending_)
    return {IngressAppendStatus::BusinessPending,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  if (!ExecutionCorrectionLedgerV2::valid_event(correction) ||
      correction.tenant_id!=stream_.tenant_id ||
      correction.producer_id!=stream_.producer_id ||
      correction.source_key.partition_key!=stream_.partition_key ||
      correction.source_epoch!=stream_.epoch)
    return {IngressAppendStatus::Invalid,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  const auto sequence=correction.producer_sequence;
  if (sequence<=last_durable_sequence_) {
    if (const auto* prior=correction_at(raw_corrections_,sequence))
      return {prior->tie()==correction.tie() ? IngressAppendStatus::Replay :
              IngressAppendStatus::IdentityConflict,
              prior->tie()==correction.tie() ? AckLevel::DurableCommitted :
              AckLevel::TransportAccepted,AppendStatus::Invalid};
    return {event_sequences_.count(correction.source_event_id) ?
                IngressAppendStatus::IdentityConflict :
                IngressAppendStatus::OutOfOrder,
            AckLevel::TransportAccepted,AppendStatus::Invalid};
  }
  if (last_durable_sequence_!=0 &&
      sequence-last_durable_sequence_>1) {
    if (!gap_state_) {
      gap_state_=GapBackfillState{last_durable_sequence_+1,sequence,0,0,0};
      if (!persist_gap()) {
        fail(JournalRecoveryStatus::IoError);
        return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
                AppendStatus::Invalid};
      }
    }
    return {IngressAppendStatus::SequenceGap,AckLevel::TransportAccepted,
            AppendStatus::SequenceGap};
  }
  if (event_sequences_.count(correction.source_event_id))
    return {IngressAppendStatus::IdentityConflict,AckLevel::TransportAccepted,
            AppendStatus::IdentityConflict};
  const auto frame=encode_correction(correction);
  // Stage both map nodes and grow the vector before appending. Publication
  // after sync must not allocate or consult the caller's object again.
  decltype(event_sequences_) staged;
  staged.emplace(correction.source_event_id,sequence);
  decltype(raw_correction_cuts_) cut;
  cut.try_emplace(correction.source_key);
  static_assert(std::is_nothrow_copy_constructible_v<ExecutionCorrectionV2>);
  if (raw_corrections_.size()==raw_corrections_.capacity()) {
    const auto size=raw_corrections_.size();
    raw_corrections_.reserve(std::min(raw_corrections_.max_size(),size*2+1));
    if (size==raw_corrections_.capacity()) throw std::bad_alloc{};
  }
  if ((frame.size()!=kV3FrameSize && frame.size()!=kV4FrameSize) ||
      !same_file_at_path(descriptor_,path_) ||
      !journal_write_exact_v1(descriptor_,frame.data(),frame.size()) ||
      ingress_commit_sync_v1(&before_sync_,descriptor_)!=0 ||
      !same_file_at_path(descriptor_,path_)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!advance_wal_cut(frame)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  last_durable_sequence_=sequence;
  cut.begin()->second=*observed_wal_cut_;
  if (!event_sequences_.insert(staged.extract(staged.begin())).inserted ||
      !raw_correction_cuts_.insert(cut.extract(cut.begin())).inserted) {
    fail(JournalRecoveryStatus::BusinessConflict);
    return {IngressAppendStatus::IdentityConflict,AckLevel::DurableCommitted,
            AppendStatus::IdentityConflict};
  }
  raw_corrections_.push_back(correction);
  if (gap_state_ && gap_state_->expected_sequence==sequence && !clear_gap()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  return {IngressAppendStatus::DurableCommitted,AckLevel::DurableCommitted,
          AppendStatus::Invalid};
}

void ExecutionIngressJournal::recompute_classified_sequence() {
  // The unique producer events form one contiguous range, possibly starting
  // above 1. Only unresolved corrections and a pending last report can hold
  // the frontier back. No ledger snapshots or per-event nodes are needed.
  if (event_sequences_.empty()) return;
  const auto first=last_durable_sequence_-(event_sequences_.size()-1);
  auto next=std::ranges::upper_bound(raw_corrections_,last_classified_sequence_,
                                     {},&ExecutionCorrectionV2::producer_sequence);
  while (next!=raw_corrections_.end() &&
         classified_correction_cuts_.contains(next->producer_sequence))
    ++next;
  const auto through=next==raw_corrections_.end() ?
      last_durable_sequence_-(pending_ ? 1 : 0) : next->producer_sequence-1;
  last_classified_sequence_=through<first ? 0 : through;
}

RawCorrectionClassificationStatusV1
ExecutionIngressJournal::classify_raw_correction(
    const ExecutionCorrectionV2& input,
    const DurableCorrectionJournalV2& logical) {
  if (runtime::HotPathIoScopeV1::active()) return RawCorrectionClassificationStatusV1::EvidenceUnavailable;
  const auto event=input;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  using Status=RawCorrectionClassificationStatusV1;
  if (!healthy_ || descriptor_<0 || !path_identity_matches())
    return Status::NotHealthy;
  if (!wal_cut_matches()) return Status::EvidenceUnavailable;
  const auto* raw=correction_at(raw_corrections_,event.producer_sequence);
  if (!raw) return Status::MissingRaw;
  if (raw->tie()!=event.tie()) return Status::IdentityConflict;
  const auto raw_cut=validated_raw_correction_cut(event);
  if (!raw_cut) return Status::EvidenceUnavailable;
  const auto existing=classified_correction_cuts_.find(
      event.producer_sequence);
  if (existing!=classified_correction_cuts_.end()) {
    const auto observed=logical.journal_position();
    if (!observed) return Status::EvidenceUnavailable;
    const auto& expected=existing->second;
    if ((*observed)[0]!=expected[0] || (*observed)[1]!=expected[1] ||
        (*observed)[2]<expected[2])
      return Status::IdentityConflict;
    // A reconciliation callback may have removed the classification
    // marker while leaving the entire raw correction prefix intact.
    return logical.validated_durable_cut(event,expected) &&
           (recovered_reconciliations_.empty() || wal_cut_matches())
        ? Status::Replay : Status::EvidenceUnavailable;
  }
  const auto logical_cut=logical.validated_durable_cut(event);
  if (!logical_cut) return Status::EvidenceUnavailable;
  const auto frame=encode_classification(event,*logical_cut);
  struct stat before{},after{};
  if (frame.size()!=kV6FrameSize || !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      !logical.path_identity_matches()) {
    fail(JournalRecoveryStatus::IoError);
    return Status::IoError;
  }
  const auto wal_identity=file_identity();
  const auto observed=wal_identity ?
      observed_raw_corrections(path_,stream_,*wal_identity,
          reconciliation_verifier_,recovery_admission_) :
      std::nullopt;
  const bool same_raw=observed &&
      observed->size()==raw_corrections_.size() &&
      std::equal(observed->begin(),observed->end(),
          raw_corrections_.begin(),[](const auto& a,const auto& b) {
            return a.tie()==b.tie();
          });
  const auto prefix_crc=checksum_prefix(
      descriptor_,static_cast<std::uint64_t>(before.st_size));
  if (!same_raw || !prefix_crc || !path_identity_matches())
    return Status::EvidenceUnavailable;
  if (observed_wal_cut_->size!=static_cast<std::uint64_t>(before.st_size) ||
      observed_wal_cut_->checksum!=*prefix_crc)
    return Status::EvidenceUnavailable;
  // Stage both nodes before the marker can be durable. Subsequent replay
  // must never find a classification whose visibility was only half applied.
  decltype(classified_correction_cuts_) staged;
  staged.emplace(event.producer_sequence,*logical_cut);
  decltype(complete_prefixes_) boundary;
  boundary.try_emplace(last_durable_sequence_);
  if (!journal_write_exact_v1(descriptor_,frame.data(),frame.size()) ||
      ingress_commit_sync_v1(&before_sync_,descriptor_)!=0 ||
      !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&after)!=0 ||
      after.st_dev!=before.st_dev || after.st_ino!=before.st_ino ||
      after.st_size-before.st_size!=
          static_cast<off_t>(frame.size())) {
    fail(JournalRecoveryStatus::IoError);
    return Status::IoError;
  }
  try {
    std::array<std::uint8_t,kV6FrameSize> written;
    const auto raw_after=validated_raw_correction_cut(event);
    const auto logical_after=logical.validated_durable_cut(event);
    const auto prefix_after=checksum_prefix(
        descriptor_,static_cast<std::uint64_t>(before.st_size));
    if (!journal_read_exact_v1(descriptor_,static_cast<std::uint64_t>(before.st_size),
            written.data(),written.size()) ||
        !std::equal(written.begin(),written.end(),frame.begin()) ||
        !raw_after || *raw_after!=*raw_cut || !logical_after ||
        *logical_after!=*logical_cut || !prefix_after ||
        *prefix_after!=*prefix_crc || !path_identity_matches() ||
        !advance_wal_cut(frame)) {
      fail(JournalRecoveryStatus::IoError);
      return Status::IoError;
    }
    if (!classified_correction_cuts_.insert(staged.extract(staged.begin())).inserted) {
      fail(JournalRecoveryStatus::BusinessConflict);
      return Status::IdentityConflict;
    }
    recompute_classified_sequence();
  } catch (const std::bad_alloc&) {
    // Revalidating the logical journal can allocate after the marker sync.
    // Only cold recovery can safely decide whether to expose this marker.
    fail(JournalRecoveryStatus::IoError);
    return Status::IoError;
  }
  if (last_durable_sequence_!=0 &&
      last_classified_sequence_==last_durable_sequence_ &&
      observed_wal_cut_) {
    boundary.begin()->second=*observed_wal_cut_;
    auto inserted=complete_prefixes_.insert(boundary.extract(boundary.begin()));
    if (!inserted.inserted) inserted.position->second=*observed_wal_cut_;
  }
  return Status::Classified;
}
std::optional<std::pair<std::uint64_t,std::uint32_t>>
ExecutionIngressJournal::validated_raw_correction_cut(
    const ExecutionCorrectionV2& input) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  // The input may alias raw_corrections_. A verifier is allowed to append.
  const auto event=input;
  if (!path_identity_matches() || !reconciliation_authority_matches())
    return std::nullopt;
  const auto found=raw_correction_cuts_.find(event.source_key);
  const auto* raw=correction_at(raw_corrections_,event.producer_sequence);
  if (found==raw_correction_cuts_.end() || !raw || raw->tie()!=event.tie()) return std::nullopt;
  const auto current=checksum_prefix(descriptor_,found->second.size);
  if (!current || *current!=found->second.checksum ||
      !path_identity_matches()) return std::nullopt;
  return std::pair{found->second.size,found->second.checksum};
}
std::optional<std::array<std::uint64_t,3>>
ExecutionIngressJournal::validated_classification_cut(
    const ExecutionCorrectionV2& input) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const auto event=input;
  const auto found=classified_correction_cuts_.find(event.producer_sequence);
  if (found==classified_correction_cuts_.end() ||
      !wal_cut_matches() || !validated_raw_correction_cut(event) ||
      (!recovered_reconciliations_.empty() && !wal_cut_matches()))
    return std::nullopt;
  return found->second;
}
std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_correction_visibility_cut(
    const ExecutionCorrectionV2& input) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const auto event=input;
  if (!validated_classification_cut(event)) return std::nullopt;
  // A classified event may have no complete prefix at its own raw
  // sequence when a marker was committed after later raw events.
  return validated_first_complete_prefix_covering(event.producer_sequence);
}
std::optional<std::array<std::uint64_t,3>>
ExecutionIngressJournal::observed_classification_cut(
    std::uint64_t sequence) const noexcept {
  const auto found=classified_correction_cuts_.find(sequence);
  if (!healthy_ || found==classified_correction_cuts_.end())
    return std::nullopt;
  return found->second;
}
bool ExecutionIngressJournal::recovered_via_reconciliation(
    std::uint64_t sequence) const noexcept {
  return healthy_ && has_recovered_reconciliation(sequence);
}
bool ExecutionIngressJournal::has_recovered_reconciliation(
    std::uint64_t sequence) const noexcept {
  const auto found=std::lower_bound(
      recovered_reconciliations_.begin(),recovered_reconciliations_.end(),
      sequence,[](const auto& entry,std::uint64_t target) {
        return entry.second.raw.sequence<target;
      });
  return found!=recovered_reconciliations_.end() &&
         found->second.raw.sequence==sequence;
}
bool ExecutionIngressJournal::reconciliation_authority_matches() const {
  for (const auto& [report,witness]:recovered_reconciliations_)
    if (!reconciliation_verifier_ ||
        !reconciliation_verifier_(report,witness)) return false;
  return true;
}
std::optional<std::pair<std::uint64_t,std::uint32_t>>
ExecutionIngressJournal::validated_wal_cut() const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  // External authority callbacks may change storage. Bracket them with
  // independent scans. With no callbacks a single complete byte comparison
  // binds both ends of this observation. Keep the original fallback intact.
  if ((!observed_wal_image_ || recovery_admission_ || !recovered_reconciliations_.empty()) &&
      (!wal_cut_matches() || !recovery_admission_matches() ||
       !reconciliation_authority_matches())) return std::nullopt;
  if (!wal_cut_matches()) return std::nullopt;
  return std::pair{observed_wal_cut_->size,observed_wal_cut_->checksum};
}
bool ExecutionIngressJournal::validates_recovery_admission() const {
  if (runtime::HotPathIoScopeV1::active()) return false;
  return healthy() && recovery_admission_matches();
}
bool ExecutionIngressJournal::recovery_admission_matches() const {
  if (!recovery_admission_) return true;
  for (const auto& report:ledger_.snapshot()) {
    if (!has_recovered_reconciliation(report.envelope.producer_sequence) &&
        !recovery_admission_(report)) return false;
  }
  return true;
}
bool ExecutionIngressJournal::observed_wal_matches_disk() const {
  return !runtime::HotPathIoScopeV1::active() && healthy() && wal_cut_matches();
}
bool ExecutionIngressJournal::observed_wal_matches_disk(
    const std::pair<std::uint64_t,std::uint32_t>& expected_cut) const {
  return observed_wal_cut_ &&
         observed_wal_cut_->size==expected_cut.first &&
         observed_wal_cut_->checksum==expected_cut.second &&
         observed_wal_matches_disk();
}
bool ExecutionIngressJournal::durable_report_matches(
    const TradeReportV1& report) const {
  if (!healthy_ || descriptor_<0 || !report.envelope.valid() ||
      !matches_stream(report,stream_) || !path_identity_matches() ||
      !validated_wal_cut()) return false;
  const auto expected=encode(report,stream_.epoch,true);
  if (pending_ && pending_->economic &&
      encode(pending_->report,stream_.epoch,true)==expected)
    return true;
  const auto prior=ledger_.find(runtime::identity_of(report.envelope));
  return prior && encode(*prior,stream_.epoch,true)==expected;
}
std::optional<std::uint64_t> ExecutionIngressJournal::reconciled_external_reservation(
    const TradeReportV1& report) const {
  return reconciled_external_reservation(report,nullptr);
}
std::optional<std::uint64_t> ExecutionIngressJournal::reconciled_external_reservation(
    const TradeReportV1& report,
    const IngressReconciliationVerifierV1& additional_verifier) const {
  if (!additional_verifier) return std::nullopt;
  return reconciled_external_reservation(report,&additional_verifier);
}
std::optional<std::uint64_t> ExecutionIngressJournal::reconciled_external_reservation(
    const TradeReportV1& report,
    const IngressReconciliationVerifierV1* additional_verifier) const {
  if (!reconciliation_verifier_ || !durable_report_matches(report))
    return std::nullopt;
  const auto sequence=report.envelope.producer_sequence;
  for (const auto& [saved,witness]:recovered_reconciliations_) {
    if (saved.envelope.producer_sequence!=sequence) continue;
    const auto verified=reconciliation_verifier_(saved,witness);
    const auto reservation_id=verified.external_reservation_id();
    if (!verified || !reservation_id) return std::nullopt;
    if (additional_verifier) {
      const auto additional=(*additional_verifier)(saved,witness);
      if (!additional || additional.external_reservation_id()!=reservation_id)
        return std::nullopt;
    }
    if (!wal_cut_matches()) return std::nullopt;
    return reservation_id;
  }
  return std::nullopt;
}
std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_complete_prefix_cut() const {
  const auto wal=validated_wal_cut();
  const auto found=complete_prefixes_.find(last_durable_sequence_);
  if (!wal || last_durable_sequence_==0 ||
      last_classified_sequence_!=last_durable_sequence_ ||
      found==complete_prefixes_.end())
    return std::nullopt;
  const auto& boundary=found->second;
  if (boundary.size==wal->first) {
    if (boundary.checksum!=wal->second) return std::nullopt;
  } else if (strict_policy_offset_!=boundary.size || boundary.size>wal->first ||
             wal->first-boundary.size!=kV10FrameSize) return std::nullopt;
  return IngressClassifiedPrefixCutV1{
      last_durable_sequence_,wal->first,wal->second};
}
std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_head_for_prefix(
    const IngressClassifiedPrefixCutV1& requested) const {
  const auto prefix=requested;
  const auto head=validated_complete_prefix_cut();
  if (!head || prefix!=requested || head->sequence<prefix.sequence) return std::nullopt;
  // The complete-cut read just matched every WAL byte and checked its
  // identity on both sides. The index binds shorter boundaries to that
  // same image. Keep independent reads across all callbacks.
  if (healthy_ && observed_wal_image_ && !pending_ && !gap_state_ &&
      !strict_trade_history_ && !strict_policy_offset_ && raw_corrections_.empty() &&
      !before_sync_ && !recovery_admission_ && !reconciliation_verifier_ &&
      recovered_reconciliations_.empty()) {
    const auto found=complete_prefixes_.find(prefix.sequence);
    if (found==complete_prefixes_.end() || !prefix.sequence || !prefix.byte_size ||
        prefix.byte_size>head->byte_size || found->second.size!=prefix.byte_size ||
        found->second.checksum!=prefix.crc32) return std::nullopt;
    return head;
  }
  return validates_complete_prefix_cut(requested) ? head : std::nullopt;
}
std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_first_complete_prefix_covering(
    std::uint64_t sequence) const {
  // The producer stream may start above 1. A later complete boundary
  // cannot attest to records that predate the first durable sequence.
  if (runtime::HotPathIoScopeV1::active() || !sequence ||
      sequence>last_durable_sequence_ ||
      last_durable_sequence_-sequence>=event_sequences_.size())
    return std::nullopt;
  const auto boundary=complete_prefixes_.lower_bound(sequence);
  if (boundary==complete_prefixes_.end()) return std::nullopt;
  return validated_classified_prefix_cut(boundary->first);
}
std::optional<IngressClassifiedPrefixCutV1>
ExecutionIngressJournal::validated_classified_prefix_cut(
    std::uint64_t sequence) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  if ((pending_ && pending_->raw_unclassified) ||
      !sequence || sequence>last_classified_sequence_) return std::nullopt;
  const auto found=complete_prefixes_.find(sequence);
  if (found==complete_prefixes_.end() || !found->second.size) return std::nullopt;
  const auto boundary=found->second;
  if (!observed_wal_image_ || recovery_admission_ || !recovered_reconciliations_.empty()) {
    if (!wal_cut_matches()) return std::nullopt;
    const auto crc=checksum_prefix(descriptor_,boundary.size);
    if (!crc || *crc!=boundary.checksum) return std::nullopt;
  }
  const IngressClassifiedPrefixCutV1 cut{sequence,boundary.size,boundary.checksum};
  return validates_complete_prefix_cut(cut) ?
      std::optional{cut} : std::nullopt;
}
std::optional<std::vector<IngressClassifiedPrefixCutV1>>
ExecutionIngressJournal::validated_classified_prefix_cuts(
    std::uint64_t* bytes_scanned) const {
  if (bytes_scanned) *bytes_scanned=0;
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  struct stat before{},after{};
  if (!healthy_ || (pending_ && pending_->raw_unclassified) ||
      !observed_wal_cut_ || descriptor_<0 ||
      !recovery_admission_matches() ||
      !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=observed_wal_cut_->size)
    return std::nullopt;
  std::vector<IngressClassifiedPrefixCutV1> cuts;
  cuts.reserve(complete_prefixes_.size());
  const auto limit=observed_wal_cut_->size;
  const auto checksum=observed_wal_cut_->checksum;
  const auto fingerprint=observed_wal_fingerprint_;
  // Bound the number of reads by file size. Split in memory at each
  // classification boundary and verify the entire suffix as well.
  const auto scan=[&] {
    if (!healthy_ || !observed_wal_cut_ || observed_wal_cut_->size!=limit ||
        observed_wal_cut_->checksum!=checksum || observed_wal_fingerprint_!=fingerprint ||
        (observed_wal_image_ && observed_wal_image_->size()!=limit)) return false;
    cuts.clear();
    std::array<std::uint8_t,64*1024> bytes;
    std::uint64_t at{};
    runtime::JournalCrc32V1 running;
    auto actual=kFingerprintSeed;
    auto next=complete_prefixes_.begin();
    while (at<limit) {
      const auto wanted=static_cast<std::size_t>(
          std::min<std::uint64_t>(bytes.size(),limit-at));
      const auto count=::pread(descriptor_,bytes.data(),wanted,static_cast<off_t>(at));
      if (count<0 && errno==EINTR) continue;
      if (count<=0) return false;
      const auto read=static_cast<std::size_t>(count);
      if (bytes_scanned) *bytes_scanned+=read;
      if (observed_wal_image_ &&
          !std::equal(bytes.data(),bytes.data()+read,observed_wal_image_->data()+at))
        return false;
      update_fingerprint(actual,bytes.data(),read);
      const auto end=at+read;
      auto rest=std::span(bytes).first(read);
      while (next!=complete_prefixes_.end() && next->second.size<=end) {
        const auto& [sequence,boundary]=*next;
        if (!sequence || sequence>last_classified_sequence_ || boundary.size<=at) return false;
        const auto part=static_cast<std::size_t>(boundary.size-at);
        running.update(rest.first(part));
        if (running.value()!=boundary.checksum) return false;
        cuts.push_back({sequence,boundary.size,running.value()});
        rest=rest.subspan(part);
        at=boundary.size;
        ++next;
      }
      running.update(rest);
      at=end;
    }
    return next==complete_prefixes_.end() && running.value()==checksum && actual==fingerprint;
  };
  // Never publish the pre-callback observation if the authority verifier
  // was able to run external code. Timestamps can veto, not attest bytes.
  const bool callbacks=recovery_admission_ || !recovered_reconciliations_.empty();
  if (!scan() || !recovery_admission_matches() || !reconciliation_authority_matches() ||
      (callbacks && !scan()) ||
      !same_file_at_path(descriptor_,path_) ||
      ::fstat(descriptor_,&after)!=0 ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size)
    return std::nullopt;
#ifdef __APPLE__
  if (before.st_mtimespec.tv_sec!=after.st_mtimespec.tv_sec ||
      before.st_mtimespec.tv_nsec!=after.st_mtimespec.tv_nsec ||
      before.st_ctimespec.tv_sec!=after.st_ctimespec.tv_sec ||
      before.st_ctimespec.tv_nsec!=after.st_ctimespec.tv_nsec)
#else
  if (before.st_mtim.tv_sec!=after.st_mtim.tv_sec ||
      before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
      before.st_ctim.tv_sec!=after.st_ctim.tv_sec ||
      before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec)
#endif
    return std::nullopt;
  return cuts;
}
bool ExecutionIngressJournal::validates_complete_prefix_cut(
    const IngressClassifiedPrefixCutV1& requested) const {
  if (runtime::HotPathIoScopeV1::active()) return false;
  // Bind validation to the caller's original cut, even if an authority
  // callback also has a mutable reference to that request.
  const auto cut=requested;
  const auto unchanged=[&] {
    return requested==cut;
  };
  const auto found=complete_prefixes_.find(cut.sequence);
  if ((pending_ && pending_->raw_unclassified) ||
      cut.sequence==0 || cut.byte_size==0 ||
      found==complete_prefixes_.end() ||
      (found->second.size!=cut.byte_size &&
       (strict_policy_offset_!=found->second.size || cut.byte_size<found->second.size ||
        cut.byte_size-found->second.size!=kV10FrameSize)))
    return false;
  // The verified image and its protocol CRC were built from identical
  // canonical bytes during replay or append. An exact whole-file comparison
  // proves a full-length cut without an extra scan for its checksum.
  if (observed_wal_image_ && observed_wal_cut_ && cut.byte_size==observed_wal_cut_->size) {
    if (cut.crc32!=observed_wal_cut_->checksum) return false;
    const auto wal=validated_wal_cut();
    return wal && wal->first==cut.byte_size && wal->second==cut.crc32 && unchanged();
  }
  // A complete byte comparison also proves a shorter classified prefix.
  // The classified CRC comes from that same image. A V10 policy marker
  // may extend the boundary without advancing its sequence, in which case
  // the original CRC does not cover the extension. Keep independent scans
  // across external callbacks and without a complete reference image.
  if (observed_wal_image_ && observed_wal_cut_ && !recovery_admission_ &&
      recovered_reconciliations_.empty() &&
      observed_wal_image_->size()==observed_wal_cut_->size &&
      cut.byte_size<observed_wal_image_->size()) {
    const auto crc=found->second.size==cut.byte_size ? found->second.checksum :
        runtime::journal_crc32_v1(std::span(*observed_wal_image_).first(cut.byte_size));
    return crc==cut.crc32 &&
           validated_wal_cut().has_value() && unchanged();
  }
  if (!wal_cut_matches()) return false;
  const auto crc=checksum_prefix(descriptor_,cut.byte_size);
  return crc && *crc==cut.crc32 && validated_wal_cut().has_value() && unchanged();
}

bool ExecutionIngressJournal::can_append_fresh_trade(const TradeReportV1& report) const {
  const auto& event=report.envelope;
  if (runtime::HotPathIoScopeV1::active() || !healthy_ || !wal_cut_matches() ||
      recovery_admission_ || strict_trade_history_ || pending_ || gap_state_ ||
      !matches_stream(report,stream_) || !ExecutionFactLedger::valid(report) ||
      event.producer_sequence<=last_durable_sequence_ ||
      (last_durable_sequence_ && event.producer_sequence-last_durable_sequence_!=1) ||
      event_sequences_.contains(event.event_id)) return false;
  return !ledger_.has_execution(report);
}

IngressAppendResult ExecutionIngressJournal::commit_durable(
    const TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (recovery_admission_ || strict_trade_history_)
    return {IngressAppendStatus::AdmissionUnavailable,
            AckLevel::TransportAccepted,AppendStatus::Invalid};
  return commit_record({report, true});
}

IngressAppendResult ExecutionIngressJournal::commit_raw_trade(
    const TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  // An exact, already classified replay neither appends nor advances any
  // cut. Revalidate its source without waiting on another writer's fence.
  if (owner_pid_==::getpid() && recovery_admission_ && !pending_ &&
      report.envelope.producer_sequence<=last_classified_sequence_) {
    const auto prior=ledger_.find(runtime::identity_of(report.envelope));
    if (prior && ExecutionFactLedger::identical(*prior,report)) {
      if (!healthy_ || descriptor_<0)
        return {IngressAppendStatus::NotHealthy,
                AckLevel::TransportAccepted,AppendStatus::Invalid};
      if (!durable_report_matches(report)) {
        if (!wal_cut_matches()) {
          fail(JournalRecoveryStatus::IoError);
          return {IngressAppendStatus::IoError,
                  AckLevel::TransportAccepted,AppendStatus::Invalid};
        }
        return {IngressAppendStatus::AdmissionUnavailable,
                AckLevel::TransportAccepted,AppendStatus::Invalid};
      }
      return {IngressAppendStatus::Replay,AckLevel::BusinessApplied,
              AppendStatus::Replay};
    }
  }
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!recovery_admission_)
    return {IngressAppendStatus::AdmissionUnavailable,
            AckLevel::TransportAccepted,AppendStatus::Invalid};
  return commit_record({report,false,true});
}

IngressAppendResult ExecutionIngressJournal::quarantine_trade(
    const TradeReportV1& report) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (report.envelope.producer_sequence<=last_durable_sequence_)
    return {IngressAppendStatus::OutOfOrder,AckLevel::TransportAccepted,
            AppendStatus::OutOfOrder};
  const auto result=commit_record({report,false,true});
  if (result.status==IngressAppendStatus::RawDurable)
    fail(JournalRecoveryStatus::UnclassifiedRaw);
  return result;
}

IngressAppendResult ExecutionIngressJournal::commit_record(const Record& record) {
  const auto& report = record.report;
  if (!healthy_ || descriptor_ < 0) {
    return {IngressAppendStatus::NotHealthy, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!wal_cut_matches()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (pending_) {
    const auto prior=pending_->raw_unclassified ?
        encode_raw_trade(pending_->report,stream_.epoch) :
        encode(pending_->report,stream_.epoch,pending_->economic);
    const auto candidate=record.raw_unclassified ?
        encode_raw_trade(report,stream_.epoch) :
        encode(report,stream_.epoch,record.economic);
    if (prior==candidate) {
      return {record.raw_unclassified ? IngressAppendStatus::RawDurable :
                  IngressAppendStatus::DurableCommitted,
              AckLevel::DurableCommitted,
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
    if (const auto* raw=correction_at(raw_corrections_,sequence))
      return {raw->source_event_id==report.envelope.event_id ?
                  IngressAppendStatus::IdentityConflict :
                  IngressAppendStatus::OutOfOrder,
              AckLevel::TransportAccepted,AppendStatus::Invalid};
    const auto informational = non_economic_.find(sequence);
    if (informational != non_economic_.end()) {
      TradeReportV1 stored{};
      stored.envelope = informational->second;
      if (!record.economic && !record.raw_unclassified &&
          encode(stored, stream_.epoch, false) ==
              encode(report, stream_.epoch, false)) {
        return {IngressAppendStatus::Replay, AckLevel::BusinessApplied,
                AppendStatus::Invalid};
      }
      const auto conflict = stored.envelope.event_id == report.envelope.event_id
                                ? IngressAppendStatus::IdentityConflict
                                : IngressAppendStatus::OutOfOrder;
      return {conflict, AckLevel::TransportAccepted, AppendStatus::Invalid};
    }
    if (record.raw_unclassified) {
      const auto prior=ledger_.find(runtime::identity_of(report.envelope));
      if (prior && ExecutionFactLedger::identical(*prior,report))
        return {IngressAppendStatus::Replay,AckLevel::BusinessApplied,
                AppendStatus::Replay};
      if (prior || event_sequences_.count(report.envelope.event_id))
        return {IngressAppendStatus::IdentityConflict,
                AckLevel::TransportAccepted,AppendStatus::IdentityConflict};
      return {IngressAppendStatus::OutOfOrder,AckLevel::TransportAccepted,
              AppendStatus::OutOfOrder};
    }
    if (!record.economic) {
      return {IngressAppendStatus::OutOfOrder, AckLevel::TransportAccepted,
              AppendStatus::Invalid};
    }
    // A stale report may be replayed only if the WAL already supplied the
    // identical economic fact. append() would insert a missing older fact in
    // memory without a matching durable frame.
    const auto prior=ledger_.find(runtime::identity_of(report.envelope));
    if (prior && ExecutionFactLedger::identical(*prior,report))
      return {IngressAppendStatus::Replay,AckLevel::BusinessApplied,
              AppendStatus::Replay};
    if (prior || event_sequences_.count(report.envelope.event_id))
      return {IngressAppendStatus::IdentityConflict,AckLevel::TransportAccepted,
              AppendStatus::IdentityConflict};
    return {IngressAppendStatus::OutOfOrder,AckLevel::TransportAccepted,
            AppendStatus::OutOfOrder};
  }
  if (last_durable_sequence_ != 0 &&
      sequence - last_durable_sequence_ > 1) {
    if (!gap_state_) {
      gap_state_ = GapBackfillState{last_durable_sequence_ + 1, sequence, 0, 0, 0};
      if (!persist_gap()) {
        fail(JournalRecoveryStatus::IoError);
        return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
                AppendStatus::Invalid};
      }
    }
    return {IngressAppendStatus::SequenceGap, AckLevel::TransportAccepted,
            AppendStatus::SequenceGap};
  }
  if (event_sequences_.count(report.envelope.event_id) != 0) {
    return {IngressAppendStatus::IdentityConflict, AckLevel::TransportAccepted,
            AppendStatus::IdentityConflict};
  }

  const auto frame = record.raw_unclassified ?
      encode_raw_trade(report,stream_.epoch) :
      encode(report, stream_.epoch, record.economic);
  if (!same_file_at_path(descriptor_, path_)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (frame.size() != (record.raw_unclassified ?
          kV7FrameSize : kV2FrameSize)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  // Reserve the event node before the durable write. A failed allocation
  // can then be retried without an untracked frame at the end of the WAL.
  decltype(event_sequences_) staged;
  staged.emplace(report.envelope.event_id,sequence);
  const runtime::JournalCommitIoV1 commit_io{
      &before_sync_,nullptr,ingress_commit_sync_v1};
  if (runtime::journal_commit_bytes_v1(descriptor_,frame,commit_io)!=
      runtime::JournalCommitStatusV1::Durable) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!same_file_at_path(descriptor_, path_)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!advance_wal_cut(frame)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  last_durable_sequence_ = sequence;
  if (!event_sequences_.insert(staged.extract(staged.begin())).inserted) {
    fail(JournalRecoveryStatus::BusinessConflict);
    return {IngressAppendStatus::IdentityConflict,AckLevel::DurableCommitted,
            AppendStatus::IdentityConflict};
  }
  if (gap_state_ && gap_state_->expected_sequence==sequence && !clear_gap()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  pending_ = record;
  if (record.raw_unclassified) {
    strict_trade_history_=true;
    pending_raw_end_=observed_wal_cut_->size;
    pending_raw_crc_=checksum(frame.data(),frame.size());
    pending_raw_file_=file_identity();
  }
  return {record.raw_unclassified ? IngressAppendStatus::RawDurable :
              IngressAppendStatus::DurableCommitted,
          AckLevel::DurableCommitted,
          AppendStatus::Invalid};
}

IngressAppendResult ExecutionIngressJournal::classify_raw_trade() {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || descriptor_<0)
    return {IngressAppendStatus::NotHealthy,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  if (!pending_ || !pending_->raw_unclassified)
    return {IngressAppendStatus::BusinessPending,
            AckLevel::TransportAccepted,AppendStatus::Invalid};
  if (!recovery_admission_ || !recovery_admission_(pending_->report)) {
    fail(JournalRecoveryStatus::UnclassifiedRaw);
    return {IngressAppendStatus::AdmissionUnavailable,
            AckLevel::DurableCommitted,AppendStatus::Invalid};
  }
  if (!wal_cut_matches() || !same_file_at_path(descriptor_,path_)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  const auto& envelope=pending_->report.envelope;
  const auto marker=encode_economic_marker(stream_.epoch,envelope.event_id,
      envelope.producer_sequence,pending_raw_end_,pending_raw_crc_);
  if (!journal_write_exact_v1(descriptor_,marker.data(),marker.size()) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 ||
      !same_file_at_path(descriptor_,path_) || !advance_wal_cut(marker)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  if (!recovery_admission_(pending_->report)) {
    fail(JournalRecoveryStatus::SourceMismatch);
    return {IngressAppendStatus::AdmissionUnavailable,
            AckLevel::DurableCommitted,AppendStatus::Invalid};
  }
  pending_->raw_unclassified=false;
  pending_->economic=true;
  pending_raw_end_=0;
  pending_raw_crc_=0;
  return apply_committed();
}

IngressAppendResult ExecutionIngressJournal::reconcile_unclassified_raw(
    const IngressReconciliationWitnessV1& witness) {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  const auto rejected=[] {
    return IngressAppendResult{IngressAppendStatus::AdmissionUnavailable,
        AckLevel::DurableCommitted,AppendStatus::Invalid};
  };
  if (healthy_ || descriptor_>=0 ||
      recovery_status_!=JournalRecoveryStatus::UnclassifiedRaw ||
      !pending_ || !pending_->raw_unclassified ||
      !reconciliation_verifier_ || !valid_witness_shape(witness))
    return rejected();
  const auto current=validated_unclassified_raw_cut();
  if (!current || !same_raw_cut(*current,witness.raw) ||
      !reconciliation_verifier_(pending_->report,witness))
    return rejected();
  descriptor_=::open(path_.c_str(),O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW);
  if (descriptor_<0 || ::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  if (!reconciled_raw_matches_file(descriptor_,path_,stream_,
          pending_->report,pending_raw_end_,pending_raw_crc_,witness,true) ||
      !reconciliation_verifier_(pending_->report,witness) ||
      !wal_cut_matches()) {
    fail(JournalRecoveryStatus::SourceMismatch);
    return rejected();
  }
  const auto marker=encode_reconciliation_marker(witness);
  if (!journal_write_exact_v1(descriptor_,marker.data(),marker.size()) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 ||
      !same_file_at_path(descriptor_,path_) ||
      !advance_wal_cut(marker)) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::DurableCommitted,
            AppendStatus::Invalid};
  }
  if (!reconciled_raw_matches_file(descriptor_,path_,stream_,
          pending_->report,pending_raw_end_,pending_raw_crc_,witness,false) ||
      !reconciliation_verifier_(pending_->report,witness) ||
      !wal_cut_matches()) {
    fail(JournalRecoveryStatus::SourceMismatch);
    return rejected();
  }
  // The old failed Journal has discarded earlier in-memory facts. A new
  // verifier-bound recovery must replay the whole prefix before use.
  fail(JournalRecoveryStatus::UnclassifiedRaw);
  return {IngressAppendStatus::ReconciliationCommitted,
          AckLevel::DurableCommitted,AppendStatus::Invalid};
}

IngressAppendResult ExecutionIngressJournal::apply_committed() {
  if (runtime::HotPathIoScopeV1::active()) return denied_on_hot_path;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || descriptor_ < 0) {
    return {IngressAppendStatus::NotHealthy,
            pending_ ? AckLevel::DurableCommitted : AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!wal_cut_matches()) {
    fail(JournalRecoveryStatus::IoError);
    return {IngressAppendStatus::IoError,AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (!pending_) {
    return {IngressAppendStatus::BusinessPending, AckLevel::TransportAccepted,
            AppendStatus::Invalid};
  }
  if (pending_->raw_unclassified)
    return {IngressAppendStatus::AdmissionUnavailable,
            AckLevel::DurableCommitted,AppendStatus::Invalid};
  // Allocate the boundary before applying the fact. A failed allocation
  // must not turn a retry of a durable pending report into a false replay.
  const auto& envelope=pending_->report.envelope;
  const auto sequence=envelope.producer_sequence;
  const bool advance=(last_classified_sequence_==0 && raw_corrections_.empty()) ||
      sequence==last_classified_sequence_+1;
  decltype(complete_prefixes_) boundary;
  if (advance && sequence==last_durable_sequence_ && observed_wal_cut_)
    boundary.emplace(sequence,*observed_wal_cut_);

  const bool economic=pending_->economic;
  if (economic) {
    const auto applied = ledger_.append_internal(pending_->report, false);
    if (applied != AppendStatus::Added) {
      quarantined_report_ = pending_->report;
      quarantine_reason_ = applied;
      struct stat info {};
      if (::fstat(descriptor_, &info) == 0 &&
          info.st_size >= static_cast<off_t>(kV2FrameSize)) {
        quarantined_offset_ = static_cast<std::uint64_t>(info.st_size) -
                              kV2FrameSize;
        quarantine_offset_known_ = true;
      }
      const bool persisted = persist_quarantine(pending_->report, applied);
      fail(persisted ? JournalRecoveryStatus::BusinessConflict
                     : JournalRecoveryStatus::IoError);
      if (!persisted) {
        return {IngressAppendStatus::IoError, AckLevel::DurableCommitted, applied};
      }
      return {status_for(applied), AckLevel::DurableCommitted, applied};
    }
  } else {
    non_economic_.emplace(sequence,envelope);
  }
  // Both maps use the same allocator and integral keys. Transfer the node
  // without any further allocation once the ledger has accepted the fact.
  if (!boundary.empty()) {
    auto inserted=complete_prefixes_.insert(boundary.extract(boundary.begin()));
    if (!inserted.inserted) inserted.position->second=inserted.node.mapped();
  }
  if (advance) last_classified_sequence_=sequence;
  pending_.reset();
  return {economic ? IngressAppendStatus::BusinessApplied :
                     IngressAppendStatus::ClassifiedNonEconomic,
          AckLevel::BusinessApplied, economic ? AppendStatus::Added : AppendStatus::Invalid};
}

std::uint64_t ExecutionIngressJournal::last_durable_sequence() const noexcept {
  return last_durable_sequence_;
}

std::uint64_t ExecutionIngressJournal::last_classified_sequence() const noexcept {
  return last_classified_sequence_;
}
std::optional<std::vector<std::pair<std::uint64_t,bool>>>
ExecutionIngressJournal::observed_classification_tail() const {
  if (!path_identity_matches() ||
      last_classified_sequence_>last_durable_sequence_)
    return std::nullopt;
  std::map<std::uint64_t,bool> ordered;
  const auto insert=[&](std::uint64_t sequence,bool raw) {
    return sequence<=last_classified_sequence_ ||
        ordered.emplace(sequence,raw).second;
  };
  for (const auto& event:raw_corrections_)
    if (!insert(event.producer_sequence,true)) return std::nullopt;
  for (const auto& report:ledger_.snapshot())
    if (!insert(report.envelope.producer_sequence,false))
      return std::nullopt;
  for (const auto& fact:ledger_.cancel_snapshot())
    if (!insert(fact.envelope.producer_sequence,false))
      return std::nullopt;
  for (const auto& [sequence,envelope]:non_economic_) {
    (void)envelope;
    if (!insert(sequence,false)) return std::nullopt;
  }
  std::vector<std::pair<std::uint64_t,bool>> result;
  // A zero watermark denotes no classified events, even for a stream
  // that begins above one. Require every durable tail event to be present.
  std::uint64_t expected=last_classified_sequence_ ?
      last_classified_sequence_ : last_durable_sequence_-event_sequences_.size();
  for (const auto& [sequence,raw]:ordered) {
    if (expected==UINT64_MAX || sequence!=expected+1)
      return std::nullopt;
    result.emplace_back(sequence,raw);
    expected=sequence;
  }
  if (expected!=last_durable_sequence_) return std::nullopt;
  return result;
}

const ExecutionFactLedger& ExecutionIngressJournal::ledger() const noexcept {
  return ledger_;
}

bool ExecutionIngressJournal::healthy() const noexcept { return healthy_; }
bool ExecutionIngressJournal::path_identity_matches() const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return false;
  return healthy_ && descriptor_>=0 && same_file_at_path(descriptor_,path_);
}

std::optional<IngressFileIdentityV1>
ExecutionIngressJournal::file_identity() const noexcept {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0)
    return std::nullopt;
  return IngressFileIdentityV1{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino)};
}

JournalRecoveryStatus ExecutionIngressJournal::recovery_status() const noexcept {
  return recovery_status_;
}

const std::optional<TradeReportV1>&
ExecutionIngressJournal::quarantined_report() const noexcept {
  return quarantined_report_;
}

std::optional<AppendStatus> ExecutionIngressJournal::quarantine_reason() const noexcept {
  return quarantine_reason_;
}

const std::optional<GapBackfillState>&
ExecutionIngressJournal::gap_state() const noexcept {
  return gap_state_;
}

BackfillStatus ExecutionIngressJournal::next_backfill_request(
    std::uint64_t now_seconds) {
  if (runtime::HotPathIoScopeV1::active()) return BackfillStatus::IoError;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_) return BackfillStatus::IoError;
  if (!gap_state_) return BackfillStatus::NoGap;
  if (now_seconds == 0) return BackfillStatus::Wait;
  auto& gap = *gap_state_;
  if (gap.first_attempt_at != 0 &&
      now_seconds >= gap.first_attempt_at &&
      now_seconds - gap.first_attempt_at >= 60) return BackfillStatus::TimedOut;
  if (gap.attempts >= 3) return BackfillStatus::Exhausted;
  if (gap.attempts != 0 &&
      (now_seconds < gap.last_attempt_at ||
       now_seconds - gap.last_attempt_at < 5)) return BackfillStatus::Wait;
  if (gap.attempts == 0) gap.first_attempt_at = now_seconds;
  gap.last_attempt_at = now_seconds;
  ++gap.attempts;
  if (!persist_gap()) {
    fail(JournalRecoveryStatus::IoError);
    return BackfillStatus::IoError;
  }
  return BackfillStatus::Request;
}

BackfillStatus ExecutionIngressJournal::service_gap(
    BackfillTransport& transport, std::uint64_t now_seconds) {
  const auto status = next_backfill_request(now_seconds);
  if (status == BackfillStatus::Request) {
    const auto from = gap_state_->expected_sequence;
    const auto through = gap_state_->observed_sequence - 1;
    if (!transport.request_range(stream_, from, through)) {
      transport.alert(stream_, BackfillStatus::TransportFailed);
      return BackfillStatus::TransportFailed;
    }
  } else if (status == BackfillStatus::Exhausted ||
             status == BackfillStatus::TimedOut) {
    transport.alert(stream_, status);
  }
  return status;
}

RepairStatus ExecutionIngressJournal::prepare_repair_candidate(
    const TradeReportV1& correction,
    const std::filesystem::path& candidate_path) const {
  if (runtime::HotPathIoScopeV1::active()) return RepairStatus::IoError;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (recovery_status_ != JournalRecoveryStatus::BusinessConflict ||
      !quarantined_report_ || !quarantine_offset_known_) {
    return RepairStatus::NotQuarantined;
  }
  if (!same_envelope(correction.envelope, quarantined_report_->envelope) ||
      !ExecutionFactLedger::valid(correction)) {
    return RepairStatus::InvalidCorrection;
  }
  auto quarantine_path = candidate_path;
  quarantine_path += ".quarantine";
  auto gap_path = candidate_path;
  gap_path += ".gap";
  struct stat info {};
  if (::lstat(quarantine_path.c_str(), &info) == 0 ||
      ::lstat(gap_path.c_str(), &info) == 0) return RepairStatus::IoError;

  const int source = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (source < 0) return RepairStatus::IoError;
  if (::flock(source, LOCK_SH | LOCK_NB) != 0) {
    ::close(source);
    return RepairStatus::IoError;
  }
  std::vector<std::uint8_t> prefix(10);
  std::size_t prefix_cursor = 4;
  std::uint32_t frame_size{};
  std::uint16_t version{};
  const bool valid_prefix =
      journal_read_exact_v1(source, quarantined_offset_, prefix.data(), prefix.size()) &&
      std::equal(kMagic.begin(), kMagic.end(), prefix.begin()) &&
      get_u32(prefix, prefix_cursor, frame_size) &&
      get_u16(prefix, prefix_cursor, version) &&
      ((version == 1 && frame_size == kV1FrameSize) ||
       (version == 2 && frame_size == kV2FrameSize));
  struct stat source_info {};
  if (!valid_prefix || ::fstat(source, &source_info) != 0 ||
      source_info.st_size < 0 ||
      static_cast<std::uint64_t>(source_info.st_size) !=
          quarantined_offset_ + frame_size) {
    ::close(source);
    return RepairStatus::IoError;
  }
  std::vector<std::uint8_t> original(frame_size);
  std::size_t trailer_cursor = frame_size - kTrailerSize;
  std::uint32_t stored_crc{}, marker{};
  std::uint64_t original_epoch{};
  TradeReportV1 original_report{};
  bool economic{};
  if (!journal_read_exact_v1(source, quarantined_offset_, original.data(), original.size()) ||
      !get_u32(original, trailer_cursor, stored_crc) ||
      !get_u32(original, trailer_cursor, marker) ||
      marker != kCommitMarker ||
      stored_crc != checksum(original.data(), frame_size - kTrailerSize) ||
      !decode(original, version, original_epoch, original_report, economic) ||
      original_epoch != stream_.epoch || !economic ||
      !ExecutionFactLedger::identical(original_report, *quarantined_report_)) {
    ::close(source);
    return RepairStatus::IoError;
  }
  const int output = ::open(candidate_path.c_str(), O_WRONLY | O_CREAT | O_EXCL |
                                                   O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
  if (output < 0) {
    ::close(source);
    return RepairStatus::IoError;
  }
  bool copied = true;
  std::uint64_t offset = 0;
  std::array<std::uint8_t, 4096> buffer{};
  while (offset < quarantined_offset_) {
    const auto size = static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(), quarantined_offset_ - offset));
    if (!journal_read_exact_v1(source, offset, buffer.data(), size) ||
        !journal_write_exact_v1(output, buffer.data(), size)) {
      copied = false;
      break;
    }
    offset += size;
  }
  copied = copied && ::fsync(output) == 0;
  ::close(source);
  ::close(output);
  if (!copied || !sync_parent_directory(candidate_path)) {
    ::unlink(candidate_path.c_str());
    return RepairStatus::IoError;
  }

  bool valid_candidate = false;
  {
    ExecutionIngressJournal candidate(candidate_path, stream_);
    if (candidate.healthy()) {
      const auto result = candidate.append(correction);
      valid_candidate = result.status == IngressAppendStatus::DurableCommitted &&
                        result.ack == AckLevel::BusinessApplied;
    }
  }
  if (!valid_candidate) {
    ::unlink(candidate_path.c_str());
    ::unlink(quarantine_path.c_str());
    ::unlink(gap_path.c_str());
    return RepairStatus::InvalidCorrection;
  }
  return RepairStatus::Prepared;
}

} // namespace gtrader::execution
