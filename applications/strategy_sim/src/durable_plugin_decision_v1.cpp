#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kMaxFrame=1024*1024,kOutcomeSize=138;
void put(Bytes& b,std::uint64_t v,int n) {
  for (int s=(n-1)*8;s>=0;s-=8) b.push_back(static_cast<std::uint8_t>(v>>s));
}
std::uint64_t get(const Bytes& b,std::size_t o,int n) {
  std::uint64_t v=0;
  for (int i=0;i<n;++i) v=(v<<8U)|b[o+static_cast<std::size_t>(i)];
  return v;
}
Bytes frame(std::uint16_t type,const Bytes& body) {
  Bytes b{'G','Q','P','1'};
  put(b,12+body.size()+8,4); put(b,1,2); put(b,type,2);
  b.insert(b.end(),body.begin(),body.end());
  put(b,runtime::journal_crc32_v1(b),4);
  put(b,runtime::kJournalCommitMarkerV1,4);
  return b;
}
Bytes binding_bytes(const PluginDecisionBindingV1& x) {
  Bytes b;
  for (auto v:{x.scope.tenant,x.scope.feed,x.scope.partition,x.scope.epoch,
       x.scope.venue,x.scope.instrument,x.qd_device,x.qd_inode}) put(b,v,8);
  b.insert(b.end(),x.qd_header.begin(),x.qd_header.end());
  const auto qd=x.qd_path.string(),policy=x.approval.path.string(),
      approval=x.approval_path.string();
  put(b,qd.size(),4); b.insert(b.end(),qd.begin(),qd.end());
  put(b,approval.size(),4); b.insert(b.end(),approval.begin(),approval.end());
  put(b,x.approval.device,8); put(b,x.approval.inode,8);
  put(b,x.approval.generation,8);
  put(b,policy.size(),4); b.insert(b.end(),policy.begin(),policy.end());
  put(b,x.approval.prefix.size(),4);
  b.insert(b.end(),x.approval.prefix.begin(),x.approval.prefix.end());
  b.insert(b.end(),x.artifact.begin(),x.artifact.end());
  return b;
}
Bytes outcome_bytes(const PluginDecisionOutcomeV1& x) {
  Bytes b;
  put(b,x.qd_index,8); put(b,x.qd_frame_crc,4);
  put(b,x.quote_sequence,8); put(b,x.evaluation_time_ns,8);
  put(b,x.rollout_generation,8); put(b,x.signal?1:0,1);
  put(b,x.intent?1:0,1);
  const auto i=x.intent.value_or(contracts::ExecutionIntentV1{});
  for (auto v:{i.intent_id,i.tenant_id,i.account_id,i.book_id,i.venue_id,
       i.instrument_id,static_cast<std::uint64_t>(i.side),
       static_cast<std::uint64_t>(i.limit_price_ticks),i.open_quantity_lots,
       i.risk_admission_token}) put(b,v,8);
  return b;
}
bool same_intent(const contracts::ExecutionIntentV1& a,
    const contracts::ExecutionIntentV1& b) noexcept {
  return a.intent_id==b.intent_id && a.tenant_id==b.tenant_id &&
      a.account_id==b.account_id && a.book_id==b.book_id &&
      a.venue_id==b.venue_id && a.instrument_id==b.instrument_id &&
      a.side==b.side && a.limit_price_ticks==b.limit_price_ticks &&
      a.open_quantity_lots==b.open_quantity_lots &&
      a.risk_admission_token==b.risk_admission_token;
}
std::optional<PluginDecisionOutcomeV1> decode(const Bytes& f) {
  if (f.size()!=kOutcomeSize || get(f,10,2)!=2) return {};
  PluginDecisionOutcomeV1 x;
  x.qd_index=get(f,12,8); x.qd_frame_crc=get(f,20,4);
  x.quote_sequence=get(f,24,8); x.evaluation_time_ns=get(f,32,8);
  x.rollout_generation=get(f,40,8);
  if (f[48]>1 || f[49]>1) return {};
  x.signal=f[48]!=0;
  contracts::ExecutionIntentV1 i;
  i.intent_id=get(f,50,8); i.tenant_id=get(f,58,8);
  i.account_id=get(f,66,8); i.book_id=get(f,74,8);
  i.venue_id=get(f,82,8); i.instrument_id=get(f,90,8);
  const auto side=get(f,98,8);
  if (side>2) return {};
  i.side=static_cast<contracts::Side>(side);
  i.limit_price_ticks=static_cast<std::int64_t>(get(f,106,8));
  i.open_quantity_lots=get(f,114,8); i.risk_admission_token=get(f,122,8);
  if (f[49]) x.intent=i;
  else if (std::any_of(f.begin()+50,f.begin()+130,
      [](std::uint8_t v){ return v!=0; })) return {};
  return x;
}
bool source_matches(const PluginDecisionBindingV1& x,
    const PluginDecisionRecoveryApprovalV1* current=nullptr) {
  if (!x.qd_path.is_absolute() || !x.approval.path.is_absolute() ||
      !x.approval_path.is_absolute() ||
      (current && current->cut!=x.approval ?
        DurableRolloutApprovalV1::read_historical(x.approval_path,x.scope,
            current->approval_path,current->cut) :
        DurableRolloutApprovalV1::read(x.approval_path))!=x.approval)
    return false;
  const Bytes qd_header(x.qd_header.begin(),x.qd_header.end());
  if (qd_header[0]!='G' || qd_header[1]!='Q' || qd_header[2]!='D' ||
      qd_header[3]!='1' || get(qd_header,4,4)!=276 ||
      get(qd_header,8,2)!=1 || get(qd_header,10,2)!=3 ||
      get(qd_header,272,4)!=runtime::kJournalCommitMarkerV1 ||
      get(qd_header,268,4)!=runtime::journal_crc32_v1(
          std::span<const std::uint8_t>(qd_header.data(),268)) ||
      get(qd_header,12,8)!=x.scope.tenant ||
      get(qd_header,20,8)!=x.scope.feed ||
      get(qd_header,28,8)!=x.scope.partition ||
      get(qd_header,36,8)!=x.scope.epoch ||
      get(qd_header,60,8)!=x.scope.venue ||
      get(qd_header,68,8)!=x.scope.instrument ||
      get(qd_header,172,8)!=x.qd_device ||
      get(qd_header,180,8)!=x.qd_inode) return false;
  const auto& prefix=x.approval.prefix;
  if (prefix.size()<3*116 ||
      get(prefix,prefix.size()-2*116+8,2)!=2 ||
      get(prefix,prefix.size()-2*116+10,2)!=2 ||
      get(prefix,prefix.size()-2*116+12+16,8)!=
          static_cast<std::uint64_t>(RolloutStageV1::OfflinePromoted))
    return false;
  const auto prepare=prefix.size()-2*116;
  for (std::size_t word=0;word<4;++word)
    for (std::size_t byte=0;byte<8;++byte)
      if (prefix[prepare+12+6*8+word*8+byte]!=
          x.artifact[word*8+byte]) return false;
  const int fd=::open(x.qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat a{},b{};
  std::array<std::uint8_t,276> header{};
  const bool ok=::fstat(fd,&a)==0 && ::lstat(x.qd_path.c_str(),&b)==0 &&
      S_ISREG(a.st_mode) && S_ISREG(b.st_mode) && a.st_dev==b.st_dev &&
      a.st_ino==b.st_ino && static_cast<std::uint64_t>(a.st_dev)==x.qd_device &&
      static_cast<std::uint64_t>(a.st_ino)==x.qd_inode &&
      runtime::journal_read_exact_v1(fd,0,header.data(),header.size()) &&
      header==x.qd_header;
  ::close(fd);
  return ok;
}
bool decision_matches(const PluginDecisionBindingV1& binding,
    const PluginDecisionOutcomeV1& outcome) {
  if (!outcome.qd_index || outcome.qd_index>=16*1024*1024/276) return false;
  const int fd=::open(binding.qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat opened{},named{};
  const bool identity=::fstat(fd,&opened)==0 &&
      ::lstat(binding.qd_path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==binding.qd_device &&
      static_cast<std::uint64_t>(opened.st_ino)==binding.qd_inode;
  const auto offset=outcome.qd_index*276;
  Bytes frame_bytes(276);
  const bool ok=identity && opened.st_size>=static_cast<off_t>(offset+276) &&
      runtime::journal_read_exact_v1(fd,offset,frame_bytes.data(),276) &&
      frame_bytes[0]=='G' && frame_bytes[1]=='Q' && frame_bytes[2]=='D' &&
      frame_bytes[3]=='1' && get(frame_bytes,4,4)==276 &&
      get(frame_bytes,8,2)==1 && get(frame_bytes,10,2)==2 &&
      get(frame_bytes,272,4)==runtime::kJournalCommitMarkerV1 &&
      get(frame_bytes,268,4)==runtime::journal_crc32_v1(
          std::span<const std::uint8_t>(frame_bytes.data(),268)) &&
      get(frame_bytes,268,4)==outcome.qd_frame_crc &&
      get(frame_bytes,12,8)==outcome.qd_index &&
      get(frame_bytes,20,8)==binding.scope.tenant &&
      get(frame_bytes,28,8)==binding.scope.feed &&
      get(frame_bytes,36,8)==binding.scope.partition &&
      get(frame_bytes,44,8)==binding.scope.epoch &&
      get(frame_bytes,52,8)==outcome.quote_sequence &&
      get(frame_bytes,60,8)==binding.scope.venue &&
      get(frame_bytes,68,8)==binding.scope.instrument &&
      get(frame_bytes,148,8)==outcome.evaluation_time_ns;
  ::close(fd);
  return ok;
}
bool intent_matches(const PluginDecisionBindingV1& binding,
    const PluginDecisionOutcomeV1& outcome) {
  if (outcome.signal!=outcome.intent.has_value()) return false;
  if (!outcome.intent) return true;
  const Bytes header(binding.qd_header.begin(),binding.qd_header.end());
  const auto base=get(header,100,8);
  if (base>std::numeric_limits<std::uint64_t>::max()-outcome.quote_sequence)
    return false;
  const auto& intent=*outcome.intent;
  return intent.intent_id==base+outcome.quote_sequence &&
      intent.tenant_id==binding.scope.tenant &&
      intent.account_id==get(header,44,8) &&
      intent.book_id==get(header,52,8) &&
      intent.venue_id==binding.scope.venue &&
      intent.instrument_id==binding.scope.instrument &&
      static_cast<std::uint64_t>(intent.side)==get(header,76,8) &&
      static_cast<std::uint64_t>(intent.limit_price_ticks)==get(header,84,8) &&
      intent.open_quantity_lots==get(header,92,8) &&
      intent.risk_admission_token==0;
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0; ::close(fd); return ok;
}
runtime::JournalFrameStatusV1 validate(std::uint16_t version,
    std::uint32_t size) noexcept {
  if (version!=1) return runtime::JournalFrameStatusV1::UnsupportedVersion;
  return size>=20 && size<=kMaxFrame ? runtime::JournalFrameStatusV1::Frame :
      runtime::JournalFrameStatusV1::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kLayout{{'G','Q','P','1'},8,12,
    kMaxFrame,validate};

std::uint64_t hash_bytes(std::uint64_t hash,std::span<const std::uint8_t> bytes) {
  for (const auto byte:bytes) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return hash;
}
std::uint64_t hash_u64(std::uint64_t hash,std::uint64_t value) {
  for (int shift=56;shift>=0;shift-=8) {
    hash^=static_cast<std::uint8_t>(value>>shift);
    hash*=1099511628211ULL;
  }
  return hash;
}
std::uint64_t fingerprint_seed(const std::filesystem::path& path,
                               const PluginDecisionBindingV1& binding) {
  auto hash=14695981039346656037ULL;
  const auto path_bytes=path.string();
  hash=hash_u64(hash,path_bytes.size());
  for (const unsigned char byte:path_bytes) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  const auto binding_blob=binding_bytes(binding);
  return hash_bytes(hash,binding_blob);
}
std::uint64_t finish_fingerprint(std::uint64_t prefix_hash,
    const PluginDecisionOutcomeV1& outcome,
    std::uint64_t device,std::uint64_t inode) {
  const auto body=outcome_bytes(outcome);
  auto hash=hash_bytes(prefix_hash,body);
  hash=hash_u64(hash,device);
  return hash_u64(hash,inode);
}
}

struct TrustedPromotedDecisionReceiptV1::Proof {
  std::filesystem::path path;
  PluginDecisionBindingV1 binding;
  std::uint64_t device{},inode{};
  PluginDecisionOutcomeV1 outcome;
  Bytes prefix;
  int owner_pid{};
  std::shared_ptr<std::atomic<bool>> writer_active;
  std::uint64_t fingerprint{};
};

struct RecoveredPluginDecisionHistoryProofV1::Proof {
  std::filesystem::path path;
  PluginDecisionBindingV1 binding;
  std::optional<PluginDecisionRecoveryApprovalV1> recovery_approval;
  std::uint64_t device{},inode{};
  Bytes prefix;
  int owner_pid{};
  std::shared_ptr<std::atomic<bool>> writer_active;
};

std::size_t RecoveredPluginDecisionHistoryProofV1::prefix_size() const noexcept {
  return proof_ ? proof_->prefix.size() : 0;
}
bool RecoveredPluginDecisionHistoryProofV1::writer_active() const noexcept {
  return proof_ && proof_->owner_pid==::getpid() &&
      proof_->writer_active->load(std::memory_order_acquire);
}

std::optional<PluginDecisionOutcomeV1>
RecoveredPluginDecisionHistoryViewV1::outcome(std::uint64_t qd_index) const {
  const auto found=outcomes_.find(qd_index);
  return found==outcomes_.end() ? std::nullopt :
      std::optional<PluginDecisionOutcomeV1>(found->second);
}
std::optional<std::uint64_t>
RecoveredPluginDecisionHistoryViewV1::fingerprint(
    std::uint64_t qd_index) const {
  const auto found=fingerprints_.find(qd_index);
  return found==fingerprints_.end() ? std::nullopt :
      std::optional<std::uint64_t>(found->second);
}

bool TrustedPromotedDecisionReceiptV1::matches_candidate(
    std::uint64_t index,const contracts::ExecutionIntentV1& intent) const noexcept {
  return proof_ && proof_->owner_pid==::getpid() &&
      proof_->writer_active->load(std::memory_order_acquire) &&
      proof_->outcome.qd_index==index && proof_->outcome.signal &&
      proof_->outcome.intent && same_intent(*proof_->outcome.intent,intent);
}
std::size_t TrustedPromotedDecisionReceiptV1::prefix_size() const noexcept {
  return proof_ ? proof_->prefix.size() : 0;
}
std::uint64_t TrustedPromotedDecisionReceiptV1::fingerprint() const noexcept {
  return proof_ ? proof_->fingerprint : 0;
}

bool DurablePluginDecisionV1::file_matches() const {
  struct stat a{},b{};
  return owner_pid_==::getpid() && descriptor_>=0 &&
      ::fstat(descriptor_,&a)==0 &&
      ::lstat(path_.c_str(),&b)==0 && S_ISREG(a.st_mode) &&
      S_ISREG(b.st_mode) && a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
      static_cast<std::uint64_t>(a.st_dev)==device_ &&
      static_cast<std::uint64_t>(a.st_ino)==inode_ &&
      a.st_size==static_cast<off_t>(bytes_.size()) && b.st_size==a.st_size;
}
bool DurablePluginDecisionV1::bytes_match() const {
  Bytes observed(bytes_.size());
  return file_matches() && runtime::journal_read_exact_v1(descriptor_,0,
      observed.data(),observed.size()) && observed==bytes_ && file_matches();
}
DurablePluginDecisionV1::DurablePluginDecisionV1(std::filesystem::path path,
    PluginDecisionBindingV1 binding,PluginDecisionOpenModeV1 mode,
    std::optional<PluginDecisionRecoveryApprovalV1> recovery_approval)
    :path_(std::move(path)),binding_(std::move(binding)),
     recovery_approval_(std::move(recovery_approval)),owner_pid_(::getpid()) {
  if (!path_.is_absolute() ||
      (mode==PluginDecisionOpenModeV1::CreateNew && recovery_approval_) ||
      !source_matches(binding_,recovery_approval_ ? &*recovery_approval_ : nullptr)) {
    status_=PluginDecisionStatusV1::Corrupt; return;
  }
  const int flags=O_RDWR|O_NOFOLLOW|O_CLOEXEC|
      (mode==PluginDecisionOpenModeV1::CreateNew ? O_CREAT|O_EXCL : 0);
  descriptor_=::open(path_.c_str(),flags,0600);
  if (descriptor_<0) {
    status_=mode==PluginDecisionOpenModeV1::RecoverExisting ?
        PluginDecisionStatusV1::Missing : PluginDecisionStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=PluginDecisionStatusV1::WriterBusy; return;
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || !S_ISREG(info.st_mode)) return;
  device_=static_cast<std::uint64_t>(info.st_dev);
  inode_=static_cast<std::uint64_t>(info.st_ino);
  const auto header=frame(1,binding_bytes(binding_));
  if (mode==PluginDecisionOpenModeV1::CreateNew) {
    if (header.size()>kMaxFrame || !file_matches() ||
        !runtime::journal_write_exact_v1(descriptor_,header.data(),header.size()) ||
        ::fsync(descriptor_)!=0 || !sync_parent(path_)) return;
    bytes_=header; status_=PluginDecisionStatusV1::Ready; return;
  }
  if (info.st_size<static_cast<off_t>(header.size()) ||
      info.st_size>static_cast<off_t>(header.size()+4096*kOutcomeSize)) {
    status_=PluginDecisionStatusV1::Corrupt; return;
  }
  const auto total=static_cast<std::uint64_t>(info.st_size);
  for (std::uint64_t pos=0;pos<total;) {
    const auto found=runtime::read_journal_frame_v1(descriptor_,pos,total,kLayout);
    if (found.status!=runtime::JournalFrameStatusV1::Frame) {
      status_=PluginDecisionStatusV1::Corrupt; return;
    }
    if (pos==0) {
      if (found.bytes!=header) { status_=PluginDecisionStatusV1::Corrupt; return; }
    } else {
      auto x=decode(found.bytes);
      if (!x || !decision_matches(binding_,*x) ||
          !intent_matches(binding_,*x) ||
          x->rollout_generation!=binding_.approval.generation ||
          records_.count(x->qd_index) ||
          (!records_.empty() && x->qd_index<=records_.rbegin()->first)) {
        status_=PluginDecisionStatusV1::Corrupt; return;
      }
      records_.emplace(x->qd_index,*x);
    }
    pos+=found.bytes.size();
    bytes_.insert(bytes_.end(),found.bytes.begin(),found.bytes.end());
  }
  status_=(bytes_match() && source_matches(binding_,
      recovery_approval_ ? &*recovery_approval_ : nullptr)) ?
      PluginDecisionStatusV1::Ready :
      PluginDecisionStatusV1::Corrupt;
  if (status_==PluginDecisionStatusV1::Ready)
    recovered_bytes_=bytes_.size();
}
std::optional<PluginDecisionBindingV1>
DurablePluginDecisionV1::recover_historical_binding(
    const std::filesystem::path& path,const RolloutScopeV1& scope,
    const std::filesystem::path& qd_path,
    const PluginDecisionRecoveryApprovalV1& current) {
  if (!path.is_absolute() || !qd_path.is_absolute() ||
      !DurableRolloutApprovalV1::read(current.approval_path) ||
      DurableRolloutApprovalV1::read(current.approval_path)!=current.cut)
    return {};
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat opened{},named{};
  const auto identity=[&] {
    return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
        S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
        opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
  };
  if (!identity()) { ::close(fd); return {}; }
  const auto found=runtime::read_journal_frame_v1(
      fd,0,static_cast<std::uint64_t>(opened.st_size),kLayout);
  if (found.status!=runtime::JournalFrameStatusV1::Frame ||
      found.bytes.size()<12+8+8*8+276+4*4+8*3+32) {
    ::close(fd); return {};
  }
  const auto& bytes=found.bytes;
  std::size_t at=12;
  const auto end=bytes.size()-8;
  const auto word=[&](int size,std::uint64_t& out) {
    if (size<0 || static_cast<std::size_t>(size)>end-at) return false;
    out=get(bytes,at,size); at+=static_cast<std::size_t>(size); return true;
  };
  const auto path_field=[&](std::filesystem::path& out) {
    std::uint64_t size{};
    if (!word(4,size) || !size || size>4096 || size>end-at) return false;
    const std::string raw(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+size));
    at+=static_cast<std::size_t>(size);
    if (raw.find('\0')!=std::string::npos) return false;
    out=raw; return out.is_absolute();
  };
  PluginDecisionBindingV1 binding{};
  std::uint64_t values[8]{};
  bool okay=true;
  for (auto& value:values) okay=okay && word(8,value);
  if (okay && end-at>=binding.qd_header.size()) {
    std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        binding.qd_header.size(),binding.qd_header.begin());
    at+=binding.qd_header.size();
  } else okay=false;
  binding.scope={values[0],values[1],values[2],values[3],values[4],values[5]};
  binding.qd_device=values[6]; binding.qd_inode=values[7];
  okay=okay && path_field(binding.qd_path) &&
      path_field(binding.approval_path) &&
      word(8,binding.approval.device) && word(8,binding.approval.inode) &&
      word(8,binding.approval.generation) &&
      path_field(binding.approval.path);
  std::uint64_t prefix_size{};
  okay=okay && word(4,prefix_size) && prefix_size &&
      prefix_size<=end-at && end-at-prefix_size==binding.artifact.size();
  if (okay) {
    binding.approval.prefix.assign(
        bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+prefix_size));
    at+=static_cast<std::size_t>(prefix_size);
    std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        binding.artifact.size(),binding.artifact.begin());
    at+=binding.artifact.size();
  }
  okay=okay && at==end && binding.scope==scope &&
      binding.qd_path==qd_path && identity() &&
      source_matches(binding,&current) &&
      frame(1,binding_bytes(binding))==bytes;
  ::close(fd);
  return okay ? std::optional(binding) : std::nullopt;
}
DurablePluginDecisionV1::~DurablePluginDecisionV1() {
  writer_active_->store(false,std::memory_order_release);
  if (descriptor_>=0) ::close(descriptor_);
}
PluginDecisionAppendV1 DurablePluginDecisionV1::append(
    const PluginDecisionOutcomeV1& x) {
  if (status_!=PluginDecisionStatusV1::Ready)
    return PluginDecisionAppendV1::Unavailable;
  if (recovery_approval_ && recovery_approval_->cut!=binding_.approval)
    return PluginDecisionAppendV1::Unavailable;
  if (!source_matches(binding_) || !bytes_match()) {
    status_=PluginDecisionStatusV1::Corrupt;
    writer_active_->store(false,std::memory_order_release);
    return PluginDecisionAppendV1::Unavailable;
  }
  if (!decision_matches(binding_,x) ||
      !intent_matches(binding_,x) ||
      x.rollout_generation!=binding_.approval.generation)
    return PluginDecisionAppendV1::Unavailable;
  const auto body=outcome_bytes(x);
  const auto existing=records_.find(x.qd_index);
  if (existing!=records_.end()) return outcome_bytes(existing->second)==body ?
      PluginDecisionAppendV1::Replay : PluginDecisionAppendV1::Conflict;
  if (!records_.empty() && x.qd_index<=records_.rbegin()->first)
    return PluginDecisionAppendV1::Conflict;
  if (records_.size()>=4096) return PluginDecisionAppendV1::Unavailable;
  const auto encoded=frame(2,body);
  if (::lseek(descriptor_,0,SEEK_END)!=static_cast<off_t>(bytes_.size()) ||
      !runtime::journal_write_exact_v1(descriptor_,encoded.data(),encoded.size()) ||
      ::fsync(descriptor_)!=0 || !sync_parent(path_)) {
    status_=PluginDecisionStatusV1::IoError;
    writer_active_->store(false,std::memory_order_release);
    return PluginDecisionAppendV1::Unavailable;
  }
  bytes_.insert(bytes_.end(),encoded.begin(),encoded.end());
  if (!bytes_match() || !source_matches(binding_) ||
      !decision_matches(binding_,x)) {
    status_=PluginDecisionStatusV1::Corrupt;
    writer_active_->store(false,std::memory_order_release);
    return PluginDecisionAppendV1::Unavailable;
  }
  records_.emplace(x.qd_index,x);
  live_indices_.insert(x.qd_index);
  return PluginDecisionAppendV1::Applied;
}
std::optional<PluginDecisionOutcomeV1> DurablePluginDecisionV1::record(
    std::uint64_t index) const {
  if (status_!=PluginDecisionStatusV1::Ready || !bytes_match() ||
      !source_matches(binding_,
          recovery_approval_ ? &*recovery_approval_ : nullptr)) return {};
  const auto it=records_.find(index);
  if (it!=records_.end() && !decision_matches(binding_,it->second)) return {};
  return it==records_.end() ? std::nullopt :
      std::optional<PluginDecisionOutcomeV1>(it->second);
}
std::optional<TrustedPromotedDecisionReceiptV1>
DurablePluginDecisionV1::mint_candidate_receipt(
    std::uint64_t index,std::size_t max_prefix_bytes) const {
  const auto it=records_.find(index);
  if (status_!=PluginDecisionStatusV1::Ready || !max_prefix_bytes ||
      it==records_.end() || !live_indices_.count(index) ||
      !it->second.signal || !it->second.intent || !bytes_match() ||
      !source_matches(binding_) || !decision_matches(binding_,it->second) ||
      !writer_active_->load(std::memory_order_acquire)) return {};
  const auto header_size=bytes_.size()-records_.size()*kOutcomeSize;
  const auto ordinal=static_cast<std::size_t>(
      std::distance(records_.begin(),it))+1;
  const auto length=header_size+ordinal*kOutcomeSize;
  if (length>max_prefix_bytes || length>bytes_.size()) return {};
  auto proof=std::make_shared<TrustedPromotedDecisionReceiptV1::Proof>();
  proof->path=path_; proof->binding=binding_;
  proof->device=device_; proof->inode=inode_;
  proof->outcome=it->second; proof->owner_pid=owner_pid_;
  proof->writer_active=writer_active_;
  proof->prefix.assign(bytes_.begin(),bytes_.begin()+
      static_cast<std::ptrdiff_t>(length));
  const auto hash=finish_fingerprint(
      hash_bytes(fingerprint_seed(proof->path,binding_),proof->prefix),
      it->second,device_,inode_);
  if (!hash) return {};
  proof->fingerprint=hash;
  return TrustedPromotedDecisionReceiptV1(std::move(proof));
}
std::optional<PluginDecisionOutcomeV1>
DurablePluginDecisionV1::read_candidate_prefix(
    const std::filesystem::path& path,const PluginDecisionBindingV1& binding,
    const TrustedPromotedDecisionReceiptV1& trusted) {
  const auto& proof=trusted.proof_;
  if (!proof || proof->owner_pid!=::getpid() ||
      !proof->writer_active->load(std::memory_order_acquire) ||
      proof->path!=path || !(proof->binding==binding) ||
      proof->prefix.empty() || proof->prefix.size()>2*1024*1024 ||
      !source_matches(binding) ||
      !decision_matches(binding,proof->outcome) ||
      !intent_matches(binding,proof->outcome)) return {};
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat opened{},named{};
  const bool identity=::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==proof->device &&
      static_cast<std::uint64_t>(opened.st_ino)==proof->inode &&
      opened.st_size>=static_cast<off_t>(proof->prefix.size());
  Bytes observed(proof->prefix.size());
  bool valid=identity && runtime::journal_read_exact_v1(fd,0,
      observed.data(),observed.size()) && observed==proof->prefix;
  std::optional<PluginDecisionOutcomeV1> last;
  if (valid) {
    std::uint64_t pos=0,index=0;
    while (pos<observed.size()) {
      const auto found=runtime::read_journal_frame_v1(fd,pos,
          observed.size(),kLayout);
      if (found.status!=runtime::JournalFrameStatusV1::Frame) {
        valid=false; break;
      }
      if (pos==0) {
        if (found.bytes!=frame(1,binding_bytes(binding))) valid=false;
      } else {
        auto decoded=decode(found.bytes);
        if (!decoded || decoded->qd_index<=index ||
            decoded->rollout_generation!=binding.approval.generation ||
            !decision_matches(binding,*decoded) ||
            !intent_matches(binding,*decoded)) valid=false;
        else { index=decoded->qd_index; last=std::move(*decoded); }
      }
      if (!valid) break;
      pos+=found.bytes.size();
    }
    valid=valid && last && pos==observed.size() &&
        last->qd_index==proof->outcome.qd_index &&
        outcome_bytes(*last)==outcome_bytes(proof->outcome);
  }
  Bytes rechecked(observed.size());
  valid=valid && runtime::journal_read_exact_v1(fd,0,
      rechecked.data(),rechecked.size()) && rechecked==observed &&
      ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==proof->device &&
      static_cast<std::uint64_t>(opened.st_ino)==proof->inode &&
      source_matches(binding) && decision_matches(binding,proof->outcome);
  ::close(fd);
  return valid ? last : std::nullopt;
}

