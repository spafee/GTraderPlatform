#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
#include "confirmed_pair_internal.hpp"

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

constexpr std::size_t kFieldsV1 = 34;
constexpr std::size_t kFieldsV2 = 36;
constexpr std::size_t kFieldsV3 = 46;
constexpr std::uint32_t kMarker = 0x434f4d54;
using Fields = std::array<std::uint64_t, kFieldsV3>;
constexpr std::size_t frame_size(std::uint16_t version) {
  return 12 + (version == 1 ? kFieldsV1 :
      version == 2 ? kFieldsV2 : kFieldsV3) * 8 + 8;
}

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
Fields fields_of(const PairBindingV2& value) {
  auto fields=fields_of(value.pair);
  fields[34]=value.buy_epoch;
  fields[35]=value.sell_epoch;
  return fields;
}
Fields fields_of(const PairBindingV3& value) {
  auto fields=fields_of(value.scoped);
  fields[36]=value.route_decision_id;
  fields[37]=value.source_registry_device;
  fields[38]=value.source_registry_inode;
  fields[39]=value.source_registry_bytes;
  fields[40]=value.source_registry_crc32;
  fields[41]=value.source_registry_count;
  fields[42]=value.route_file_device;
  fields[43]=value.route_file_inode;
  fields[44]=value.route_file_bytes;
  fields[45]=value.route_file_crc32;
  return fields;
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
std::vector<std::uint8_t> encode(std::uint16_t version,
                                 std::uint16_t kind, const Fields& fields) {
  std::vector<std::uint8_t> out{'G','T','B','1'};
  put_u32(out, static_cast<std::uint32_t>(frame_size(version)));
  put_u16(out, version);
  put_u16(out, kind);
  const auto count=version==1 ? kFieldsV1 :
      version==2 ? kFieldsV2 : kFieldsV3;
  for (std::size_t i=0;i<count;++i) put_u64(out, fields[i]);
  put_u32(out, checksum(out.data(), out.size()));
  put_u32(out, kMarker);
  return out;
}
bool decode(const std::vector<std::uint8_t>& frame,
            std::uint16_t& version, std::uint16_t& kind, Fields& fields) {
  if (frame.size() < 20 || frame[0]!='G' || frame[1]!='T' ||
      frame[2]!='B' || frame[3]!='1' ||
      (u16_at(frame,8)!=1 && u16_at(frame,8)!=2 && u16_at(frame,8)!=3) ||
      frame.size()!=frame_size(u16_at(frame,8)) ||
      u32_at(frame,4)!=frame.size() ||
      u32_at(frame,frame.size()-8)!=checksum(frame.data(),frame.size()-8) ||
      u32_at(frame,frame.size()-4)!=kMarker) return false;
  version=u16_at(frame,8);
  kind=u16_at(frame,10);
  const auto count=version==1 ? kFieldsV1 :
      version==2 ? kFieldsV2 : kFieldsV3;
  for (std::size_t i=0;i<count;++i) fields[i]=u64_at(frame,12+i*8);
  return kind==1 || kind==2;
}

} // namespace

std::vector<std::uint8_t> pair_binding_v3_frame(
    const PairBindingV3& binding) {
  return encode(3,1,fields_of(binding));
}

std::optional<PairBindingV3> parse_pair_binding_v3_frame(
    const std::vector<std::uint8_t>& bytes) {
  Fields fields{};
  std::uint16_t version{},kind{};
  if (!decode(bytes,version,kind,fields) || version!=3 || kind!=1)
    return std::nullopt;
  const auto pair=binding_from(fields);
  const PairBindingV3 result{{pair,fields[34],fields[35]},fields[36],
      fields[37],fields[38],fields[39],static_cast<std::uint32_t>(fields[40]),
      fields[41],fields[42],fields[43],fields[44],
      static_cast<std::uint32_t>(fields[45])};
  if (!valid(pair) || fields_of(result)!=fields ||
      std::any_of(fields.begin()+34,fields.end(),[](auto value) { return value==0; }))
    return std::nullopt;
  return result;
}

