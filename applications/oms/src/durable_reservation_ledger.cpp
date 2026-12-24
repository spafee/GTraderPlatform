#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gtrader::oms {
namespace {

using runtime::journal_write_exact_v1;
using runtime::JournalFrameStatusV1;

constexpr std::array<std::uint8_t, 4> kMagic{'O', 'M', 'J', '1'};
constexpr std::uint32_t kFrameSize = 100;
constexpr std::uint16_t kVersion = 5;
constexpr std::uint16_t kScopedFillVersion = 8;
constexpr std::uint8_t kScopedFillType = 18;
constexpr std::uint16_t kCrossingRouteVersion = 9;
constexpr std::uint8_t kCrossingRouteType = 19;
constexpr std::uint32_t kReplaceFrameSize=140;
constexpr std::uint32_t kCancelFrameSize=180;
constexpr std::uint32_t kCommitMarker=runtime::kJournalCommitMarkerV1;
JournalFrameStatusV1 validate_frame(std::uint16_t version,
                                    std::uint32_t size) noexcept {
  if (version<1 || version>kCrossingRouteVersion)
    return JournalFrameStatusV1::UnsupportedVersion;
  const auto expected=version==7 ? kCancelFrameSize :
                       version==6 ? kReplaceFrameSize : kFrameSize;
  return size==expected ? JournalFrameStatusV1::Frame :
                          JournalFrameStatusV1::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kJournalLayout{
    kMagic,12,12,kCancelFrameSize,validate_frame};


void put_u16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
  bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
  bytes.push_back(static_cast<std::uint8_t>(value));
}

void put_u32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

void put_u64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::uint64_t u64_at(const std::vector<std::uint8_t>& bytes, std::size_t at) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) value = (value << 8U) | bytes[at + i];
  return value;
}

bool sync_parent(const std::filesystem::path& path) noexcept {
  const auto parent = path.has_parent_path() ? path.parent_path()
                                             : std::filesystem::path(".");
  const int descriptor = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) return false;
  const bool synced = ::fsync(descriptor) == 0;
  ::close(descriptor);
  return synced;
}

bool same_file(int descriptor,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return ::fstat(descriptor,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}

std::vector<std::uint8_t> encode(std::uint8_t type,
                                 const std::array<std::uint64_t, 20>& args,
                                 Status result) {
  std::vector<std::uint8_t> bytes;
  const bool replacing=type==16;
  const bool cancelling=type==17;
  bytes.reserve(cancelling ? kCancelFrameSize :
                (replacing ? kReplaceFrameSize : kFrameSize));
  bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
  put_u32(bytes,cancelling ? kCancelFrameSize :
                (replacing ? kReplaceFrameSize : kFrameSize));
  put_u16(bytes,cancelling ? 7 :
      replacing ? 6 : type==kScopedFillType ? kScopedFillVersion :
      type==kCrossingRouteType ? kCrossingRouteVersion : kVersion);
  bytes.push_back(type);
  bytes.push_back(static_cast<std::uint8_t>(result));
  for (std::size_t i=0;i<(cancelling ? 20U :
                          (replacing ? 15U : 10U));++i)
    put_u64(bytes,args[i]);
  put_u32(bytes, runtime::journal_crc32_v1(bytes));
  put_u32(bytes, kCommitMarker);
  return bytes;
}

} // namespace

DurableReservationLedger::DurableReservationLedger(
    std::filesystem::path path,DurableReservationOpenMode mode)
    : path_(std::move(path)),read_only_(mode==DurableReservationOpenMode::InspectArchive) {
  const int flags=(read_only_ ? O_RDONLY : O_RDWR|O_APPEND)|O_CLOEXEC|O_NOFOLLOW|
      (mode==DurableReservationOpenMode::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_ < 0) {
    fail(errno==ENOENT &&
         mode!=DurableReservationOpenMode::CreateIfMissing ?
             OmsRecoveryStatus::Missing : OmsRecoveryStatus::IoError);
    return;
  }
  if (::flock(descriptor_, LOCK_EX | LOCK_NB) != 0) {
    fail(errno == EWOULDBLOCK ? OmsRecoveryStatus::WriterBusy
                              : OmsRecoveryStatus::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || (!read_only_ && !sync_parent(path_))) {
    fail(OmsRecoveryStatus::IoError);
    return;
  }
  recover();
}

DurableReservationLedger::~DurableReservationLedger() {
  if (descriptor_ >= 0) ::close(descriptor_);
}

bool DurableReservationLedger::path_identity_matches() const noexcept {
  std::lock_guard lock(operation_mutex_);
  return healthy_ && descriptor_>=0 && same_file(descriptor_,path_);
}

std::optional<std::array<std::uint64_t,3>>
DurableReservationLedger::journal_position() const noexcept {
  std::lock_guard lock(operation_mutex_);
  struct stat info{};
  if (!healthy_ || descriptor_<0 || !same_file(descriptor_,path_) ||
      ::fstat(descriptor_,&info)!=0 || info.st_size<0) return std::nullopt;
  return std::array<std::uint64_t,3>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size)};
}

