#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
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

namespace gtrader::execution_flow {
namespace {
constexpr std::size_t kLegacyFields=16;
constexpr std::size_t kFields=18;
constexpr std::size_t kFrame2=4+4+2+1+1+kLegacyFields*8+4+4;
constexpr std::size_t kFrame3=4+4+2+1+1+kFields*8+4+4;
constexpr std::uint32_t kMarker=0x434f4d54;
using Fields=std::array<std::uint64_t,kFields>;

void put(std::vector<std::uint8_t>& out,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    out.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint64_t get(const std::vector<std::uint8_t>& in,std::size_t& at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i) value=(value<<8)|in[at++];
  return value;
}
std::uint32_t crc32(const std::vector<std::uint8_t>& in,std::size_t size,
                    std::uint32_t crc=0xffffffffU) {
  for (std::size_t i=0;i<size;++i) {
    crc^=in[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  return ~crc;
}
Fields fields_of(const CorrectionBindingV2& b) {
  const auto& t=b.target;
  const auto& o=b.original_source;
  const auto& c=b.correction_source;
  return {t.tenant_id,t.venue_id,t.venue_session_id,t.execution_id,
          o.tenant_id,o.producer_id,o.partition_key,o.epoch,o.event_id,
          c.tenant_id,c.producer_id,c.partition_key,c.epoch,c.event_id,
          b.correction_id,b.oms_command_id,
          b.correction_file.device,b.correction_file.inode};
}
CorrectionBindingV2 from_fields(const Fields& f) {
  return {{f[0],f[1],f[2],f[3]},
          {f[4],f[5],f[6],f[7],f[8]},
          {f[9],f[10],f[11],f[12],f[13]},f[14],f[15],
          {f[16],f[17]}};
}
bool valid(const CorrectionBindingV2& b) {
  const auto f=fields_of(b);
  return std::all_of(f.begin(),f.begin()+kLegacyFields,
                     [](auto value) { return value!=0; }) &&
         ((f[16]==0 && f[17]==0) || (f[16]!=0 && f[17]!=0)) &&
         b.target.tenant_id==b.original_source.tenant_id &&
         b.target.tenant_id==b.correction_source.tenant_id &&
         b.original_source.tie()!=b.correction_source.tie();
}
std::vector<std::uint8_t> encode(std::uint8_t kind,
                                 const CorrectionBindingV2& b) {
  const bool bound=b.correction_file.device!=0;
  std::vector<std::uint8_t> out{'G','T','R','2'};
  put(out,bound ? kFrame3 : kFrame2,4);
  put(out,bound ? 3 : 2,2); put(out,kind,1); put(out,0,1);
  const auto fields=fields_of(b);
  for (std::size_t i=0;i<(bound ? kFields : kLegacyFields);++i)
    put(out,fields[i],8);
  put(out,crc32(out,out.size()),4); put(out,kMarker,4);
  return out;
}
bool decode(const std::vector<std::uint8_t>& frame,std::uint8_t kind,
            CorrectionBindingV2& b) {
  if ((frame.size()!=kFrame2 && frame.size()!=kFrame3) ||
      frame[0]!='G' || frame[1]!='T' ||
      frame[2]!='R' || frame[3]!='2') return false;
  std::size_t at=4;
  const auto length=get(frame,at,4);
  const auto version=get(frame,at,2);
  if (length!=frame.size() ||
      !((version==2 && length==kFrame2) ||
        (version==3 && length==kFrame3)) ||
      get(frame,at,1)!=kind || get(frame,at,1)!=0) return false;
  Fields f{};
  for (std::size_t i=0;i<(version==2 ? kLegacyFields : kFields);++i)
    f[i]=get(frame,at,8);
  if (get(frame,at,4)!=crc32(frame,frame.size()-8) ||
      get(frame,at,4)!=kMarker) return false;
  b=from_fields(f);
  return valid(b);
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                           : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool read_frame(int fd,std::size_t offset,std::vector<std::uint8_t>& frame) {
  std::size_t done{};
  while (done<frame.size()) {
    const auto count=::pread(fd,frame.data()+done,frame.size()-done,
                             static_cast<off_t>(offset+done));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
bool write_frame(int fd,const std::vector<std::uint8_t>& frame) {
  std::size_t done{};
  while (done<frame.size()) {
    const auto count=::write(fd,frame.data()+done,frame.size()-done);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
} // namespace

std::optional<CorrectionBindingV2> bind_correction_file(
    CorrectionBindingV2 logical,
    const execution::DurableCorrectionJournalV2& corrections) {
  if (logical.correction_file.device || logical.correction_file.inode)
    return std::nullopt;
  const auto identity=corrections.file_identity();
  if (!identity) return std::nullopt;
  logical.correction_file=*identity;
  if (!corrections.path_identity_matches()) return std::nullopt;
  return logical;
}

DurableCorrectionRecoveryV2::DurableCorrectionRecoveryV2(
    std::filesystem::path path,std::optional<CorrectionBindingV2> requested)
    :path_(std::move(path)) {
  if (requested && !valid(*requested)) {
    status_=CorrectionRecoveryStatusV2::BindingMismatch;
    return;
  }
  const int flags=O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|
                  (requested ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) return;
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? CorrectionRecoveryStatusV2::WriterBusy
                            : CorrectionRecoveryStatusV2::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || !sync_parent(path_)) {
    fail(CorrectionRecoveryStatusV2::IoError);
    return;
  }
  recover(requested);
}
DurableCorrectionRecoveryV2::~DurableCorrectionRecoveryV2() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool DurableCorrectionRecoveryV2::path_identity_matches() const noexcept {
  return healthy_ && descriptor_>=0 && same_file(descriptor_,path_);
}
std::optional<std::array<std::uint64_t,3>>
DurableCorrectionRecoveryV2::journal_position() const noexcept {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0 || !path_identity_matches()) return std::nullopt;
  return std::array<std::uint64_t,3>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size)};
}
std::optional<std::array<std::uint64_t,3>>
DurableCorrectionRecoveryV2::validated_checkpoint_cut() const {
  const auto result=validated_checkpoint_fingerprint();
  if (!result) return std::nullopt;
  return std::array{(*result)[0],(*result)[1],(*result)[2]};
}

std::optional<std::array<std::uint64_t,4>>
DurableCorrectionRecoveryV2::validated_checkpoint_fingerprint() const {
  return checkpointed_ ? validated_journal_fingerprint() : std::nullopt;
}

std::optional<std::array<std::uint64_t,4>>
DurableCorrectionRecoveryV2::validated_journal_fingerprint() const {
  if (!path_identity_matches() || ::fsync(descriptor_)!=0) return std::nullopt;
  return observed_journal_fingerprint();
}

std::optional<std::array<std::uint64_t,4>>
DurableCorrectionRecoveryV2::observed_journal_fingerprint() const {
  struct stat before{},after{};
  if (!path_identity_matches() || ::fstat(descriptor_,&before)!=0 ||
      before.st_size<0) return std::nullopt;
  const auto binding_frame=encode(1,binding_);
  const auto marker_frame=checkpointed_ ? encode(2,binding_) :
                                          std::vector<std::uint8_t>{};
  if (before.st_size!=static_cast<off_t>(binding_frame.size()+
                                       marker_frame.size()))
    return std::nullopt;
  std::vector<std::uint8_t> observed(binding_frame.size());
  if (!read_frame(descriptor_,0,observed) || observed!=binding_frame ||
      (checkpointed_ && (!read_frame(descriptor_,binding_frame.size(),observed) ||
                         observed!=marker_frame)) || !path_identity_matches() ||
      ::fstat(descriptor_,&after)!=0 ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return std::nullopt;
  const auto prefix_crc=crc32(marker_frame,marker_frame.size(),
                              ~crc32(binding_frame,binding_frame.size()));
  return std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(after.st_dev),
      static_cast<std::uint64_t>(after.st_ino),
      static_cast<std::uint64_t>(after.st_size),prefix_crc};
}
void DurableCorrectionRecoveryV2::fail(
    CorrectionRecoveryStatusV2 status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
void DurableCorrectionRecoveryV2::recover(
    std::optional<CorrectionBindingV2> requested) {
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) {
    fail(CorrectionRecoveryStatusV2::IoError); return;
  }
  const auto size=static_cast<std::size_t>(info.st_size);
  if (size==0) {
    if (!requested) {
      fail(CorrectionRecoveryStatusV2::MissingBinding); return;
    }
    binding_=*requested;
    const auto frame=encode(1,binding_);
    if (!write_frame(descriptor_,frame) || ::fsync(descriptor_)!=0 ||
        !same_file(descriptor_,path_)) {
      fail(CorrectionRecoveryStatusV2::IoError); return;
    }
  } else {
    if (size<kFrame2 || size>2*kFrame3) {
      fail(CorrectionRecoveryStatusV2::CorruptJournal); return;
    }
    std::vector<std::uint8_t> header(10);
    if (!read_frame(descriptor_,0,header) || header[0]!='G' ||
        header[1]!='T' || header[2]!='R' || header[3]!='2') {
      fail(CorrectionRecoveryStatusV2::CorruptJournal); return;
    }
    std::size_t at=4;
    const auto frame_size=get(header,at,4);
    const auto version=get(header,at,2);
    if (!((version==2 && frame_size==kFrame2) ||
          (version==3 && frame_size==kFrame3)) ||
        size<frame_size || size>2*frame_size) {
      fail(CorrectionRecoveryStatusV2::CorruptJournal); return;
    }
    std::vector<std::uint8_t> frame(frame_size);
    if (!read_frame(descriptor_,0,frame) || !decode(frame,1,binding_)) {
      fail(CorrectionRecoveryStatusV2::CorruptJournal); return;
    }
    if (requested && *requested!=binding_) {
      fail(CorrectionRecoveryStatusV2::BindingMismatch); return;
    }
    if (size==2*frame_size) {
      CorrectionBindingV2 marker;
      if (!read_frame(descriptor_,frame_size,frame) ||
          !decode(frame,2,marker) || marker!=binding_) {
        fail(CorrectionRecoveryStatusV2::CorruptJournal); return;
      }
      checkpointed_=true;
    } else if (size>frame_size &&
               (::ftruncate(descriptor_,static_cast<off_t>(frame_size))!=0 ||
                ::fsync(descriptor_)!=0)) {
      fail(CorrectionRecoveryStatusV2::IoError); return;
    }
  }
  if (!same_file(descriptor_,path_)) {
    fail(CorrectionRecoveryStatusV2::IoError); return;
  }
  healthy_=true; status_=CorrectionRecoveryStatusV2::Ready;
}

CorrectionFlowStatusV2 DurableCorrectionRecoveryV2::reconcile(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    oms::DurableReservationLedger& oms) {
  return reconcile(ingress,ingress,corrections,oms);
}
CorrectionFlowStatusV2 DurableCorrectionRecoveryV2::reconcile(
    const execution::ExecutionIngressJournal& original_ingress,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    oms::DurableReservationLedger& oms) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || !same_file(descriptor_,path_)) {
    fail(CorrectionRecoveryStatusV2::IoError);
    return CorrectionFlowStatusV2::CheckpointIoError;
  }
  const auto original_cut=original_ingress.validated_wal_cut();
  const auto correction_cut=correction_ingress.validated_wal_cut();
  const auto correction_journal_cut=corrections.journal_position();
  auto recovery_cut=observed_journal_fingerprint();
  if (!original_cut || !correction_cut || !correction_journal_cut ||
      !recovery_cut || !oms.healthy() || !oms.path_identity_matches())
    return CorrectionFlowStatusV2::Mismatch;
  if (binding_.correction_file.device &&
      !corrections.matches_file_identity(binding_.correction_file))
    return CorrectionFlowStatusV2::Mismatch;
  const auto stream=original_ingress.stream();
  const auto& source=binding_.original_source;
  if (stream.tenant_id!=source.tenant_id ||
      stream.producer_id!=source.producer_id ||
      stream.partition_key!=source.partition_key ||
      stream.epoch!=source.epoch) return CorrectionFlowStatusV2::Mismatch;
  const auto correction_stream=correction_ingress.stream();
  const auto& correction_source=binding_.correction_source;
  if (correction_stream.tenant_id!=correction_source.tenant_id ||
      correction_stream.producer_id!=correction_source.producer_id ||
      correction_stream.partition_key!=correction_source.partition_key ||
      correction_stream.epoch!=correction_source.epoch)
    return CorrectionFlowStatusV2::Mismatch;
  const auto facts=original_ingress.ledger().snapshot();
  execution::ExecutionCorrectionLedgerV2 chains;
  const execution::TradeReportV1* original=nullptr;
  for (const auto& fact:facts) {
    const auto target=execution::ExecutionTargetKeyV2{
        fact.envelope.tenant_id,fact.venue_id,
        fact.venue_session_id,fact.execution_id};
    if (chains.append_original(target,fact.quantity_lots,
        {fact.envelope.tenant_id,fact.envelope.producer_id,
         fact.envelope.partition_key,stream.epoch,
         fact.envelope.event_id})!=execution::CorrectionStatusV2::Applied)
      return CorrectionFlowStatusV2::Mismatch;
    if ((target.tie()==binding_.target.tie()) !=
        (fact.envelope.event_id==source.event_id))
      return CorrectionFlowStatusV2::Mismatch;
    if (target.tie()==binding_.target.tie() &&
        fact.envelope.event_id==source.event_id) original=&fact;
  }
  if (!original) return checkpointed_ ? CorrectionFlowStatusV2::Mismatch
                                       : CorrectionFlowStatusV2::Pending;
  const auto& raw=correction_ingress.raw_corrections();
  const execution::ExecutionCorrectionV2* raw_found=nullptr;
  for (const auto& event:raw) {
    const auto same_source=
        event.source_key.tie()==binding_.correction_source.tie();
    const auto same_scope_id=
        event.tenant_id==binding_.target.tenant_id &&
        event.venue_id==binding_.target.venue_id &&
        event.target.venue_session_id==binding_.target.venue_session_id &&
        event.correction_id==binding_.correction_id;
    const auto same_target=event.target.tie()==binding_.target.tie();
    if (!same_source && !same_scope_id && !same_target) continue;
    if (raw_found ||
        event.source_key.tie()!=binding_.correction_source.tie() ||
        event.correction_id!=binding_.correction_id ||
        event.target.tie()!=binding_.target.tie() ||
        event.target_source_key.tie()!=source.tie())
      return CorrectionFlowStatusV2::Mismatch;
    raw_found=&event;
  }
  if (!raw_found)
    return checkpointed_ ? CorrectionFlowStatusV2::Mismatch
                         : CorrectionFlowStatusV2::Pending;
  const auto raw_event=*raw_found;
  if (!correction_ingress.validated_raw_correction_cut(raw_event))
    return CorrectionFlowStatusV2::Mismatch;
  const auto replay=corrections.replay_into(chains);
  if (replay!=execution::CorrectionStatusV2::Applied)
    return !checkpointed_ &&
           (replay==execution::CorrectionStatusV2::MissingTarget ||
            replay==execution::CorrectionStatusV2::MissingPredecessor)
        ? CorrectionFlowStatusV2::Pending : CorrectionFlowStatusV2::Mismatch;
  const auto& records=corrections.records();
  for (const auto& event:records) {
    const auto same_source=
        event.source_key.tie()==binding_.correction_source.tie();
    const auto same_correction_scope=
        event.tenant_id==binding_.target.tenant_id &&
        event.venue_id==binding_.target.venue_id &&
        event.target.venue_session_id==binding_.target.venue_session_id &&
        event.correction_id==binding_.correction_id;
    const auto same_target=event.target.tie()==binding_.target.tie();
    if ((same_source || same_correction_scope || same_target) &&
        (event.source_key.tie()!=binding_.correction_source.tie() ||
         event.correction_id!=binding_.correction_id ||
         event.target.tie()!=binding_.target.tie()))
      return CorrectionFlowStatusV2::Mismatch;
  }
  const auto found=std::find_if(records.begin(),records.end(),[this](const auto& e) {
    return e.correction_id==binding_.correction_id &&
           e.target.tie()==binding_.target.tie();
  });
  if (found==records.end()) return checkpointed_ ? CorrectionFlowStatusV2::Mismatch
                                                  : CorrectionFlowStatusV2::Pending;
  const auto event=*found;
  const bool replacing=event.kind==execution::CorrectionKindV2::Replace;
  const auto expected_lots=replacing ? event.replacement->quantity_lots : 0;
  const auto effective=chains.effective_lots(binding_.target);
  if (event.source_key.tie()!=binding_.correction_source.tie() ||
      event.target_source_key.tie()!=source.tie() ||
      event.tie()!=raw_event.tie() ||
      !effective || *effective!=expected_lots)
    return CorrectionFlowStatusV2::Mismatch;
  if (replacing) {
    const auto& replacement=*event.replacement;
    if (replacement.account_id!=original->account_id ||
        replacement.instrument_id!=original->instrument_id ||
        replacement.side!=original->side ||
        replacement.order_id!=original->order_id ||
        replacement.order_revision!=original->order_revision)
      return CorrectionFlowStatusV2::Mismatch;
  }
  const auto logical_cut=corrections.validated_durable_fingerprint(
      event,correction_journal_cut);
  if (!logical_cut) return CorrectionFlowStatusV2::Mismatch;
  const auto recorded=[&] {
    if (replacing) return oms.external_replacement_recorded(
        binding_.oms_command_id,binding_.target.tenant_id,
        binding_.target.venue_id,binding_.target.venue_session_id,
        binding_.target.execution_id,binding_.correction_id,
        original->quantity_lots,original->price_ticks,*event.replacement);
    return oms.external_reverse_command_recorded(
        binding_.oms_command_id,binding_.target.tenant_id,
        binding_.target.venue_id,binding_.target.venue_session_id,
        binding_.target.execution_id,binding_.correction_id,
        original->quantity_lots) && oms.external_reverse_recorded(
        binding_.target.tenant_id,binding_.target.execution_id,
        binding_.correction_id,original->quantity_lots,
        original->order_id,original->order_revision,original->account_id,
        original->venue_id,original->instrument_id,original->side,
        original->venue_session_id);
  };
  const bool reconciled=original_ingress.recovered_via_reconciliation(
      original->envelope.producer_sequence);
  const auto evidence_matches=[&] {
    if (original_ingress.validated_wal_cut()!=original_cut ||
        correction_ingress.validated_wal_cut()!=correction_cut)
      return false;
    if (reconciled) {
      const auto reservation=original_ingress.reconciled_external_reservation(
          *original);
      // An already recorded Replace changes the stored fill quantity.
      const auto lots=replacing && recorded()
          ? expected_lots : original->quantity_lots;
      if (!reservation || oms.external_fill_match(
          binding_.target.tenant_id,binding_.target.venue_id,
          binding_.target.venue_session_id,binding_.target.execution_id,
          *reservation,lots)!=true)
        return false;
    }
    const auto order_match=oms.external_fill_order_match(
        binding_.target.tenant_id,binding_.target.venue_id,
        binding_.target.venue_session_id,binding_.target.execution_id,
        original->order_id,original->order_revision,original->account_id,
        original->instrument_id,original->side);
    return order_match!=false &&
           original_ingress.observed_wal_matches_disk(*original_cut) &&
           correction_ingress.observed_wal_matches_disk(*correction_cut) &&
           corrections.journal_position()==correction_journal_cut &&
           corrections.validated_durable_fingerprint(event,correction_journal_cut)==
               logical_cut &&
           oms.path_identity_matches() &&
           observed_journal_fingerprint()==recovery_cut;
  };
  if (checkpointed_) {
    if (!recorded() || !evidence_matches())
      return CorrectionFlowStatusV2::Mismatch;
    return CorrectionFlowStatusV2::Replay;
  }
  if (!evidence_matches()) return CorrectionFlowStatusV2::Mismatch;
  const auto result=replacing
      ? oms.replace_external_fill_v2(
          binding_.oms_command_id,binding_.target.tenant_id,
          binding_.target.venue_id,binding_.target.venue_session_id,
          binding_.target.execution_id,binding_.correction_id,
          original->quantity_lots,original->price_ticks,*event.replacement)
      : oms.reverse_external_fill_v2(
          binding_.oms_command_id,binding_.target.tenant_id,
          binding_.target.venue_id,binding_.target.venue_session_id,
          binding_.target.execution_id,binding_.correction_id,
          original->quantity_lots);
  if (result==oms::Status::IoError)
    return CorrectionFlowStatusV2::OmsRecoveryRequired;
  if (result!=oms::Status::Ok && result!=oms::Status::Replay)
    return CorrectionFlowStatusV2::OmsRejected;
  if (!recorded()) return CorrectionFlowStatusV2::Mismatch;
  if (!evidence_matches()) return CorrectionFlowStatusV2::Mismatch;
  const auto marker=encode(2,binding_);
  if (!same_file(descriptor_,path_) || !write_frame(descriptor_,marker) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(CorrectionRecoveryStatusV2::IoError);
    return CorrectionFlowStatusV2::CheckpointIoError;
  }
  checkpointed_=true;
  (*recovery_cut)[2]+=marker.size();
  (*recovery_cut)[3]=crc32(marker,marker.size(),
                          ~static_cast<std::uint32_t>((*recovery_cut)[3]));
  if (!evidence_matches()) return CorrectionFlowStatusV2::Mismatch;
  return result==oms::Status::Ok ? CorrectionFlowStatusV2::Applied
                                 : CorrectionFlowStatusV2::Replay;
}

} // namespace gtrader::execution_flow
