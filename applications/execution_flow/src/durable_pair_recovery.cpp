#include <gtrader/execution_flow/durable_pair_recovery.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gtrader::execution_flow {
namespace {

constexpr std::size_t kFields = 34;
constexpr std::size_t kFrameSize = 12 + kFields * 8 + 8;
constexpr std::uint32_t kMarker = 0x434f4d54;
using Fields = std::array<std::uint64_t, kFields>;

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 8));
  out.push_back(static_cast<std::uint8_t>(value));
}
void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<std::uint8_t>(value >> shift));
}
void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8)
    out.push_back(static_cast<std::uint8_t>(value >> shift));
}
std::uint16_t u16_at(const std::vector<std::uint8_t>& in, std::size_t at) {
  return static_cast<std::uint16_t>((in[at] << 8) | in[at + 1]);
}
std::uint32_t u32_at(const std::vector<std::uint8_t>& in, std::size_t at) {
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < 4; ++i) value = (value << 8) | in[at + i];
  return value;
}
std::uint64_t u64_at(const std::vector<std::uint8_t>& in, std::size_t at) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i) value = (value << 8) | in[at + i];
  return value;
}
std::uint32_t checksum(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xffffffffU;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) {
      const auto mask = 0U - (crc & 1U);
      crc = (crc >> 1U) ^ (0xedb88320U & mask);
    }
  }
  return ~crc;
}
bool write_all(int descriptor, const std::vector<std::uint8_t>& bytes) {
  std::size_t written = 0;
  while (written < bytes.size()) {
    const auto count = ::write(descriptor, bytes.data() + written,
                               bytes.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    written += static_cast<std::size_t>(count);
  }
  return true;
}
bool read_exact(int descriptor, std::size_t offset,
                std::vector<std::uint8_t>& bytes) {
  std::size_t read = 0;
  while (read < bytes.size()) {
    const auto count = ::pread(descriptor, bytes.data() + read,
                               bytes.size() - read,
                               static_cast<off_t>(offset + read));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    read += static_cast<std::size_t>(count);
  }
  return true;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent = path.has_parent_path() ? path.parent_path()
                                              : std::filesystem::path(".");
  const int descriptor = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) return false;
  const bool okay = ::fsync(descriptor) == 0;
  ::close(descriptor);
  return okay;
}
bool same_file(int descriptor, const std::filesystem::path& path) {
  struct stat opened {}, named {};
  return ::fstat(descriptor, &opened) == 0 &&
         ::lstat(path.c_str(), &named) == 0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

Fields fields_of(const PairBindingV1& value) {
  const auto& a = value.admitted;
  const auto& p = a.proposal;
  const auto& e = p.audit_envelope;
  const auto& b = value.buy_event;
  const auto& s = value.sell_event;
  return {e.event_id,e.tenant_id,e.partition_key,e.producer_id,
      e.producer_sequence,e.correlation_id,e.causation_id,e.schema_version,
      p.tenant_id,p.buy_account_id,p.sell_account_id,p.venue_id,
      p.instrument_id,p.buy_intent_id,p.sell_intent_id,p.quantity_lots,
      std::bit_cast<std::uint64_t>(p.reference_price_ticks),
      p.price_snapshot_id,p.policy_version,
      a.buy_order_id,a.buy_revision,a.sell_order_id,a.sell_revision,
      a.buy_reservation_id,a.sell_reservation_id,
      b.tenant_id,b.producer_id,b.partition_key,b.event_id,
      s.tenant_id,s.producer_id,s.partition_key,s.event_id,value.command_id};
}
PairBindingV1 binding_from(const Fields& values) {
  PairBindingV1 result;
  auto& a = result.admitted;
  auto& p = a.proposal;
  auto& e = p.audit_envelope;
  e = {values[0],values[1],values[2],values[3],values[4],values[5],
       values[6],static_cast<std::uint32_t>(values[7])};
  p.tenant_id=values[8]; p.buy_account_id=values[9];
  p.sell_account_id=values[10]; p.venue_id=values[11];
  p.instrument_id=values[12]; p.buy_intent_id=values[13];
  p.sell_intent_id=values[14]; p.quantity_lots=values[15];
  p.reference_price_ticks=std::bit_cast<std::int64_t>(values[16]);
  p.price_snapshot_id=values[17]; p.policy_version=values[18];
  a.buy_order_id=values[19]; a.buy_revision=values[20];
  a.sell_order_id=values[21]; a.sell_revision=values[22];
  a.buy_reservation_id=values[23]; a.sell_reservation_id=values[24];
  result.buy_event={values[25],values[26],values[27],values[28]};
  result.sell_event={values[29],values[30],values[31],values[32]};
  result.command_id=values[33];
  return result;
}
bool valid(const PairBindingV1& b) {
  const auto& a = b.admitted;
  const auto& p = a.proposal;
  return b.command_id && p.audit_envelope.valid() && p.tenant_id &&
         p.audit_envelope.tenant_id == p.tenant_id &&
         p.buy_account_id && p.sell_account_id && p.venue_id &&
         p.instrument_id && p.buy_intent_id && p.sell_intent_id &&
         p.quantity_lots && p.reference_price_ticks > 0 &&
         a.buy_order_id && a.buy_revision && a.sell_order_id &&
         a.buy_order_id != a.sell_order_id &&
         a.sell_revision && a.buy_reservation_id && a.sell_reservation_id &&
         a.buy_reservation_id != a.sell_reservation_id &&
         b.buy_event.tenant_id == p.tenant_id &&
         b.sell_event.tenant_id == p.tenant_id &&
         b.buy_event.producer_id && b.buy_event.partition_key &&
         b.buy_event.event_id && b.sell_event.producer_id &&
         b.sell_event.partition_key && b.sell_event.event_id &&
         !(b.buy_event == b.sell_event);
}
std::vector<std::uint8_t> encode(std::uint16_t kind, const Fields& fields) {
  std::vector<std::uint8_t> out{'G','T','B','1'};
  put_u32(out, static_cast<std::uint32_t>(kFrameSize));
  put_u16(out, 1);
  put_u16(out, kind);
  for (auto value : fields) put_u64(out, value);
  put_u32(out, checksum(out.data(), out.size()));
  put_u32(out, kMarker);
  return out;
}
bool decode(const std::vector<std::uint8_t>& frame,
            std::uint16_t& kind, Fields& fields) {
  if (frame.size() != kFrameSize || frame[0]!='G' || frame[1]!='T' ||
      frame[2]!='B' || frame[3]!='1' ||
      u32_at(frame,4)!=kFrameSize || u16_at(frame,8)!=1 ||
      u32_at(frame,kFrameSize-8)!=checksum(frame.data(),kFrameSize-8) ||
      u32_at(frame,kFrameSize-4)!=kMarker) return false;
  kind=u16_at(frame,10);
  for (std::size_t i=0;i<kFields;++i) fields[i]=u64_at(frame,12+i*8);
  return kind==1 || kind==2;
}

} // namespace