std::optional<RecoveredPluginDecisionHistoryProofV1>
DurablePluginDecisionV1::recovered_history_proof(
    std::size_t max_prefix_bytes) const {
  if (status_!=PluginDecisionStatusV1::Ready || !recovered_bytes_ ||
      recovered_bytes_>max_prefix_bytes ||
      recovered_bytes_>bytes_.size() || !bytes_match() ||
      !source_matches(binding_,
          recovery_approval_ ? &*recovery_approval_ : nullptr) ||
      !writer_active_->load(std::memory_order_acquire)) return {};
  auto proof=std::make_shared<RecoveredPluginDecisionHistoryProofV1::Proof>();
  proof->path=path_; proof->binding=binding_;
  proof->recovery_approval=recovery_approval_;
  proof->device=device_; proof->inode=inode_;
  proof->prefix.assign(bytes_.begin(),bytes_.begin()+
      static_cast<std::ptrdiff_t>(recovered_bytes_));
  proof->owner_pid=owner_pid_;
  proof->writer_active=writer_active_;
  return RecoveredPluginDecisionHistoryProofV1(std::move(proof));
}

std::optional<RecoveredPluginDecisionHistoryViewV1>
DurablePluginDecisionV1::read_recovered_history_prefix(
    const std::filesystem::path& path,const PluginDecisionBindingV1& binding,
    const RecoveredPluginDecisionHistoryProofV1& trusted) {
  const auto& proof=trusted.proof_;
  if (!proof || proof->owner_pid!=::getpid() ||
      !proof->writer_active->load(std::memory_order_acquire) ||
      proof->path!=path || !(proof->binding==binding) ||
      proof->prefix.empty() ||
      proof->prefix.size()>kMaxFrame+4096*kOutcomeSize ||
      !source_matches(binding,proof->recovery_approval ?
          &*proof->recovery_approval : nullptr)) return {};
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat opened{},named{};
  const auto identity=[&] {
    return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
        S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
        opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
        static_cast<std::uint64_t>(opened.st_dev)==proof->device &&
        static_cast<std::uint64_t>(opened.st_ino)==proof->inode &&
        opened.st_size>=static_cast<off_t>(proof->prefix.size());
  };
  Bytes observed(proof->prefix.size());
  bool valid=identity() && runtime::journal_read_exact_v1(fd,0,
      observed.data(),observed.size()) && observed==proof->prefix;
  std::map<std::uint64_t,PluginDecisionOutcomeV1> outcomes;
  std::map<std::uint64_t,std::uint64_t> fingerprints;
  if (valid) {
    std::uint64_t pos=0,index=0;
    auto prefix_hash=fingerprint_seed(path,binding);
    while (pos<observed.size()) {
      const auto found=runtime::read_journal_frame_v1(fd,pos,
          observed.size(),kLayout);
      if (found.status!=runtime::JournalFrameStatusV1::Frame ||
          found.bytes.size()>observed.size()-pos ||
          !std::equal(found.bytes.begin(),found.bytes.end(),
              observed.begin()+static_cast<std::ptrdiff_t>(pos))) {
        valid=false; break;
      }
      prefix_hash=hash_bytes(prefix_hash,found.bytes);
      if (pos==0) {
        if (found.bytes!=frame(1,binding_bytes(binding))) valid=false;
      } else {
        auto decoded=decode(found.bytes);
        if (!decoded || decoded->qd_index<=index ||
            decoded->rollout_generation!=binding.approval.generation ||
            !decision_matches(binding,*decoded) ||
            !intent_matches(binding,*decoded)) valid=false;
        else {
          index=decoded->qd_index;
          const auto fingerprint=finish_fingerprint(prefix_hash,*decoded,
              proof->device,proof->inode);
          if (!fingerprint) { valid=false; break; }
          fingerprints.emplace(index,fingerprint);
          outcomes.emplace(index,std::move(*decoded));
        }
      }
      if (!valid) break;
      pos+=found.bytes.size();
    }
    valid=valid && pos==observed.size();
  }
  Bytes rechecked(observed.size());
  valid=valid && runtime::journal_read_exact_v1(fd,0,
      rechecked.data(),rechecked.size()) && rechecked==observed && identity() &&
      source_matches(binding,proof->recovery_approval ?
          &*proof->recovery_approval : nullptr) &&
      proof->writer_active->load(std::memory_order_acquire);
  ::close(fd);
  return valid ? std::optional<RecoveredPluginDecisionHistoryViewV1>(
      RecoveredPluginDecisionHistoryViewV1(binding,path,proof->device,
          proof->inode,std::move(outcomes),std::move(fingerprints))) : std::nullopt;
}
} // namespace gtrader::strategy_sim
