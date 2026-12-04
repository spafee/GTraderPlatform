#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::execution_flow {
namespace {

constexpr std::size_t kFixedSize=68;
constexpr std::size_t kMaxPathSize=4096;
constexpr std::size_t kMaxCutSources=1024;
constexpr std::uint32_t kMarker=0x434f4d54;

void put_u16(std::vector<std::uint8_t>& out,std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value>>8));
  out.push_back(static_cast<std::uint8_t>(value));
}
void put_u32(std::vector<std::uint8_t>& out,std::uint32_t value) {
  for (int shift=24;shift>=0;shift-=8)
    out.push_back(static_cast<std::uint8_t>(value>>shift));
}
void put_u64(std::vector<std::uint8_t>& out,std::uint64_t value) {
  for (int shift=56;shift>=0;shift-=8)
    out.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint16_t read_u16(const std::vector<std::uint8_t>& in,std::size_t at) {
  return static_cast<std::uint16_t>((in[at]<<8)|in[at+1]);
}
std::uint32_t read_u32(const std::vector<std::uint8_t>& in,std::size_t at) {
  std::uint32_t value{};
  for (std::size_t i=0;i<4;++i) value=(value<<8)|in[at+i];
  return value;
}
std::uint64_t read_u64(const std::vector<std::uint8_t>& in,std::size_t at) {
  std::uint64_t value{};
  for (std::size_t i=0;i<8;++i) value=(value<<8)|in[at+i];
  return value;
}
std::uint32_t checksum(const std::uint8_t* data,std::size_t size) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    crc^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  return ~crc;
}
bool write_all(int descriptor,const std::vector<std::uint8_t>& bytes) {
  std::size_t written{};
  while (written<bytes.size()) {
    const auto count=::write(descriptor,bytes.data()+written,
                             bytes.size()-written);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    written+=static_cast<std::size_t>(count);
  }
  return true;
}
bool read_exact(int descriptor,std::size_t offset,
                std::vector<std::uint8_t>& bytes) {
  std::size_t consumed{};
  while (consumed<bytes.size()) {
    const auto count=::pread(descriptor,bytes.data()+consumed,
                             bytes.size()-consumed,
                             static_cast<off_t>(offset+consumed));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    consumed+=static_cast<std::size_t>(count);
  }
  return true;
}
bool same_file(int descriptor,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(descriptor,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int descriptor=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (descriptor<0) return false;
  const bool okay=::fsync(descriptor)==0;
  ::close(descriptor);
  return okay;
}
bool valid_path(const std::filesystem::path& path) {
  const auto bytes=path.string();
  return path.is_absolute() && path.lexically_normal()==path &&
         !bytes.empty() && bytes.size()<=kMaxPathSize &&
         bytes.find('\0')==std::string::npos;
}
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return a.tenant_id==b.tenant_id && a.producer_id==b.producer_id &&
         a.partition_key==b.partition_key && a.epoch==b.epoch;
}
bool same_registration(const RegisteredIngressSourceV1& a,
                       const RegisteredIngressSourceV1& b) {
  return same_stream(a.stream,b.stream) && a.path==b.path &&
         a.device==b.device && a.inode==b.inode;
}
bool same_registrations(
    const std::vector<RegisteredIngressSourceV1>& a,
    const std::vector<RegisteredIngressSourceV1>& b) {
  return a.size()==b.size() &&
         std::equal(a.begin(),a.end(),b.begin(),same_registration);
}
bool registered_paths_match(
    const std::vector<RegisteredIngressSourceV1>& sources) {
  for (const auto& source:sources) {
    struct stat info{};
    if (::lstat(source.path.c_str(),&info)!=0 ||
        !S_ISREG(info.st_mode) ||
        static_cast<std::uint64_t>(info.st_dev)!=source.device ||
        static_cast<std::uint64_t>(info.st_ino)!=source.inode)
      return false;
  }
  return true;
}
std::vector<std::uint8_t> encode(const RegisteredIngressSourceV1& source) {
  const auto path=source.path.string();
  std::vector<std::uint8_t> frame{'G','T','S','1'};
  put_u32(frame,static_cast<std::uint32_t>(kFixedSize+path.size()));
  put_u16(frame,1);
  put_u64(frame,source.stream.tenant_id);
  put_u64(frame,source.stream.producer_id);
  put_u64(frame,source.stream.partition_key);
  put_u64(frame,source.stream.epoch);
  put_u64(frame,source.device);
  put_u64(frame,source.inode);
  put_u16(frame,static_cast<std::uint16_t>(path.size()));
  frame.insert(frame.end(),path.begin(),path.end());
  put_u32(frame,checksum(frame.data(),frame.size()));
  put_u32(frame,kMarker);
  return frame;
}