DurablePairRecovery::DurablePairRecovery(
    std::filesystem::path path, std::optional<PairBindingV1> requested,
    PairOpenMode mode)
    : path_(std::move(path)) {
  const int flags=O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|
      (mode==PairOpenMode::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) { fail(PairRecoveryStatus::IoError); return; }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? PairRecoveryStatus::WriterBusy
                           : PairRecoveryStatus::IoError);
    return;
  }
  if (!sync_parent(path_)) { fail(PairRecoveryStatus::IoError); return; }
  recover(requested);
}
DurablePairRecovery::~DurablePairRecovery() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurablePairRecovery::fail(PairRecoveryStatus status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
void DurablePairRecovery::recover(
    const std::optional<PairBindingV1>& requested) {
  struct stat info {};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) {
    fail(PairRecoveryStatus::IoError); return;
  }
  const auto size=static_cast<std::size_t>(info.st_size);
  if (size==0) {
    if (!requested) { fail(PairRecoveryStatus::MissingBinding); return; }
    if (!valid(*requested)) { fail(PairRecoveryStatus::BindingMismatch); return; }
    const auto frame=encode(1,fields_of(*requested));
    if (!same_file(descriptor_,path_) || !write_all(descriptor_,frame) ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_) ||
        !sync_parent(path_)) {
      fail(PairRecoveryStatus::IoError); return;
    }
    binding_=*requested;
  } else {
    if (size<kFrameSize || size>2*kFrameSize) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    std::vector<std::uint8_t> frame(kFrameSize);
    Fields fields{}; std::uint16_t kind{};
    if (!read_exact(descriptor_,0,frame) || !decode(frame,kind,fields) || kind!=1) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    binding_=binding_from(fields);
    if (!valid(binding_) || fields_of(binding_)!=fields) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    if (requested && fields_of(*requested)!=fields) {
      fail(PairRecoveryStatus::BindingMismatch); return;
    }
    if (size==2*kFrameSize) {
      if (!read_exact(descriptor_,kFrameSize,frame) ||
          !decode(frame,kind,fields) || kind!=2 ||
          fields[0]!=binding_.command_id) {
        fail(PairRecoveryStatus::CorruptJournal); return;
      }
      for (std::size_t i=1;i<fields.size();++i)
        if (fields[i]!=0) { fail(PairRecoveryStatus::CorruptJournal); return; }
      checkpointed_=true;
    } else if (size>kFrameSize) {
      if (::ftruncate(descriptor_,static_cast<off_t>(kFrameSize))!=0 ||
          ::fsync(descriptor_)!=0) {
        fail(PairRecoveryStatus::IoError); return;
      }
    }
  }
  healthy_=true; status_=PairRecoveryStatus::Ready;
}
FlowStatus DurablePairRecovery::reconcile(
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  if (!healthy_) return FlowStatus::CheckpointIoError;
  const auto result=apply_confirmed_pair(oms,ingress,binding_.admitted,
      binding_.buy_event,binding_.sell_event,binding_.command_id);
  if (result!=FlowStatus::Applied && result!=FlowStatus::Replay) return result;
  if (!checkpointed_) {
    Fields fields{}; fields[0]=binding_.command_id;
    const auto frame=encode(2,fields);
    if (!same_file(descriptor_,path_) || !write_all(descriptor_,frame) ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
      fail(PairRecoveryStatus::IoError);
      return FlowStatus::CheckpointIoError;
    }
    checkpointed_=true;
  }
  return result;
}