DurablePairRecovery::DurablePairRecovery(
    std::filesystem::path path, std::optional<PairBindingV1> requested,
    PairOpenMode mode)
    : path_(std::move(path)) {
  initialize(requested,std::nullopt,std::nullopt,mode);
}
DurablePairRecovery::DurablePairRecovery(
    std::filesystem::path path, PairBindingV2 requested, PairOpenMode mode)
    : path_(std::move(path)) {
  initialize(std::nullopt,requested,std::nullopt,mode);
}
DurablePairRecovery::DurablePairRecovery(
    std::filesystem::path path, PairBindingV3 requested, PairOpenMode mode)
    : path_(std::move(path)) {
  initialize(std::nullopt,std::nullopt,requested,mode);
}
void DurablePairRecovery::initialize(
    const std::optional<PairBindingV1>& requested,
    const std::optional<PairBindingV2>& scoped,
    const std::optional<PairBindingV3>& routed, PairOpenMode mode) {
  read_only_=mode==PairOpenMode::InspectExistingReadOnly;
  const int flags=(read_only_ ? O_RDONLY : O_RDWR|O_APPEND)|O_CLOEXEC|O_NOFOLLOW|
      (mode==PairOpenMode::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) { fail(PairRecoveryStatus::IoError); return; }
  if (::flock(descriptor_,(read_only_ ? LOCK_SH : LOCK_EX)|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? PairRecoveryStatus::WriterBusy
                           : PairRecoveryStatus::IoError);
    return;
  }
  if (!read_only_ && !sync_parent(path_)) {
    fail(PairRecoveryStatus::IoError); return;
  }
  recover(requested,scoped,routed);
}
DurablePairRecovery::~DurablePairRecovery() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurablePairRecovery::fail(PairRecoveryStatus status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
void DurablePairRecovery::recover(
    const std::optional<PairBindingV1>& requested,
    const std::optional<PairBindingV2>& scoped,
    const std::optional<PairBindingV3>& routed) {
  struct stat info {};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) {
    fail(PairRecoveryStatus::IoError); return;
  }
  const auto size=static_cast<std::size_t>(info.st_size);
  if (size==0) {
    if (read_only_) { fail(PairRecoveryStatus::MissingBinding); return; }
    if (!requested && !scoped && !routed) {
      fail(PairRecoveryStatus::MissingBinding); return;
    }
    if (routed) {
      if (!valid(routed->scoped.pair) || !routed->scoped.buy_epoch ||
          !routed->scoped.sell_epoch || !routed->route_decision_id ||
          !routed->source_registry_device || !routed->source_registry_inode ||
          !routed->source_registry_bytes || !routed->source_registry_crc32 ||
          !routed->source_registry_count ||
          !routed->route_file_device || !routed->route_file_inode ||
          !routed->route_file_bytes || !routed->route_file_crc32) {
        fail(PairRecoveryStatus::BindingMismatch); return;
      }
      binding_=routed->scoped.pair;
      scoped_binding_=routed->scoped;
      route_binding_=*routed;
      version_=3;
    } else if (scoped) {
      if (!valid(scoped->pair) || !scoped->buy_epoch ||
          !scoped->sell_epoch) {
        fail(PairRecoveryStatus::BindingMismatch); return;
      }
      binding_=scoped->pair;
      scoped_binding_=*scoped;
      version_=2;
    } else {
      if (!valid(*requested)) {
        fail(PairRecoveryStatus::BindingMismatch); return;
      }
      binding_=*requested;
    }
    const auto frame=encode(version_,1,route_binding_ ? fields_of(*route_binding_) :
        scoped_binding_ ? fields_of(*scoped_binding_) : fields_of(binding_));
    if (!same_file(descriptor_,path_) || !write_all(descriptor_,frame) ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_) ||
        !sync_parent(path_)) {
      fail(PairRecoveryStatus::IoError); return;
    }
  } else {
    if (size<frame_size(1) || size>2*frame_size(3)) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    std::vector<std::uint8_t> header(12);
    if (!read_exact(descriptor_,0,header)) {
      fail(PairRecoveryStatus::IoError); return;
    }
    const auto version=u16_at(header,8);
    if ((version!=1 && version!=2 && version!=3) ||
        u32_at(header,4)!=frame_size(version) ||
        size<frame_size(version) || size>2*frame_size(version)) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    const auto record_size=frame_size(version);
    std::vector<std::uint8_t> expected_prefix(record_size);
    Fields fields{}; std::uint16_t kind{}, decoded_version{};
    if (!read_exact(descriptor_,0,expected_prefix) ||
        !decode(expected_prefix,decoded_version,kind,fields) || kind!=1 ||
        decoded_version!=version) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    version_=version;
    binding_=binding_from(fields);
    if (version_>=2)
      scoped_binding_=PairBindingV2{binding_,fields[34],fields[35]};
    if (version_==3)
      route_binding_=PairBindingV3{*scoped_binding_,fields[36],fields[37],
          fields[38],fields[39],static_cast<std::uint32_t>(fields[40]),
          fields[41],fields[42],fields[43],fields[44],
          static_cast<std::uint32_t>(fields[45])};
    if (!valid(binding_) ||
        (scoped_binding_ && (!scoped_binding_->buy_epoch ||
                             !scoped_binding_->sell_epoch)) ||
        (route_binding_ && (!route_binding_->route_decision_id ||
            !route_binding_->source_registry_device ||
            !route_binding_->source_registry_inode ||
            !route_binding_->source_registry_bytes ||
            !route_binding_->source_registry_crc32 ||
            !route_binding_->source_registry_count ||
            !route_binding_->route_file_device ||
            !route_binding_->route_file_inode ||
            !route_binding_->route_file_bytes ||
            !route_binding_->route_file_crc32 ||
            fields[40]!=route_binding_->source_registry_crc32 ||
            fields[45]!=route_binding_->route_file_crc32)) ||
        (route_binding_ ? fields_of(*route_binding_) :
         scoped_binding_ ? fields_of(*scoped_binding_) : fields_of(binding_))
            != fields) {
      fail(PairRecoveryStatus::CorruptJournal); return;
    }
    if ((requested && (version_!=1 || fields_of(*requested)!=fields)) ||
        (scoped && (version_!=2 || fields_of(*scoped)!=fields)) ||
        (routed && (version_!=3 || fields_of(*routed)!=fields))) {
      fail(PairRecoveryStatus::BindingMismatch); return;
    }
    const auto has_checkpoint=size==2*record_size;
    if (has_checkpoint) {
      std::vector<std::uint8_t> checkpoint(record_size);
      fields={};
      if (!read_exact(descriptor_,record_size,checkpoint) ||
          !decode(checkpoint,decoded_version,kind,fields) || kind!=2 ||
          decoded_version!=version_ ||
          fields[0]!=binding_.command_id) {
        fail(PairRecoveryStatus::CorruptJournal); return;
      }
      for (std::size_t i=1;i<fields.size();++i)
        if (fields[i]!=0) { fail(PairRecoveryStatus::CorruptJournal); return; }
      expected_prefix.insert(expected_prefix.end(),checkpoint.begin(),checkpoint.end());
    } else if (size>record_size) {
      if (read_only_) {
        fail(PairRecoveryStatus::CorruptJournal); return;
      }
      if (!same_file(descriptor_,path_) ||
          ::ftruncate(descriptor_,static_cast<off_t>(record_size))!=0) {
        fail(PairRecoveryStatus::IoError); return;
      }
    }
    // Complete frames may survive a failed sync. Confirm the retained prefix
    // under the writer lock before acknowledging recovery.
    std::vector<std::uint8_t> confirmed(expected_prefix.size());
    struct stat after{};
    if (!same_file(descriptor_,path_) ||
        (!read_only_ && ::fsync(descriptor_)!=0) ||
        !read_exact(descriptor_,0,confirmed) || confirmed!=expected_prefix ||
        ::fstat(descriptor_,&after)!=0 ||
        after.st_size!=static_cast<off_t>(expected_prefix.size()) ||
        !same_file(descriptor_,path_)) {
      fail(PairRecoveryStatus::IoError); return;
    }
    checkpointed_=has_checkpoint;
  }
  healthy_=true; status_=PairRecoveryStatus::Ready;
}
bool DurablePairRecovery::binding_prefix_matches() const {
  if (!healthy_ || !route_binding_ || !same_file(descriptor_,path_))
    return false;
  const auto expected=pair_binding_v3_frame(*route_binding_);
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 ||
      info.st_size!=static_cast<off_t>(expected.size()*(checkpointed_ ? 2 : 1)))
    return false;
  std::vector<std::uint8_t> retained(expected.size());
  return read_exact(descriptor_,0,retained) && retained==expected &&
      same_file(descriptor_,path_);
}
bool DurablePairRecovery::verifies_checkpoint(
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route) const {
  return route_binding_ && verifies_routed_checkpoint(
      *route_binding_,oms,buy_ingress,sell_ingress,registry,route);
}

