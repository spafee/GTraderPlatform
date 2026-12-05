#include <gtrader/execution/durable_correction_journal_v2.hpp>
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

namespace gtrader::execution {
namespace {
constexpr std::size_t kFields=24;
constexpr std::size_t kFrame=4+4+2+1+kFields*8+4+4;
constexpr std::size_t kReplaceFields=7;
constexpr std::size_t kReplaceFrame=kFrame+kReplaceFields*8;
constexpr std::uint32_t kMarker=0x434f4d54;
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
std::array<std::uint64_t,kFields> fields(const ExecutionCorrectionV2& e) {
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
std::vector<std::uint8_t> encode(const ExecutionCorrectionV2& e) {
  std::vector<std::uint8_t> out{'G','T','C','2'};
  const bool replacing=e.kind==CorrectionKindV2::Replace;
  put(out,replacing ? kReplaceFrame : kFrame,4);
  put(out,replacing ? 3 : 2,2);
  put(out,static_cast<std::uint8_t>(e.kind),1);
  for (const auto field:fields(e)) put(out,field,8);
  if (replacing) {
    const auto& replacement=*e.replacement;
    for (const auto field:{replacement.account_id,replacement.instrument_id,
                           static_cast<std::uint64_t>(replacement.side),
                           replacement.order_id,replacement.order_revision,
                           replacement.quantity_lots,
                           static_cast<std::uint64_t>(replacement.price_ticks)})
      put(out,field,8);
  }
  put(out,crc32(out,out.size()),4); put(out,kMarker,4);
  return out;
}
bool decode(const std::vector<std::uint8_t>& in,ExecutionCorrectionV2& e) {
  if ((in.size()!=kFrame && in.size()!=kReplaceFrame) ||
      in[0]!='G' || in[1]!='T' ||
      in[2]!='C' || in[3]!='2') return false;
  std::size_t at=4;
  const auto length=get(in,at,4);
  const auto version=get(in,at,2);
  const auto kind=get(in,at,1);
  if (length!=in.size() ||
      !((version==2 && length==kFrame &&
         kind==static_cast<std::uint8_t>(CorrectionKindV2::Reverse)) ||
        (version==3 && length==kReplaceFrame &&
         kind==static_cast<std::uint8_t>(CorrectionKindV2::Replace))))
    return false;
  e.kind=static_cast<CorrectionKindV2>(kind);
  std::array<std::uint64_t,kFields> f{};
  for (auto& value:f) value=get(in,at,8);
  e.source_event_id=f[0]; e.tenant_id=f[1]; e.venue_id=f[2];
  e.producer_id=f[3]; e.source_epoch=f[4]; e.producer_sequence=f[5];
  e.correction_id=f[6]; e.target_source_event_id=f[7];
  e.target={f[8],f[9],f[10],f[11]};
  e.predecessor_revision=f[12]; e.revision=f[13];
  e.source_key={f[14],f[15],f[16],f[17],f[18]};
  e.target_source_key={f[19],f[20],f[21],f[22],f[23]};
  if (version==3) {
    e.replacement=contracts::ReplacementTradeV2{
        get(in,at,8),get(in,at,8),
        static_cast<contracts::Side>(get(in,at,8)),get(in,at,8),
        get(in,at,8),get(in,at,8),
        static_cast<std::int64_t>(get(in,at,8))};
  }
  if (at!=in.size()-8) return false;
  if (get(in,at,4)!=crc32(in,in.size()-8) || get(in,at,4)!=kMarker)
    return false;
  return ExecutionCorrectionLedgerV2::valid_event(e);
}
bool same_file(int fd,const std::filesystem::path& path,
               std::optional<CorrectionFileIdentityV2> expected={}) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
         (!expected ||
          (static_cast<std::uint64_t>(opened.st_dev)==expected->device &&
           static_cast<std::uint64_t>(opened.st_ino)==expected->inode));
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
bool read_all(int fd,std::size_t offset,std::vector<std::uint8_t>& bytes) {
  std::size_t done{};
  while (done<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+done,bytes.size()-done,
                             static_cast<off_t>(offset+done));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
bool write_all(int fd,const std::vector<std::uint8_t>& bytes) {
  std::size_t done{};
  while (done<bytes.size()) {
    const auto count=::write(fd,bytes.data()+done,bytes.size()-done);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
} // namespace

DurableCorrectionJournalV2::DurableCorrectionJournalV2(
    std::filesystem::path path,CorrectionJournalOpenModeV2 mode,
    std::optional<CorrectionFileIdentityV2> expected_file)
    :path_(std::move(path)),expected_file_(expected_file) {
  if (expected_file_ &&
      (mode==CorrectionJournalOpenModeV2::CreateIfMissing ||
       !expected_file_->device || !expected_file_->inode)) return;
  if (mode==CorrectionJournalOpenModeV2::RecoverPrepared && !expected_file_) return;
  const int flags=O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|
      (mode==CorrectionJournalOpenModeV2::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) return;
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0 ||
      !same_file(descriptor_,path_,expected_file_) || !sync_parent(path_))
    return;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) return;
  const auto size=static_cast<std::size_t>(info.st_size);
  if (size==0 && mode==CorrectionJournalOpenModeV2::RecoverExisting) return;
  std::size_t offset{};
  while (size-offset>=10) {
    std::vector<std::uint8_t> header(10);
    if (!read_all(descriptor_,offset,header)) return;
    if (header[0]!='G' || header[1]!='T' || header[2]!='C' ||
        header[3]!='2') return;
    std::size_t at=4;
    const auto length=get(header,at,4);
    const auto version=get(header,at,2);
    if (!((version==2 && length==kFrame) ||
          (version==3 && length==kReplaceFrame))) return;
    if (size-offset<length) break;
    std::vector<std::uint8_t> frame(length);
    ExecutionCorrectionV2 event;
    if (!read_all(descriptor_,offset,frame) || !decode(frame,event)) return;
    for (const auto& prior:records_) {
      if ((prior.tenant_id==event.tenant_id &&
           prior.venue_id==event.venue_id &&
           prior.target.venue_session_id==event.target.venue_session_id &&
           prior.correction_id==event.correction_id) ||
          prior.source_key.tie()==event.source_key.tie() ||
          (prior.target.tie()==event.target.tie() &&
           prior.revision==event.revision)) return;
    }
    records_.push_back(event);
    offset+=length;
  }
  if (mode!=CorrectionJournalOpenModeV2::CreateIfMissing && offset==0 &&
      (mode!=CorrectionJournalOpenModeV2::RecoverPrepared || size!=0))
    return;
  if (offset<size &&
      (!same_file(descriptor_,path_,expected_file_) ||
       ::ftruncate(descriptor_,static_cast<off_t>(offset))!=0 ||
       ::fsync(descriptor_)!=0)) return;
  healthy_=same_file(descriptor_,path_,expected_file_);
}
DurableCorrectionJournalV2::~DurableCorrectionJournalV2() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool DurableCorrectionJournalV2::path_identity_matches() const noexcept {
  return healthy_ && descriptor_>=0 &&
         same_file(descriptor_,path_,expected_file_);
}
std::optional<std::array<std::uint64_t,3>>
DurableCorrectionJournalV2::journal_position() const noexcept {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0 || !path_identity_matches()) return std::nullopt;
  return std::array<std::uint64_t,3>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size)};
}
std::optional<std::array<std::uint64_t,3>>
DurableCorrectionJournalV2::validated_durable_cut(
    const ExecutionCorrectionV2& event,
    std::optional<std::array<std::uint64_t,3>> expected_cut) const {
  const auto result=validated_durable_fingerprint(event,expected_cut);
  if (!result) return std::nullopt;
  return std::array{(*result)[0],(*result)[1],(*result)[2]};
}