std::optional<std::array<std::uint64_t,4>>
DurableReservationLedger::validated_journal_cut() const noexcept {
  if (owner_pid_!=::getpid() || runtime::HotPathIoScopeV1::active())
    return std::nullopt;
  std::lock_guard lock(operation_mutex_);
  struct stat before{},after{};
  if (!healthy_ || descriptor_<0 || !same_file(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=observed_size_) return std::nullopt;
  runtime::JournalCrc32V1 crc;
  std::array<std::uint8_t,8192> block{};
  for (std::uint64_t offset=0;offset<observed_size_;) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),observed_size_-offset));
    if (!runtime::journal_read_exact_v1(descriptor_,offset,block.data(),count))
      return std::nullopt;
    crc.update(std::span{block}.first(count));
    offset+=count;
  }
  if (crc.value()!=observed_crc_.value() || ::fstat(descriptor_,&after)!=0 ||
      after.st_size!=before.st_size || !same_file(descriptor_,path_))
    return std::nullopt;
#ifdef __APPLE__
  if (before.st_mtimespec.tv_sec!=after.st_mtimespec.tv_sec ||
      before.st_mtimespec.tv_nsec!=after.st_mtimespec.tv_nsec ||
      before.st_ctimespec.tv_sec!=after.st_ctimespec.tv_sec ||
      before.st_ctimespec.tv_nsec!=after.st_ctimespec.tv_nsec) return std::nullopt;
#else
  if (before.st_mtim.tv_sec!=after.st_mtim.tv_sec ||
      before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
      before.st_ctim.tv_sec!=after.st_ctim.tv_sec ||
      before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec) return std::nullopt;
#endif
  return std::array<std::uint64_t,4>{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),observed_size_,crc.value()};
}

void DurableReservationLedger::fail(OmsRecoveryStatus status) noexcept {
  healthy_ = false;
  recovery_status_ = status;
  if (descriptor_ >= 0) {
    ::close(descriptor_);
    descriptor_ = -1;
  }
}

void DurableReservationLedger::recover() {
  struct stat info {};
  if (::fstat(descriptor_, &info) != 0 || info.st_size < 0) {
    fail(OmsRecoveryStatus::IoError);
    return;
  }
  const auto file_size = static_cast<std::uint64_t>(info.st_size);
  std::uint64_t offset = 0;
  while (offset<file_size) {
    const auto saved=runtime::read_journal_frame_v1(
        descriptor_,offset,file_size,kJournalLayout);
    if (saved.status==JournalFrameStatusV1::TornTail) {
      // The generic reader does not return a version for partial frames.
      // A version is already identifiable after the first ten bytes.
      std::array<std::uint8_t,10> header{};
      if (file_size-offset>=header.size() &&
          !runtime::journal_read_exact_v1(descriptor_,offset,header.data(),header.size())) {
        fail(OmsRecoveryStatus::IoError);
        return;
      }
      if (read_only_ || ((header[8]<<8U)|header[9])==kCrossingRouteVersion) {
        fail(OmsRecoveryStatus::CorruptJournal);
        return;
      }
      break;
    }
    if (saved.status!=JournalFrameStatusV1::Frame) {
      fail(saved.status==JournalFrameStatusV1::IoError ?
          OmsRecoveryStatus::IoError :
          saved.status==JournalFrameStatusV1::UnsupportedVersion ?
              OmsRecoveryStatus::UnsupportedVersion :
              OmsRecoveryStatus::CorruptJournal);
      return;
    }
    const auto& frame=saved.bytes;
    const auto version=saved.version;
    if (frame[10] < 1 ||
        (version==kCrossingRouteVersion ? frame[10]!=kCrossingRouteType :
         version==kScopedFillVersion ? frame[10]!=kScopedFillType :
         version==7 ? frame[10]!=17 :
         version==6 ? frame[10]!=16 :
         frame[10] > (version==5 ? 15 : version==4 ? 13 :
                      version==3 ? 12 : 9)) ||
        frame[11] >= static_cast<std::uint8_t>(Status::IoError)) {
      fail(OmsRecoveryStatus::CorruptJournal);
      return;
    }
    Arguments args{};
    for (std::size_t i=0;i<(version==7 ? 20U :
                            (version==6 ? 15U : 10U));++i)
      args[i] = u64_at(frame, 12 + i * 8);
    if (frame[10]==kCrossingRouteType) {
      read_only_=true; // quarantine the entire ledger, including other IDs
      if (args[6]>255) {
        fail(OmsRecoveryStatus::CorruptJournal);
        return;
      }
    }
    const auto result = dispatch(frame[10], args);
    if (result != static_cast<Status>(frame[11])) {
      fail(OmsRecoveryStatus::ReplayConflict);
      return;
    }
    observed_crc_.update(frame);
    offset += frame.size();
  }
  // A complete frame can survive a failed append sync. Confirm it before exposing state.
  const bool torn_tail = offset < file_size;
  if (!same_file(descriptor_,path_) ||
      (torn_tail && ::ftruncate(descriptor_, static_cast<off_t>(offset)) != 0) ||
      (!read_only_ && ::fsync(descriptor_) != 0) || !same_file(descriptor_,path_)) {
    fail(OmsRecoveryStatus::IoError);
    return;
  }
  observed_size_=offset;
  recovery_status_ = torn_tail ? OmsRecoveryStatus::RecoveredTornTail
                               : OmsRecoveryStatus::Ready;
  healthy_ = true;
}