bool registrations_match_disk(int descriptor,const std::filesystem::path& path,
    const std::vector<RegisteredIngressSourceV1>& sources,
    std::optional<std::size_t> torn_file_size={}) {
  struct stat before{},after{};
  if (!same_file(descriptor,path) || ::fstat(descriptor,&before)!=0 ||
      before.st_size<0) return false;
  const auto size=static_cast<std::size_t>(before.st_size);
  if (torn_file_size && size!=*torn_file_size) return false;
  std::vector<std::uint8_t> frame;
  std::size_t offset{};
  for (const auto& source:sources) {
    const auto expected=encode(source);
    if (expected.size()>size-offset) return false;
    frame.resize(expected.size());
    if (!read_exact(descriptor,offset,frame) || frame!=expected) return false;
    offset+=frame.size();
  }
  if ((!torn_file_size && offset!=size) || !same_file(descriptor,path) ||
      ::fstat(descriptor,&after)!=0 || before.st_size!=after.st_size)
    return false;
#ifdef __APPLE__
  const auto& modified_before=before.st_mtimespec;
  const auto& modified_after=after.st_mtimespec;
  const auto& changed_before=before.st_ctimespec;
  const auto& changed_after=after.st_ctimespec;
#else
  const auto& modified_before=before.st_mtim;
  const auto& modified_after=after.st_mtim;
  const auto& changed_before=before.st_ctim;
  const auto& changed_after=after.st_ctim;
#endif
  return modified_before.tv_sec==modified_after.tv_sec &&
      modified_before.tv_nsec==modified_after.tv_nsec &&
      changed_before.tv_sec==changed_after.tv_sec &&
      changed_before.tv_nsec==changed_after.tv_nsec;
}

bool decode(const std::vector<std::uint8_t>& frame,
            RegisteredIngressSourceV1& source) {
  if (frame.size()<kFixedSize || frame.size()>kFixedSize+kMaxPathSize ||
      frame[0]!='G' || frame[1]!='T' || frame[2]!='S' || frame[3]!='1' ||
      read_u32(frame,4)!=frame.size() || read_u16(frame,8)!=1 ||
      read_u16(frame,58)!=frame.size()-kFixedSize ||
      read_u32(frame,frame.size()-8)!=
          checksum(frame.data(),frame.size()-8) ||
      read_u32(frame,frame.size()-4)!=kMarker) return false;
  source.stream={read_u64(frame,10),read_u64(frame,18),
                 read_u64(frame,26),read_u64(frame,34)};
  source.device=read_u64(frame,42);
  source.inode=read_u64(frame,50);
  source.path=std::string(frame.begin()+60,frame.end()-8);
  return source.stream.tenant_id && source.stream.producer_id &&
         source.stream.partition_key && source.stream.epoch &&
         source.device && source.inode && valid_path(source.path);
}