std::optional<std::array<std::uint64_t,4>>
DurableCorrectionJournalV2::validated_durable_fingerprint(
    const ExecutionCorrectionV2& event,
    std::optional<std::array<std::uint64_t,3>> expected_cut) const {
  if (std::count_if(records_.begin(),records_.end(),
          [&](const auto& candidate) {
            return candidate.tie()==event.tie();
          })!=1) return std::nullopt;
  const auto before=journal_position();
  if (!before) return std::nullopt;
  const auto cut=expected_cut.value_or(*before);
  if (cut[0]!=(*before)[0] || cut[1]!=(*before)[1] ||
      cut[2]>(*before)[2] || ::fsync(descriptor_)!=0 ||
      journal_position()!=before) return std::nullopt;
  std::uint64_t offset{};
  bool event_in_prefix=false;
  bool frame_boundary=false;
  std::uint32_t prefix_crc{};
  for (const auto& record:records_) {
    const auto expected=encode(record);
    if (offset>(*before)[2] ||
        expected.size()>(*before)[2]-offset) return std::nullopt;
    std::vector<std::uint8_t> actual(expected.size());
    if (!read_all(descriptor_,static_cast<std::size_t>(offset),actual) ||
        actual!=expected) return std::nullopt;
    offset+=expected.size();
    if (offset<=cut[2]) {
      prefix_crc=crc32(actual,actual.size(),~prefix_crc);
      if (record.tie()==event.tie()) event_in_prefix=true;
    }
    if (offset==cut[2]) frame_boundary=true;
  }
  if (!event_in_prefix || !frame_boundary ||
      offset!=(*before)[2] || journal_position()!=before) return std::nullopt;
  return std::array<std::uint64_t,4>{cut[0],cut[1],cut[2],prefix_crc};
}
std::optional<CorrectionFileIdentityV2>
DurableCorrectionJournalV2::file_identity() const noexcept {
  if (!path_identity_matches()) return std::nullopt;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || !S_ISREG(info.st_mode) ||
      !path_identity_matches()) return std::nullopt;
  return CorrectionFileIdentityV2{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino)};
}
bool DurableCorrectionJournalV2::matches_file_identity(
    CorrectionFileIdentityV2 expected) const noexcept {
  return expected.device && expected.inode && expected_file_ &&
         expected_file_->device==expected.device &&
         expected_file_->inode==expected.inode && healthy_ && descriptor_>=0 &&
         same_file(descriptor_,path_,expected);
}
CorrectionStatusV2 DurableCorrectionJournalV2::commit(
    const ExecutionCorrectionV2& event) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || !same_file(descriptor_,path_,expected_file_))
    return CorrectionStatusV2::IoError;
  for (const auto& prior:records_) {
    if (prior.tenant_id==event.tenant_id &&
        prior.venue_id==event.venue_id &&
        prior.target.venue_session_id==event.target.venue_session_id &&
        prior.correction_id==event.correction_id)
      return prior.tie()==event.tie() ? CorrectionStatusV2::Replay
                                    : CorrectionStatusV2::IdentityConflict;
    if (prior.source_key.tie()==event.source_key.tie() ||
        (prior.target.tie()==event.target.tie() &&
         prior.revision==event.revision))
      return CorrectionStatusV2::IdentityConflict;
  }
  if (!ExecutionCorrectionLedgerV2::valid_event(event))
    return CorrectionStatusV2::Invalid;
  const auto frame=encode(event);
  if (!write_all(descriptor_,frame) || ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_,expected_file_)) {
    healthy_=false;
    return CorrectionStatusV2::IoError;
  }
  records_.push_back(event);
  return CorrectionStatusV2::DurableCommitted;
}
CorrectionStatusV2 DurableCorrectionJournalV2::replay_into(
    ExecutionCorrectionLedgerV2& ledger) const {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || !same_file(descriptor_,path_,expected_file_))
    return CorrectionStatusV2::Invalid;
  for (const auto& event:records_) {
    const auto result=ledger.apply(event);
    if (result!=CorrectionStatusV2::Applied &&
        result!=CorrectionStatusV2::Replay) return result;
  }
  return CorrectionStatusV2::Applied;
}
} // namespace gtrader::execution