bool DurablePairRecovery::verifies_legacy_checkpoint(
    const PairBindingV3& archived_evidence,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route) const {
  if (version_!=1 && version_!=2) return false;
  if (version_==1 && &buy_ingress!=&sell_ingress) return false;
  const auto oms_cut=oms.validated_journal_cut();
  return oms_cut && verifies_routed_checkpoint(
      archived_evidence,oms,buy_ingress,sell_ingress,registry,route) &&
      oms.validated_journal_cut()==oms_cut;
}

bool DurablePairRecovery::verifies_routed_checkpoint(
    const PairBindingV3& evidence,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route) const {
  if (!healthy_ || !checkpointed_ ||
      !buy_ingress.strict_trade_admission_enabled() ||
      !sell_ingress.strict_trade_admission_enabled()) return false;
  const auto binding_fields=route_binding_ ? fields_of(*route_binding_) :
      scoped_binding_ ? fields_of(*scoped_binding_) : fields_of(binding_);
  auto expected=encode(version_,1,binding_fields);
  if (expected!=encode(version_,1,fields_of(evidence))) return false;
  Fields fields{};
  fields[0]=binding_.command_id;
  const auto checkpoint=encode(version_,2,fields);
  expected.insert(expected.end(),checkpoint.begin(),checkpoint.end());
  std::vector<std::uint8_t> retained(expected.size());
  const auto retained_checkpoint_matches=[&] {
    struct stat info{};
    return same_file(descriptor_,path_) && read_exact(descriptor_,0,retained) &&
        retained==expected && ::fstat(descriptor_,&info)==0 &&
        info.st_size==static_cast<off_t>(expected.size()) &&
        same_file(descriptor_,path_);
  };
  const auto& buy_id=binding_.buy_event;
  const auto& sell_id=binding_.sell_event;
  const auto buy_fact=buy_ingress.ledger().find(buy_id);
  const auto sell_fact=sell_ingress.ledger().find(sell_id);
  const auto proof=[&] {
    return buy_fact && sell_fact &&
        route.verifies(evidence,oms,registry,buy_ingress,sell_ingress) &&
        route.verifies_report(evidence,*buy_fact,true) &&
        route.verifies_report(evidence,*sell_fact,false);
  };
  if (!retained_checkpoint_matches() || !proof() ||
      verify_confirmed_pair(oms,buy_ingress,sell_ingress,
          binding_.admitted,buy_id,sell_id,binding_.command_id)!=
          FlowStatus::Replay) return false;
  return proof() && retained_checkpoint_matches();
}
FlowStatus DurablePairRecovery::reconcile(
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  if (!healthy_ || read_only_) return FlowStatus::CheckpointIoError;
  if (route_binding_) return FlowStatus::SourceUnavailable;
  if (scoped_binding_) return reconcile(oms,ingress,ingress);
  const auto result=checkpointed_
      ? verify_confirmed_pair(oms,ingress,ingress,binding_.admitted,
          binding_.buy_event,binding_.sell_event,binding_.command_id)
      : apply_confirmed_pair(oms,ingress,binding_.admitted,
          binding_.buy_event,binding_.sell_event,binding_.command_id);
  return finish_reconcile(result);
}
FlowStatus DurablePairRecovery::reconcile(
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress) {
  if (!healthy_ || read_only_) return FlowStatus::CheckpointIoError;
  if (route_binding_) return FlowStatus::SourceUnavailable;
  if (!scoped_binding_) return FlowStatus::Mismatch;
  const auto& buy_stream=buy_ingress.stream();
  const auto& sell_stream=sell_ingress.stream();
  const auto& b=binding_.buy_event;
  const auto& s=binding_.sell_event;
  if (buy_stream.tenant_id!=b.tenant_id ||
      buy_stream.producer_id!=b.producer_id ||
      buy_stream.partition_key!=b.partition_key ||
      buy_stream.epoch!=scoped_binding_->buy_epoch ||
      sell_stream.tenant_id!=s.tenant_id ||
      sell_stream.producer_id!=s.producer_id ||
      sell_stream.partition_key!=s.partition_key ||
      sell_stream.epoch!=scoped_binding_->sell_epoch)
    return FlowStatus::Mismatch;
  const auto result=checkpointed_
      ? verify_confirmed_pair(oms,buy_ingress,sell_ingress,
          binding_.admitted,b,s,binding_.command_id)
      : apply_confirmed_pair(oms,buy_ingress,sell_ingress,
          binding_.admitted,b,s,binding_.command_id);
  return finish_reconcile(result);
}
FlowStatus DurablePairRecovery::reconcile(
    oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,
    const DurableInternalPairRouteV1& route) {
  if (!healthy_ || read_only_) return FlowStatus::CheckpointIoError;
  if (!route_binding_) return FlowStatus::Mismatch;
  const auto& buy_stream=buy_ingress.stream();
  const auto& sell_stream=sell_ingress.stream();
  const auto& b=binding_.buy_event;
  const auto& s=binding_.sell_event;
  if (buy_stream.tenant_id!=b.tenant_id ||
      buy_stream.producer_id!=b.producer_id ||
      buy_stream.partition_key!=b.partition_key ||
      buy_stream.epoch!=scoped_binding_->buy_epoch ||
      sell_stream.tenant_id!=s.tenant_id ||
      sell_stream.producer_id!=s.producer_id ||
      sell_stream.partition_key!=s.partition_key ||
      sell_stream.epoch!=scoped_binding_->sell_epoch)
    return FlowStatus::Mismatch;
  if (!buy_ingress.strict_trade_admission_enabled() ||
      !sell_ingress.strict_trade_admission_enabled())
    return FlowStatus::SourceUnavailable;
  const auto buy_fact=buy_ingress.ledger().find(b);
  const auto sell_fact=sell_ingress.ledger().find(s);
  if (!buy_fact || !sell_fact) return FlowStatus::NotCommitted;
  const auto proof=[&] {
    return binding_prefix_matches() &&
        route.verifies(*route_binding_,oms,registry,buy_ingress,sell_ingress) &&
        route.verifies_report(*route_binding_,*buy_fact,true) &&
        route.verifies_report(*route_binding_,*sell_fact,false);
  };
  if (!proof()) return FlowStatus::SourceUnavailable;
  const auto result=checkpointed_
      ? verify_confirmed_pair(oms,buy_ingress,sell_ingress,
          binding_.admitted,b,s,binding_.command_id)
      : apply_confirmed_pair_route_bound(oms,buy_ingress,sell_ingress,
          binding_.admitted,b,s,binding_.command_id,proof);
  if ((result==FlowStatus::Applied || result==FlowStatus::Replay) && !proof())
    return FlowStatus::SourceUnavailable;
  return finish_reconcile(result);
}
FlowStatus DurablePairRecovery::finish_reconcile(FlowStatus result) {
  if (checkpointed_ && result==FlowStatus::NotCommitted)
    return FlowStatus::Mismatch;
  if (result!=FlowStatus::Applied && result!=FlowStatus::Replay) return result;
  if (!checkpointed_) {
    Fields fields{}; fields[0]=binding_.command_id;
    const auto frame=encode(version_,2,fields);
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
  return reconcile_pair_directory(directory,oms,
      std::vector<std::reference_wrapper<
          const execution::ExecutionIngressJournal>>{ingress});
}

PairDirectoryScan scan_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources,
    const DurableIngressSourceRegistry* registry,
    const std::filesystem::path* route_directory) {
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
      } else {
        if (const auto& scoped=recovery.scoped_binding()) {
          const auto find_source=[&](const runtime::EventIdentityV1& event,
                                      std::uint64_t epoch)
              -> const execution::ExecutionIngressJournal* {
            const execution::ExecutionIngressJournal* match=nullptr;
            for (const auto& source : sources) {
              const auto& candidate=source.get();
              const auto stream=candidate.stream();
              if (stream.tenant_id==event.tenant_id &&
                  stream.producer_id==event.producer_id &&
                  stream.partition_key==event.partition_key &&
                  stream.epoch==epoch) {
                if (match) return nullptr; // ambiguous source registry
                match=&candidate;
              }
            }
            return match;
          };
          const auto* buy=find_source(scoped->pair.buy_event,
                                      scoped->buy_epoch);
          const auto* sell=find_source(scoped->pair.sell_event,
                                       scoped->sell_epoch);
          if (!buy || !sell) {
            entry.flow_status=FlowStatus::SourceUnavailable;
          } else if (const auto& routed=recovery.route_binding()) {
            if (!registry || !route_directory) {
              entry.flow_status=FlowStatus::SourceUnavailable;
            } else {
              DurableInternalPairRouteV1 route(internal_pair_route_path(
                  *route_directory,routed->scoped.pair.admitted.proposal.tenant_id,
                  routed->route_decision_id),
                  InternalPairRouteOpenModeV1::RecoverExisting);
              entry.flow_status=route.healthy()
                  ? recovery.reconcile(oms,*buy,*sell,*registry,route)
                  : FlowStatus::SourceUnavailable;
            }
          } else {
            entry.flow_status=recovery.reconcile(oms,*buy,*sell);
          }
        } else if (sources.size()==1) {
          entry.flow_status=recovery.reconcile(oms,sources[0].get());
        } else {
          entry.flow_status=FlowStatus::Mismatch;
        }
        entry.recovery_status=recovery.recovery_status();
        entry.checkpointed=recovery.checkpointed();
      }
    }
    scan.entries.push_back(std::move(entry));
  }
  return scan;
}

PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources) {
  return scan_pair_directory(directory,oms,sources,nullptr,nullptr);
}

PairDirectoryScan reconcile_pair_directory(
    const std::filesystem::path& directory,
    oms::DurableReservationLedger& oms,
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources,
    const DurableIngressSourceRegistry& registry,
    const std::filesystem::path& route_directory) {
  return scan_pair_directory(directory,oms,sources,&registry,&route_directory);
}

} // namespace gtrader::execution_flow