struct DecodedRegistryCut {
  std::uint32_t checksum{};
  std::vector<RegisteredIngressSourceV1> sources;
};
std::optional<DecodedRegistryCut> read_registry_prefix(
    int descriptor,std::size_t size) {
  if (!size || size>kMaxCutSources*(kFixedSize+kMaxPathSize))
    return std::nullopt;
  std::vector<std::uint8_t> bytes(size);
  if (!read_exact(descriptor,0,bytes)) return std::nullopt;
  DecodedRegistryCut result;
  result.checksum=checksum(bytes.data(),bytes.size());
  std::size_t offset{};
  while (offset<size) {
    if (size-offset<8 || result.sources.size()==kMaxCutSources ||
        bytes[offset]!='G' || bytes[offset+1]!='T' ||
        bytes[offset+2]!='S' || bytes[offset+3]!='1')
      return std::nullopt;
    std::vector<std::uint8_t> header(bytes.begin()+static_cast<std::ptrdiff_t>(offset),
                                      bytes.begin()+static_cast<std::ptrdiff_t>(offset+8));
    const auto length=read_u32(header,4);
    if (length<kFixedSize || length>kFixedSize+kMaxPathSize ||
        length>size-offset) return std::nullopt;
    std::vector<std::uint8_t> frame(
        bytes.begin()+static_cast<std::ptrdiff_t>(offset),
        bytes.begin()+static_cast<std::ptrdiff_t>(offset+length));
    RegisteredIngressSourceV1 source;
    if (!decode(frame,source) ||
        std::any_of(result.sources.begin(),result.sources.end(),
            [&](const auto& prior) {
              return same_stream(prior.stream,source.stream) ||
                     prior.path==source.path;
            })) return std::nullopt;
    result.sources.push_back(std::move(source));
    offset+=length;
  }
  return result;
}

} // namespace