Status DurableReservationLedger::dispatch(std::uint8_t type,
                                          const Arguments& a) {
  switch (type) {
  case 1: return ledger_.add({a[0], a[1], a[2], a[3], a[4], a[5], a[6],
                              static_cast<Side>(a[7])});
  case 2: return ledger_.reserve_external(a[0],a[1],a[2],a[3],a[4],a[5]);
  case 3: return ledger_.reserve_pair(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8]);
  case 4: return ledger_.release_external(a[0],a[1],a[2]);
  case 5: return ledger_.release_pair(a[0],a[1],a[2],a[3]);
  case 6: return ledger_.cancel_available(a[0],a[1],a[2],a[3],a[4]);
  case 7: return ledger_.apply_pair_fill(a[0],a[1],a[2],a[3],a[4],a[5],a[6]);
  case 8: return ledger_.request_cancel_pair(a[0],a[1],a[2],a[3]);
  case 9: return ledger_.confirm_cancel_pair(a[0],a[1],a[2],a[3]);
  case 10: return ledger_.request_cancel_external(a[0],a[1],a[2]);
  case 11: return ledger_.apply_external_fill(a[0],a[1],a[2],a[3],a[4]);
  case 12: return ledger_.confirm_cancel_external(a[0],a[1],a[2]);
  case 13: return ledger_.reverse_external_fill(a[0],a[1],a[2],a[3],a[4]);
  case 14: return a[2] && a[3] ?
      ledger_.apply_external_fill_legacy_replay(
          a[0],a[1],a[4],a[5],a[6],a[2],a[3]) :
      Status::Invalid;
  case 15: return a[2] && a[3] ?
      ledger_.reverse_external_fill(a[0],a[1],a[4],a[5],a[6],a[2],a[3]) :
      Status::Invalid;
  case kScopedFillType: return a[2] && a[3] ?
      ledger_.apply_external_fill(a[0],a[1],a[4],a[5],a[6],a[2],a[3]) :
      Status::Invalid;
  case kCrossingRouteType: return ledger_.replay_crossing_external(
      a[0],a[1],a[2],a[3],a[4],a[5],
      static_cast<ExternalRouteKindV1>(a[6]),a[7]);
  case 16: return ledger_.replace_external_fill_v2(
      a[0],a[1],a[2],a[3],a[4],a[5],a[6],
      static_cast<std::int64_t>(a[13]),
      {a[8],a[9],static_cast<Side>(a[12]),a[10],a[11],a[7],
       static_cast<std::int64_t>(a[14])});
  case 17: return ledger_.confirm_cancel_external_v2(a[0],
      {{a[1],a[2],a[3],a[4],a[5],a[6],a[7],
        static_cast<std::uint32_t>(a[8])},
       a[9],a[10],a[11],a[12],a[13],a[14],a[15],a[16],a[17],
       static_cast<Side>(a[18]),a[19]});
  default: return Status::IoError;
  }
}

Status DurableReservationLedger::execute_and_log(std::uint8_t type,
                                                  const Arguments& args) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  std::lock_guard lock(operation_mutex_);
  if (!healthy_) return Status::IoError;
  if (!same_file(descriptor_,path_)) {
    fail(OmsRecoveryStatus::IoError);
    return Status::IoError;
  }
  if (read_only_) return Status::Invalid;
  const auto result = dispatch(type, args);
  const auto frame = encode(type, args, result);
  if (!journal_write_exact_v1(descriptor_, frame.data(), frame.size()) ||
      ::fsync(descriptor_) != 0 || !same_file(descriptor_,path_)) {
    fail(OmsRecoveryStatus::IoError);
    return Status::IoError;
  }
  observed_size_+=frame.size();
  observed_crc_.update(frame);
  return result;
}