std::filesystem::path pair_binding_path(
    const std::filesystem::path& directory,
    std::uint64_t tenant_id, std::uint64_t command_id) {
  return directory / ("pair-" + std::to_string(tenant_id) + "-" +
                      std::to_string(command_id) + ".gtb");
}
std::filesystem::path pair_binding_path(
    const std::filesystem::path& directory, const PairBindingV1& binding) {
  return pair_binding_path(directory,binding.admitted.proposal.tenant_id,
                           binding.command_id);
}

PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  PairDirectoryScan scan;
  std::vector<std::filesystem::path> paths;
  std::error_code error;
  std::filesystem::directory_iterator iterator(directory,error);
  if (error) return scan;
  const std::filesystem::directory_iterator end;
  for (; iterator != end; iterator.increment(error)) {
    if (error) return scan;
    const auto name=iterator->path().filename().string();
    if (name.starts_with("pair-") && name.ends_with(".gtb"))
      paths.push_back(iterator->path());
  }
  if (error) return scan;
  std::sort(paths.begin(),paths.end());
  scan.scanned=true;
  for (const auto& path : paths) {
    DurablePairRecovery recovery(path,std::nullopt,PairOpenMode::RecoverExisting);
    PairDirectoryEntry entry{path,recovery.recovery_status(),std::nullopt,
                             recovery.checkpointed()};
    if (recovery.healthy()) {
      if (path.filename() !=
          pair_binding_path(directory,recovery.binding()).filename()) {
        entry.recovery_status=PairRecoveryStatus::BindingMismatch;
      } else if (!recovery.checkpointed()) {
        entry.flow_status=recovery.reconcile(oms,ingress);
        entry.recovery_status=recovery.recovery_status();
        entry.checkpointed=recovery.checkpointed();
      }
    }
    scan.entries.push_back(std::move(entry));
  }
  return scan;
}

} // namespace gtrader::execution_flow