DurableIngressSourceRegistry::DurableIngressSourceRegistry(
    std::filesystem::path path,SourceRegistryOpenMode mode)
    : path_(std::move(path)) {
  const int flags=O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|
      (mode==SourceRegistryOpenMode::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) {
    fail(errno==ENOENT ? SourceRegistryStatus::MissingRegistry
                      : SourceRegistryStatus::IoError);
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? SourceRegistryStatus::WriterBusy
                           : SourceRegistryStatus::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || !sync_parent(path_)) {
    fail(SourceRegistryStatus::IoError); return;
  }
  recover(mode);
}
DurableIngressSourceRegistry::~DurableIngressSourceRegistry() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool DurableIngressSourceRegistry::path_identity_matches() const noexcept {
  return healthy_ && descriptor_>=0 && same_file(descriptor_,path_);
}
std::optional<std::vector<RegisteredIngressSourceV1>>
DurableIngressSourceRegistry::validated_registrations() const {
  std::lock_guard lock(cut_mutex_);
  if (!healthy_ || !registrations_match_disk(descriptor_,path_,sources_))
    return std::nullopt;
  return sources_;
}
std::optional<std::pair<std::uint64_t,std::uint64_t>>
DurableIngressSourceRegistry::file_identity() const noexcept {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0)
    return std::nullopt;
  return std::pair{static_cast<std::uint64_t>(info.st_dev),
                   static_cast<std::uint64_t>(info.st_ino)};
}
void DurableIngressSourceRegistry::fail(SourceRegistryStatus status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
void DurableIngressSourceRegistry::recover(SourceRegistryOpenMode mode) {
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) {
    fail(SourceRegistryStatus::IoError); return;
  }
  const auto size=static_cast<std::size_t>(info.st_size);
  if (size==0 && mode==SourceRegistryOpenMode::RecoverExisting) {
    fail(SourceRegistryStatus::MissingRegistry); return;
  }
  std::size_t offset{};
  while (offset<size) {
    if (size-offset<8) break;
    std::vector<std::uint8_t> header(8);
    if (!read_exact(descriptor_,offset,header)) {
      fail(SourceRegistryStatus::IoError); return;
    }
    if (header[0]!='G' || header[1]!='T' || header[2]!='S' ||
        header[3]!='1') {
      fail(SourceRegistryStatus::CorruptJournal); return;
    }
    const auto length=read_u32(header,4);
    if (length<kFixedSize || length>kFixedSize+kMaxPathSize) {
      fail(SourceRegistryStatus::CorruptJournal); return;
    }
    if (size-offset<length) break;
    std::vector<std::uint8_t> frame(length);
    if (!read_exact(descriptor_,offset,frame)) {
      fail(SourceRegistryStatus::IoError); return;
    }
    RegisteredIngressSourceV1 source;
    if (!decode(frame,source) ||
        std::any_of(sources_.begin(),sources_.end(),[&](const auto& prior) {
          return same_stream(prior.stream,source.stream) ||
                 prior.path==source.path;
        })) {
      fail(SourceRegistryStatus::CorruptJournal); return;
    }
    sources_.push_back(std::move(source));
    offset+=length;
  }
  if (offset<size &&
      (!registrations_match_disk(descriptor_,path_,sources_,size) ||
       ::ftruncate(descriptor_,static_cast<off_t>(offset))!=0 ||
       ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_))) {
    fail(SourceRegistryStatus::IoError); return;
  }
  if (!registrations_match_disk(descriptor_,path_,sources_)) {
    fail(SourceRegistryStatus::IoError); return;
  }
  if (sources_.empty() && mode==SourceRegistryOpenMode::RecoverExisting) {
    fail(SourceRegistryStatus::MissingRegistry); return;
  }
  healthy_=true; status_=SourceRegistryStatus::Ready;
}
bool DurableIngressSourceRegistry::register_source(
    const execution::ExecutionIngressJournal& ingress) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  std::lock_guard lock(cut_mutex_);
  if (!healthy_ || !same_file(descriptor_,path_) ||
      !ingress.path_identity_matches() ||
      !valid_path(ingress.path())) {
    fail(SourceRegistryStatus::SourceMismatch); return false;
  }
  struct stat info{};
  if (::lstat(ingress.path().c_str(),&info)!=0 ||
      !S_ISREG(info.st_mode)) {
    fail(SourceRegistryStatus::SourceMismatch); return false;
  }
  const RegisteredIngressSourceV1 source{
      ingress.stream(),ingress.path(),static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino)};
  if (!ingress.path_identity_matches()) {
    fail(SourceRegistryStatus::SourceMismatch); return false;
  }
  if (!registrations_match_disk(descriptor_,path_,sources_)) {
    fail(SourceRegistryStatus::IoError); return false;
  }
  for (const auto& existing : sources_) {
    if (same_registration(existing,source)) return true;
    if (same_stream(existing.stream,source.stream) ||
        existing.path==source.path) {
      fail(SourceRegistryStatus::SourceMismatch); return false;
    }
  }
  const auto frame=encode(source);
  if (!same_file(descriptor_,path_) || !write_all(descriptor_,frame) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(SourceRegistryStatus::IoError); return false;
  }
  struct stat current{};
  if (!ingress.path_identity_matches() ||
      ::lstat(ingress.path().c_str(),&current)!=0 ||
      !S_ISREG(current.st_mode) ||
      static_cast<std::uint64_t>(current.st_dev)!=source.device ||
      static_cast<std::uint64_t>(current.st_ino)!=source.inode) {
    fail(SourceRegistryStatus::SourceMismatch); return false;
  }
  sources_.push_back(source);
  if (!registrations_match_disk(descriptor_,path_,sources_)) {
    sources_.pop_back();
    fail(SourceRegistryStatus::IoError); return false;
  }
  return true;
}