Status DurableReservationLedger::add(const Order& o) {
  return execute_and_log(1,{o.tenant,o.id,o.revision,o.account,o.venue,
                            o.instrument,o.lots,static_cast<std::uint64_t>(o.side)});
}
Status DurableReservationLedger::reserve_external(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t order,std::uint64_t revision,
    std::uint64_t reservation,std::uint64_t lots) {
  return execute_and_log(2,{command_id,tenant,order,revision,reservation,lots});
}
Status DurableReservationLedger::reserve_pair(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t buy,std::uint64_t buy_revision,
    std::uint64_t sell,std::uint64_t sell_revision,std::uint64_t buy_res,
    std::uint64_t sell_res,std::uint64_t lots) {
  return execute_and_log(3,{command_id,tenant,buy,buy_revision,sell,
                            sell_revision,buy_res,sell_res,lots});
}
Status DurableReservationLedger::release_external(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t reservation) {
  return execute_and_log(4,{command_id,tenant,reservation});
}
Status DurableReservationLedger::release_pair(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res) {
  return execute_and_log(5,{command_id,tenant,buy_res,sell_res});
}
Status DurableReservationLedger::cancel_available(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t order,std::uint64_t revision,
    std::uint64_t lots) {
  return execute_and_log(6,{command_id,tenant,order,revision,lots});
}
Status DurableReservationLedger::apply_pair_fill(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res,
    std::uint64_t buy_exec,std::uint64_t sell_exec,std::uint64_t lots) {
  return execute_and_log(7,{command_id,tenant,buy_res,sell_res,buy_exec,
                            sell_exec,lots});
}
Status DurableReservationLedger::request_cancel_pair(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res) {
  return execute_and_log(8,{command_id,tenant,buy_res,sell_res});
}
Status DurableReservationLedger::confirm_cancel_pair(std::uint64_t command_id,
    std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res) {
  return execute_and_log(9,{command_id,tenant,buy_res,sell_res});
}
Status DurableReservationLedger::request_cancel_external(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t reservation) {
  return execute_and_log(10,{command_id,tenant,reservation});
}
Status DurableReservationLedger::apply_external_fill(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t reservation,
    std::uint64_t execution_id,std::uint64_t lots) {
  return execute_and_log(11,{command_id,tenant,reservation,execution_id,lots});
}
Status DurableReservationLedger::reverse_external_fill(
    std::uint64_t command_id,std::uint64_t tenant,
    std::uint64_t execution_id,std::uint64_t correction_id,
    std::uint64_t lots) {
  return execute_and_log(13,{command_id,tenant,execution_id,correction_id,lots});
}
Status DurableReservationLedger::apply_external_fill_v2(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t reservation,
    std::uint64_t execution_id,std::uint64_t lots) {
  return execute_and_log(kScopedFillType,{command_id,tenant,venue,session,reservation,
                             execution_id,lots});
}
Status DurableReservationLedger::reverse_external_fill_v2(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t correction_id,std::uint64_t lots) {
  return execute_and_log(15,{command_id,tenant,venue,session,execution_id,
                             correction_id,lots});
}
Status DurableReservationLedger::replace_external_fill_v2(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t correction_id,std::uint64_t original_lots,
    std::int64_t original_price_ticks,
    const contracts::ReplacementTradeV2& replacement) {
  return execute_and_log(16,{command_id,tenant,venue,session,execution_id,
      correction_id,original_lots,replacement.quantity_lots,
      replacement.account_id,replacement.instrument_id,replacement.order_id,
      replacement.order_revision,static_cast<std::uint64_t>(replacement.side),
      static_cast<std::uint64_t>(original_price_ticks),
      static_cast<std::uint64_t>(replacement.price_ticks)});
}
Status DurableReservationLedger::confirm_cancel_external(
    std::uint64_t command_id,std::uint64_t tenant,std::uint64_t reservation) {
  return execute_and_log(12,{command_id,tenant,reservation});
}
Status DurableReservationLedger::confirm_cancel_external_v2(
    std::uint64_t command_id,
    const contracts::ExternalCancelConfirmedV1& fact) {
  const auto& e=fact.envelope;
  return execute_and_log(17,{command_id,e.event_id,e.tenant_id,
      e.partition_key,e.producer_id,e.producer_sequence,e.correlation_id,
      e.causation_id,e.schema_version,fact.venue_id,fact.venue_session_id,
      fact.cancel_ack_id,fact.cancel_request_id,fact.account_id,
      fact.order_id,fact.order_revision,fact.reservation_id,
      fact.instrument_id,static_cast<std::uint64_t>(fact.side),
      fact.cancelled_lots});
}

} // namespace gtrader::oms