std::optional<SourceRegistryCutV1>
DurableIngressSourceRegistry::capture_cut() const {
  std::lock_guard lock(cut_mutex_);
  struct stat before{},after{};
  if (!healthy_ || descriptor_<0 || !same_file(descriptor_,path_) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<=0 ||
      static_cast<std::uint64_t>(before.st_size)>
          kMaxCutSources*(kFixedSize+kMaxPathSize)) return std::nullopt;
  const auto parsed=read_registry_prefix(
      descriptor_,static_cast<std::size_t>(before.st_size));
  if (!parsed || !same_registrations(parsed->sources,sources_) ||
      !registered_paths_match(parsed->sources) ||
      !same_file(descriptor_,path_) || ::fstat(descriptor_,&after)!=0 ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return std::nullopt;
  SourceRegistryCutV1 result;
  result.device=static_cast<std::uint64_t>(before.st_dev);
  result.inode=static_cast<std::uint64_t>(before.st_ino);
  result.byte_size=static_cast<std::uint64_t>(before.st_size);
  result.prefix_crc32=parsed->checksum;
  result.sources=parsed->sources;
  return result;
}

bool DurableIngressSourceRegistry::verify_cut(
    const SourceRegistryCutV1& cut,SourceCutMatchMode mode) const {
  std::lock_guard lock(cut_mutex_);
  struct stat before{},after{};
  if (!healthy_ || descriptor_<0 || cut.version!=1 ||
      (mode!=SourceCutMatchMode::Exact &&
       mode!=SourceCutMatchMode::Prefix) || !cut.device ||
      !cut.inode || !cut.byte_size || cut.sources.empty() ||
      cut.sources.size()>kMaxCutSources || !same_file(descriptor_,path_) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=cut.device ||
      static_cast<std::uint64_t>(before.st_ino)!=cut.inode ||
      static_cast<std::uint64_t>(before.st_size)<cut.byte_size ||
      static_cast<std::uint64_t>(before.st_size)>
          kMaxCutSources*(kFixedSize+kMaxPathSize) ||
      (mode==SourceCutMatchMode::Exact &&
       static_cast<std::uint64_t>(before.st_size)!=cut.byte_size))
    return false;
  const auto current=read_registry_prefix(
      descriptor_,static_cast<std::size_t>(before.st_size));
  const auto recorded=read_registry_prefix(
      descriptor_,static_cast<std::size_t>(cut.byte_size));
  if (!current || !recorded ||
      !same_registrations(current->sources,sources_) ||
      !same_registrations(recorded->sources,cut.sources) ||
      current->sources.size()<recorded->sources.size() ||
      !std::equal(recorded->sources.begin(),recorded->sources.end(),
                  current->sources.begin(),same_registration) ||
      recorded->checksum!=cut.prefix_crc32 ||
      !registered_paths_match(current->sources) ||
      !same_file(descriptor_,path_) || ::fstat(descriptor_,&after)!=0 ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return false;
  return mode==SourceCutMatchMode::Prefix ||
         current->sources.size()==cut.sources.size();
}

RegisteredSourceOpenResultV1 open_registered_sources_observed(
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  // Recovery callbacks can register another source. Hold our starting
  // membership by value across recovery and verify it again before return.
  const auto registrations=registry.validated_registrations();
  if (!registrations || registrations->empty())
    return {RegisteredSourceOpenStatusV1::RegistryUnavailable,{},{}};
  OpenedIngressSourcesV1 opened;
  opened.reserve(registrations->size());
  for (std::size_t i=0;i<registrations->size();++i) {
    const auto& source=(*registrations)[i];
    struct stat before{},after{};
    if (::lstat(source.path.c_str(),&before)!=0)
      return {errno==ENOENT ? RegisteredSourceOpenStatusV1::MissingSource :
                              RegisteredSourceOpenStatusV1::IoError,i,{}};
    if (!S_ISREG(before.st_mode) ||
        static_cast<std::uint64_t>(before.st_dev)!=source.device ||
        static_cast<std::uint64_t>(before.st_ino)!=source.inode)
      return {RegisteredSourceOpenStatusV1::IdentityMismatch,i,{}};
    auto journal=std::make_unique<execution::ExecutionIngressJournal>(
        source.path,source.stream,std::function<int(int)>{},
        execution::IngressOpenMode::RecoverExisting,
        execution::IngressFileIdentityV1{source.device,source.inode},
        recovery_admission,
        reconciliation_verifier);
    if (!journal->healthy()) {
      RegisteredSourceOpenStatusV1 status=
          RegisteredSourceOpenStatusV1::IoError;
      switch (journal->recovery_status()) {
      case execution::JournalRecoveryStatus::WriterBusy:
        status=RegisteredSourceOpenStatusV1::WriterBusy; break;
      case execution::JournalRecoveryStatus::SourceMismatch:
        status=RegisteredSourceOpenStatusV1::IdentityMismatch; break;
      case execution::JournalRecoveryStatus::CorruptJournal:
        status=RegisteredSourceOpenStatusV1::CorruptJournal; break;
      case execution::JournalRecoveryStatus::UnsupportedVersion:
        status=RegisteredSourceOpenStatusV1::UnsupportedJournal; break;
      case execution::JournalRecoveryStatus::BusinessConflict:
        status=RegisteredSourceOpenStatusV1::BusinessConflict; break;
      default: break;
      }
      return {status,i,{}};
    }
    if (::lstat(source.path.c_str(),&after)!=0)
      return {errno==ENOENT ? RegisteredSourceOpenStatusV1::MissingSource :
                              RegisteredSourceOpenStatusV1::IoError,i,{}};
    if (!journal->path_identity_matches() || !S_ISREG(after.st_mode) ||
        static_cast<std::uint64_t>(after.st_dev)!=source.device ||
        static_cast<std::uint64_t>(after.st_ino)!=source.inode)
      return {RegisteredSourceOpenStatusV1::IdentityMismatch,i,{}};
    opened.push_back(std::move(journal));
  }
  const auto current=registry.validated_registrations();
  if (!current || !same_registrations(*registrations,*current))
    return {RegisteredSourceOpenStatusV1::RegistryUnavailable,{},{}};
  // Check the bytes observed during recovery after the last user callback.
  for (std::size_t i=0;i<opened.size();++i) {
    if (!opened[i]->path_identity_matches())
      return {RegisteredSourceOpenStatusV1::IdentityMismatch,i,{}};
    if (!opened[i]->observed_wal_matches_disk())
      return {RegisteredSourceOpenStatusV1::IoError,i,{}};
  }
  return {RegisteredSourceOpenStatusV1::OpenedAllRegistered,{},
          std::move(opened)};
}

std::optional<OpenedIngressSourcesV1> open_registered_sources(
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  auto result=open_registered_sources_observed(
      registry,std::move(reconciliation_verifier),
      std::move(recovery_admission));
  return std::move(result.sources);
}

PairDirectoryScan reconcile_registered_pair_directory_impl(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const std::filesystem::path* route_directory,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  auto opened=open_registered_sources(registry,std::move(reconciliation_verifier),
                                      std::move(recovery_admission));
  if (!opened) return {};
  std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
      references;
  for (const auto& journal : *opened)
    if (!journal->validated_wal_cut()) return {};
  for (const auto& journal : *opened)
    if (!journal->validates_recovery_admission()) return {};
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto registrations=registry.validated_registrations();
  if (!registrations || registrations->size()!=opened->size()) return {};
  references.reserve(opened->size());
  // The policy callbacks can change either source bytes or membership.
  for (std::size_t i=0;i<opened->size();++i) {
    const auto& journal=*(*opened)[i];
    const auto identity=journal.file_identity();
    if (!identity || !journal.observed_wal_matches_disk() ||
        !same_registration((*registrations)[i],
            {journal.stream(),journal.path(),identity->device,identity->inode}))
      return {};
    references.push_back(journal);
  }
  return route_directory
      ? reconcile_pair_directory(pairs_directory,oms,references,registry,
          *route_directory)
      : reconcile_pair_directory(pairs_directory,oms,references);
}

PairDirectoryScan reconcile_registered_pair_directory(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  return reconcile_registered_pair_directory_impl(pairs_directory,oms,registry,
      nullptr,std::move(reconciliation_verifier),std::move(recovery_admission));
}

PairDirectoryScan reconcile_registered_pair_directory(
    const std::filesystem::path& pairs_directory,
    oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const std::filesystem::path& route_directory,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  return reconcile_registered_pair_directory_impl(pairs_directory,oms,registry,
      &route_directory,std::move(reconciliation_verifier),
      std::move(recovery_admission));
}

} // namespace gtrader::execution_flow
