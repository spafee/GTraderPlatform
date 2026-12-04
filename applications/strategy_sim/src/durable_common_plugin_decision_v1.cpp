#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kMaxHeader=8192,kOutcomeSize=129,kMaxRecords=4096;
constexpr runtime::PluginCapabilityV1 kQuoteCapability{
    0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
std::uint64_t hash_bytes(std::uint64_t seed,std::span<const std::uint8_t> data) {
  for (auto byte:data) {
    seed^=byte;
    seed*=1099511628211ULL;
  }
  return seed;
}
std::uint64_t hash_word(std::uint64_t seed,std::uint64_t word) {
  for (int shift=56;shift>=0;shift-=8) {
    seed^=static_cast<std::uint8_t>(word>>shift);
    seed*=1099511628211ULL;
  }
  return seed;
}
std::uint64_t proof_fingerprint(const std::filesystem::path& path,
    std::span<const std::uint8_t> prefix,std::uint64_t device,
    std::uint64_t inode) {
  auto seed=14695981039346656037ULL;
  const auto name=path.string();
  seed=hash_word(seed,name.size());
  seed=hash_bytes(seed,std::span(
      reinterpret_cast<const std::uint8_t*>(name.data()),name.size()));
  seed=hash_bytes(seed,prefix);
  seed=hash_word(seed,device);
  return hash_word(seed,inode);
}
std::uint64_t get(std::span<const std::uint8_t> bytes,std::size_t at,int width) {
  std::uint64_t result=0;
  for (int i=0;i<width;++i) result=(result<<8U)|bytes[at+static_cast<std::size_t>(i)];
  return result;
}
bool qd_frame_matches(const CommonPluginDecisionHeaderV1& header,
                      const CommonPluginDecisionOutcomeV1& outcome) {
  if (!outcome.qd_index || outcome.qd_index>16*1024*1024/276)
    return false;
  const int fd=::open(header.qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat opened{},named{};
  const auto offset=outcome.qd_index*276;
  Bytes bytes(276);
  const bool valid=::fstat(fd,&opened)==0 &&
      ::lstat(header.qd_path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==header.qd_device &&
      static_cast<std::uint64_t>(opened.st_ino)==header.qd_inode &&
      opened.st_size>=static_cast<off_t>(offset+276) &&
      runtime::journal_read_exact_v1(fd,offset,bytes.data(),bytes.size()) &&
      std::equal(bytes.begin(),bytes.begin()+4,"GQD1") &&
      get(bytes,4,4)==276 && get(bytes,8,2)==1 && get(bytes,10,2)==2 &&
      get(bytes,12,8)==outcome.qd_index &&
      get(bytes,20,8)==get(header.qd_header,12,8) &&
      get(bytes,28,8)==get(header.qd_header,20,8) &&
      get(bytes,36,8)==get(header.qd_header,28,8) &&
      get(bytes,44,8)==get(header.qd_header,36,8) &&
      get(bytes,52,8)==outcome.quote_sequence &&
      get(bytes,60,8)==get(header.qd_header,60,8) &&
      get(bytes,68,8)==get(header.qd_header,68,8) &&
      get(bytes,148,8)==outcome.evaluation_time_ns &&
      get(bytes,268,4)==outcome.qd_frame_crc &&
      get(bytes,268,4)==runtime::journal_crc32_v1(
          std::span<const std::uint8_t>(bytes.data(),268)) &&
      get(bytes,272,4)==runtime::kJournalCommitMarkerV1;
  ::close(fd);
  return valid;
}
bool intent_matches(const CommonPluginDecisionHeaderV1& header,
                    const CommonPluginDecisionOutcomeV1& outcome) {
  if (outcome.signal!=outcome.intent.has_value()) return false;
  if (!outcome.signal) return true;
  const auto& i=*outcome.intent;
  const auto& h=header.qd_header;
  const auto base=get(h,100,8);
  return base<=UINT64_MAX-outcome.quote_sequence &&
      i.intent_id==base+outcome.quote_sequence &&
      i.tenant_id==get(h,12,8) && i.account_id==get(h,44,8) &&
      i.book_id==get(h,52,8) && i.venue_id==get(h,60,8) &&
      i.instrument_id==get(h,68,8) &&
      static_cast<std::uint64_t>(i.side)==get(h,76,8) &&
      static_cast<std::uint64_t>(i.limit_price_ticks)==get(h,84,8) &&
      i.open_quantity_lots==get(h,92,8) && i.risk_admission_token==0;
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool valid=::fsync(fd)==0;
  ::close(fd);
  return valid;
}
runtime::JournalFrameStatusV1 validate(std::uint16_t version,
                                      std::uint32_t size) noexcept {
  if (version!=1) return runtime::JournalFrameStatusV1::UnsupportedVersion;
  return size>=20 && size<=kMaxHeader ?
      runtime::JournalFrameStatusV1::Frame :
      runtime::JournalFrameStatusV1::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kLayout{{'G','Q','P','2'},8,12,
    kMaxHeader,validate};
}

struct TrustedCommonPluginDecisionReceiptV1::Proof {
  std::filesystem::path path;
  CommonPluginDecisionHeaderV1 header;
  CommonPluginDecisionOutcomeV1 outcome;
  std::uint64_t device{},inode{},fingerprint{};
  Bytes prefix;
  int owner_pid{};
  std::shared_ptr<std::atomic<bool>> writer_active;
};
struct RecoveredCommonPluginDecisionHistoryProofV1::Proof {
  std::filesystem::path path;
  CommonPluginDecisionHeaderV1 header;
  std::uint64_t device{},inode{};
  Bytes prefix;
  int owner_pid{};
  std::shared_ptr<std::atomic<bool>> writer_active;
};

std::size_t RecoveredCommonPluginDecisionHistoryProofV1::prefix_size() const noexcept {
  return proof_ ? proof_->prefix.size() : 0;
}
bool RecoveredCommonPluginDecisionHistoryProofV1::writer_active() const noexcept {
  return proof_ && proof_->owner_pid==::getpid() &&
      proof_->writer_active->load(std::memory_order_acquire);
}
std::optional<CommonPluginDecisionOutcomeV1>
RecoveredCommonPluginDecisionHistoryViewV1::outcome(
    std::uint64_t qd_index) const {
  const auto found=outcomes_.find(qd_index);
  return found==outcomes_.end() ? std::nullopt :
      std::optional(found->second);
}
std::optional<std::uint64_t>
RecoveredCommonPluginDecisionHistoryViewV1::fingerprint(
    std::uint64_t qd_index) const {
  const auto found=fingerprints_.find(qd_index);
  return found==fingerprints_.end() ? std::nullopt :
      std::optional(found->second);
}

std::size_t TrustedCommonPluginDecisionReceiptV1::prefix_size() const noexcept {
  return proof_ ? proof_->prefix.size() : 0;
}
std::uint64_t TrustedCommonPluginDecisionReceiptV1::fingerprint() const noexcept {
  return proof_ ? proof_->fingerprint : 0;
}
bool TrustedCommonPluginDecisionReceiptV1::matches_candidate(
    std::uint64_t qd_index,
    const contracts::ExecutionIntentV1& intent) const noexcept {
  if (!proof_ || proof_->owner_pid!=::getpid() ||
      !proof_->writer_active->load(std::memory_order_acquire) ||
      proof_->outcome.qd_index!=qd_index || !proof_->outcome.signal ||
      !proof_->outcome.intent) return false;
  const auto& observed=*proof_->outcome.intent;
  return observed.intent_id==intent.intent_id &&
      observed.tenant_id==intent.tenant_id &&
      observed.account_id==intent.account_id &&
      observed.book_id==intent.book_id &&
      observed.venue_id==intent.venue_id &&
      observed.instrument_id==intent.instrument_id &&
      observed.side==intent.side &&
      observed.limit_price_ticks==intent.limit_price_ticks &&
      observed.open_quantity_lots==intent.open_quantity_lots &&
      observed.risk_admission_token==intent.risk_admission_token;
}

bool DurableCommonPluginDecisionV1::sources_match() const {
  std::array<std::uint8_t,32> scope{},configuration{};
  const auto current=runtime::DurablePluginApprovalV1::recover(
      approval_paths_,header_.scope_digest,kQuoteCapability);
  if (!path_.is_absolute() || !reference_path_.is_absolute() ||
      !header_.qd_path.is_absolute() ||
      !common_quote_plugin_digests_v1(config_,scope,configuration) ||
      scope!=header_.scope_digest ||
      configuration!=header_.configuration_digest ||
      header_.selected.manifest.capability!=kQuoteCapability ||
      header_.selected.manifest.stage!=
          runtime::PluginRolloutStageV1::PromotionCandidate ||
      header_.selected.manifest.input_schema_version!=1 ||
      header_.selected.manifest.output_schema_version!=1 ||
      header_.selected.manifest.output_bytes!=1 ||
      !current || *current!=header_.selected)
    return false;
  const int fd=::open(header_.qd_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat opened{},named{};
  std::array<std::uint8_t,276> bytes{};
  const bool valid=::fstat(fd,&opened)==0 &&
      ::lstat(header_.qd_path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==header_.qd_device &&
      static_cast<std::uint64_t>(opened.st_ino)==header_.qd_inode &&
      runtime::journal_read_exact_v1(fd,0,bytes.data(),bytes.size()) &&
      bytes==header_.qd_header &&
      std::equal(bytes.begin(),bytes.begin()+4,"GQD1") &&
      get(bytes,4,4)==276 && get(bytes,8,2)==1 &&
      (get(bytes,10,2)==1 || get(bytes,10,2)==3) &&
      get(bytes,12,8)==config_.source.tenant &&
      get(bytes,20,8)==config_.source.feed &&
      get(bytes,28,8)==config_.source.partition &&
      get(bytes,36,8)==config_.source.epoch &&
      get(bytes,44,8)==config_.account &&
      get(bytes,52,8)==config_.book &&
      get(bytes,60,8)==config_.venue &&
      get(bytes,68,8)==config_.instrument &&
      get(bytes,76,8)==static_cast<std::uint64_t>(config_.side) &&
      get(bytes,84,8)==static_cast<std::uint64_t>(config_.threshold_ticks) &&
      get(bytes,92,8)==config_.lots &&
      get(bytes,100,8)==config_.intent_id_base &&
      get(bytes,108,8)==config_.max_sequence &&
      get(bytes,116,8)==config_.max_age_ns &&
      get(bytes,172,8)==header_.qd_device &&
      get(bytes,180,8)==header_.qd_inode &&
      get(bytes,268,4)==runtime::journal_crc32_v1(
          std::span<const std::uint8_t>(bytes.data(),268)) &&
      get(bytes,272,4)==runtime::kJournalCommitMarkerV1;
  ::close(fd);
  return valid;
}

bool DurableCommonPluginDecisionV1::bytes_match() const {
  struct stat opened{},named{};
  Bytes observed(bytes_.size());
  return owner_pid_==::getpid() && descriptor_>=0 &&
      ::fstat(descriptor_,&opened)==0 && ::lstat(path_.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      static_cast<std::uint64_t>(opened.st_dev)==device_ &&
      static_cast<std::uint64_t>(opened.st_ino)==inode_ &&
      opened.st_size==static_cast<off_t>(bytes_.size()) &&
      runtime::journal_read_exact_v1(descriptor_,0,observed.data(),
          observed.size()) && observed==bytes_;
}

DurableCommonPluginDecisionV1::DurableCommonPluginDecisionV1(
    std::filesystem::path path,CommonPluginDecisionHeaderV1 header,
    StrategyIntentConfigV1 config,std::filesystem::path reference_path,
    std::vector<std::filesystem::path> approval_paths,
    CommonPluginDecisionOpenModeV1 mode,
    std::function<int(int)> sync,
    std::function<bool(const std::filesystem::path&)> parent_sync,
    std::function<bool(int,const std::uint8_t*,std::size_t)> write)
    :path_(std::move(path)),reference_path_(std::move(reference_path)),
     header_(std::move(header)),config_(config),
     approval_paths_(std::move(approval_paths)),owner_pid_(::getpid()),
     uses_native_io_(!sync && !parent_sync && !write),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)),
     parent_sync_(parent_sync ? std::move(parent_sync) :
         std::function<bool(const std::filesystem::path&)>(sync_parent)),
     write_(write ? std::move(write) :
         std::function<bool(int,const std::uint8_t*,std::size_t)>(
             runtime::journal_write_exact_v1)) {
  const auto encoded=encode_common_plugin_header_v1(header_);
  if (encoded.empty() || encoded.size()>kMaxHeader || !sources_match()) {
    status_=CommonPluginDecisionStatusV1::Corrupt; return;
  }
  const int flags=O_RDWR|O_NOFOLLOW|O_CLOEXEC|
      (mode==CommonPluginDecisionOpenModeV1::CreateNew ? O_CREAT|O_EXCL : 0);
  descriptor_=::open(path_.c_str(),flags,0600);
  if (descriptor_<0) {
    status_=mode==CommonPluginDecisionOpenModeV1::RecoverExisting ?
        CommonPluginDecisionStatusV1::Missing :
        CommonPluginDecisionStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=CommonPluginDecisionStatusV1::WriterBusy; return;
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || !S_ISREG(info.st_mode)) return;
  device_=static_cast<std::uint64_t>(info.st_dev);
  inode_=static_cast<std::uint64_t>(info.st_ino);
  if (mode==CommonPluginDecisionOpenModeV1::CreateNew) {
    if (!write_(descriptor_,encoded.data(),encoded.size()) ||
        sync_(descriptor_)!=0 || !parent_sync_(path_)) return;
    bytes_=encoded;
    status_=bytes_match() ? CommonPluginDecisionStatusV1::Ready :
        CommonPluginDecisionStatusV1::Corrupt;
    return;
  }
  if (info.st_size<static_cast<off_t>(encoded.size()) ||
      info.st_size>static_cast<off_t>(encoded.size()+
          kMaxRecords*kOutcomeSize)) {
    status_=CommonPluginDecisionStatusV1::Corrupt; return;
  }
  const auto total=static_cast<std::uint64_t>(info.st_size);
  for (std::uint64_t at=0;at<total;) {
    const auto found=runtime::read_journal_frame_v1(
        descriptor_,at,total,kLayout);
    if (found.status!=runtime::JournalFrameStatusV1::Frame) {
      status_=CommonPluginDecisionStatusV1::Corrupt; return;
    }
    if (at==0) {
      if (found.bytes!=encoded) {
        status_=CommonPluginDecisionStatusV1::Corrupt; return;
      }
    } else {
      const auto outcome=decode_common_plugin_outcome_v1(found.bytes);
      if (!outcome || !qd_frame_matches(header_,*outcome) ||
          !intent_matches(header_,*outcome) ||
          !runtime::plugin_rollout_selects_v1(header_.selected.manifest,
              outcome->quote_sequence) ||
          (!records_.empty() &&
           (outcome->qd_index<=records_.rbegin()->first ||
            outcome->quote_sequence<=records_.rbegin()->second.quote_sequence))) {
        status_=CommonPluginDecisionStatusV1::Corrupt; return;
      }
      records_.emplace(outcome->qd_index,*outcome);
    }
    at+=found.bytes.size();
    bytes_.insert(bytes_.end(),found.bytes.begin(),found.bytes.end());
  }
  status_=bytes_match() && sources_match() ?
      CommonPluginDecisionStatusV1::Ready :
      CommonPluginDecisionStatusV1::Corrupt;
  if (status_==CommonPluginDecisionStatusV1::Ready)
    recovered_bytes_=bytes_.size();
}

DurableCommonPluginDecisionV1::~DurableCommonPluginDecisionV1() {
  writer_active_->store(false,std::memory_order_release);
  if (descriptor_>=0) ::close(descriptor_);
}

CommonPluginDecisionAppendV1 DurableCommonPluginDecisionV1::append(
    const TrustedDurableQuoteRecordReceiptV1& raw,
    const CommonQuoteSignalEvidenceV1& evidence) {
  if (status_!=CommonPluginDecisionStatusV1::Ready ||
      !bytes_match() || !sources_match()) {
    status_=CommonPluginDecisionStatusV1::Corrupt;
    writer_active_->store(false,std::memory_order_release);
    return CommonPluginDecisionAppendV1::Unavailable;
  }
  const auto decision=DurableQuoteDecisionV1::read_quote_record_prefix(
      header_.qd_path,config_,reference_path_,raw);
  if (!decision || decision->device!=header_.qd_device ||
      decision->inode!=header_.qd_inode ||
      evidence.evaluation.approval!=header_.selected ||
      evidence.evaluation.source_sequence!=decision->record.quote.sequence ||
      evidence.evaluation.payload.size()!=1 ||
      evidence.evaluation.payload[0]>1 ||
      evidence.signal!=(evidence.evaluation.payload[0]!=0) ||
      !runtime::plugin_rollout_selects_v1(header_.selected.manifest,
          decision->record.quote.sequence))
    return CommonPluginDecisionAppendV1::Unavailable;
  const auto derived=derive_promoted_quote_decision_v1(config_,
      decision->record.quote,decision->record.decision,evidence.signal);
  if (derived.status!=QuoteDecisionStatusV1::Candidate &&
      derived.status!=QuoteDecisionStatusV1::NoSignal)
    return CommonPluginDecisionAppendV1::Unavailable;
  CommonPluginDecisionOutcomeV1 outcome{
      decision->record_index,decision->frame_crc,
      decision->record.quote.sequence,decision->record.evaluation_time_ns,
      evidence.signal,derived.intent};
  const auto encoded=encode_common_plugin_outcome_v1(outcome);
  if (encoded.size()!=kOutcomeSize || !qd_frame_matches(header_,outcome) ||
      !intent_matches(header_,outcome))
    return CommonPluginDecisionAppendV1::Unavailable;
  const auto existing=records_.find(outcome.qd_index);
  if (existing!=records_.end())
    return encode_common_plugin_outcome_v1(existing->second)==encoded ?
        CommonPluginDecisionAppendV1::Replay :
        CommonPluginDecisionAppendV1::Conflict;
  if (records_.size()>=kMaxRecords ||
      (!records_.empty() &&
       (outcome.qd_index<=records_.rbegin()->first ||
        outcome.quote_sequence<=records_.rbegin()->second.quote_sequence)))
    return CommonPluginDecisionAppendV1::Conflict;
  if (::lseek(descriptor_,0,SEEK_END)!=static_cast<off_t>(bytes_.size()) ||
      !write_(descriptor_,encoded.data(),encoded.size()) ||
      sync_(descriptor_)!=0 || !parent_sync_(path_)) {
    status_=CommonPluginDecisionStatusV1::IoError;
    writer_active_->store(false,std::memory_order_release);
    return CommonPluginDecisionAppendV1::Unavailable;
  }
  bytes_.insert(bytes_.end(),encoded.begin(),encoded.end());
  if (!bytes_match() || !sources_match() ||
      !DurableQuoteDecisionV1::read_quote_record_prefix(
          header_.qd_path,config_,reference_path_,raw)) {
    status_=CommonPluginDecisionStatusV1::Corrupt;
    writer_active_->store(false,std::memory_order_release);
    return CommonPluginDecisionAppendV1::Unavailable;
  }
  records_.emplace(outcome.qd_index,outcome);
  live_indices_.insert(outcome.qd_index);
  return CommonPluginDecisionAppendV1::Applied;
}

std::optional<CommonPluginDecisionOutcomeV1>
DurableCommonPluginDecisionV1::record(std::uint64_t qd_index) const {
  if (status_!=CommonPluginDecisionStatusV1::Ready ||
      !bytes_match() || !sources_match()) return {};
  const auto it=records_.find(qd_index);
  if (it==records_.end() || !qd_frame_matches(header_,it->second)) return {};
  return it->second;
}

std::optional<TrustedCommonPluginDecisionReceiptV1>
DurableCommonPluginDecisionV1::mint_candidate_receipt(
    std::uint64_t qd_index,std::size_t max_prefix_bytes) const {
  const auto it=records_.find(qd_index);
  if (!uses_native_io_ ||
      status_!=CommonPluginDecisionStatusV1::Ready ||
      it==records_.end() || !live_indices_.count(qd_index) ||
      !it->second.signal || !it->second.intent ||
      !writer_active_->load(std::memory_order_acquire) ||
      !bytes_match() || !sources_match() ||
      !qd_frame_matches(header_,it->second)) return {};
  const auto header_size=encode_common_plugin_header_v1(header_).size();
  const auto ordinal=static_cast<std::size_t>(
      std::distance(records_.begin(),it))+1;
  const auto length=header_size+ordinal*kOutcomeSize;
  if (!header_size || length>max_prefix_bytes || length>bytes_.size())
    return {};
  auto proof=std::make_shared<TrustedCommonPluginDecisionReceiptV1::Proof>();
  proof->path=path_;
  proof->header=header_;
  proof->outcome=it->second;
  proof->device=device_;
  proof->inode=inode_;
  proof->prefix.assign(bytes_.begin(),bytes_.begin()+
      static_cast<std::ptrdiff_t>(length));
  proof->owner_pid=owner_pid_;
  proof->writer_active=writer_active_;
  proof->fingerprint=proof_fingerprint(path_,proof->prefix,device_,inode_);
  if (!proof->fingerprint) return {};
  return TrustedCommonPluginDecisionReceiptV1(std::move(proof));
}

std::optional<RecoveredCommonPluginDecisionHistoryProofV1>
DurableCommonPluginDecisionV1::recovered_history_proof(
    std::size_t max_prefix_bytes) const {
  if (!uses_native_io_ || status_!=CommonPluginDecisionStatusV1::Ready ||
      !recovered_bytes_ || recovered_bytes_>max_prefix_bytes ||
      recovered_bytes_>bytes_.size() || !bytes_match() || !sources_match() ||
      !writer_active_->load(std::memory_order_acquire)) return {};
  auto proof=std::make_shared<RecoveredCommonPluginDecisionHistoryProofV1::Proof>();
  proof->path=path_;
  proof->header=header_;
  proof->device=device_;
  proof->inode=inode_;
  proof->prefix.assign(bytes_.begin(),bytes_.begin()+
      static_cast<std::ptrdiff_t>(recovered_bytes_));
  proof->owner_pid=owner_pid_;
  proof->writer_active=writer_active_;
  return RecoveredCommonPluginDecisionHistoryProofV1(std::move(proof));
}

std::optional<RecoveredCommonPluginDecisionHistoryViewV1>
DurableCommonPluginDecisionV1::read_recovered_history_prefix(
    const std::filesystem::path& path,
    const CommonPluginDecisionHeaderV1& header,
    const StrategyIntentConfigV1& config,
    std::span<const std::filesystem::path> approval_paths,
    const RecoveredCommonPluginDecisionHistoryProofV1& trusted) {
  const auto& proof=trusted.proof_;
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!proof || proof->owner_pid!=::getpid() ||
      !proof->writer_active->load(std::memory_order_acquire) ||
      proof->path!=path || proof->header!=header ||
      proof->prefix.empty() ||
      proof->prefix.size()>kMaxHeader+kMaxRecords*kOutcomeSize ||
      !common_quote_plugin_digests_v1(config,scope,configuration) ||
      scope!=header.scope_digest ||
      configuration!=header.configuration_digest ||
      runtime::DurablePluginApprovalV1::recover(approval_paths,scope,
          kQuoteCapability)!=header.selected) return {};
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
  std::map<std::uint64_t,CommonPluginDecisionOutcomeV1> outcomes;
  std::map<std::uint64_t,std::uint64_t> fingerprints;
  std::uint64_t at=0,index=0,sequence=0;
  while (valid && at<observed.size()) {
    const auto found=runtime::read_journal_frame_v1(fd,at,
        observed.size(),kLayout);
    if (found.status!=runtime::JournalFrameStatusV1::Frame ||
        found.bytes.size()>observed.size()-at ||
        !std::equal(found.bytes.begin(),found.bytes.end(),
            observed.begin()+static_cast<std::ptrdiff_t>(at))) {
      valid=false; break;
    }
    if (!at) valid=found.bytes==encode_common_plugin_header_v1(header);
    else {
      const auto outcome=decode_common_plugin_outcome_v1(found.bytes);
      valid=outcome && outcome->qd_index>index &&
          outcome->quote_sequence>sequence &&
          runtime::plugin_rollout_selects_v1(header.selected.manifest,
              outcome->quote_sequence) &&
          qd_frame_matches(header,*outcome) &&
          intent_matches(header,*outcome);
      if (valid) {
        index=outcome->qd_index;
        sequence=outcome->quote_sequence;
        const auto fingerprint=proof_fingerprint(path,
            std::span(observed).first(at+found.bytes.size()),
            proof->device,proof->inode);
        valid=fingerprint!=0;
        if (valid) {
          outcomes.emplace(index,*outcome);
          fingerprints.emplace(index,fingerprint);
        }
      }
    }
    at+=found.bytes.size();
  }
  Bytes rechecked(observed.size());
  valid=valid && at==observed.size() &&
      runtime::journal_read_exact_v1(fd,0,rechecked.data(),rechecked.size()) &&
      rechecked==observed && identity() &&
      proof->writer_active->load(std::memory_order_acquire) &&
      runtime::DurablePluginApprovalV1::recover(approval_paths,scope,
          kQuoteCapability)==header.selected;
  ::close(fd);
  return valid ? std::optional<RecoveredCommonPluginDecisionHistoryViewV1>(
      RecoveredCommonPluginDecisionHistoryViewV1(header,path,proof->device,
          proof->inode,std::move(outcomes),std::move(fingerprints))) :
      std::nullopt;
}

std::optional<CommonPluginDecisionOutcomeV1>
DurableCommonPluginDecisionV1::read_candidate_prefix(
    const std::filesystem::path& path,
    const CommonPluginDecisionHeaderV1& header,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    std::span<const std::filesystem::path> approval_paths,
    const TrustedCommonPluginDecisionReceiptV1& trusted,
    const TrustedDurableQuoteRecordReceiptV1& raw) {
  const auto& proof=trusted.proof_;
  if (!proof || proof->owner_pid!=::getpid() ||
      !proof->writer_active->load(std::memory_order_acquire) ||
      proof->path!=path || proof->header!=header ||
      proof->prefix.empty() ||
      proof->prefix.size()>kMaxHeader+kMaxRecords*kOutcomeSize ||
      proof->fingerprint!=proof_fingerprint(path,proof->prefix,
          proof->device,proof->inode)) return {};
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(config,scope,configuration) ||
      scope!=header.scope_digest ||
      configuration!=header.configuration_digest ||
      runtime::DurablePluginApprovalV1::recover(approval_paths,scope,
          kQuoteCapability)!=header.selected) return {};
  const auto original=DurableQuoteDecisionV1::read_quote_record_prefix(
      header.qd_path,config,reference_path,raw);
  if (!original || original->device!=header.qd_device ||
      original->inode!=header.qd_inode ||
      original->record_index!=proof->outcome.qd_index ||
      original->frame_crc!=proof->outcome.qd_frame_crc) return {};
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
  std::optional<CommonPluginDecisionOutcomeV1> last;
  std::uint64_t at=0,index=0,sequence=0;
  while (valid && at<observed.size()) {
    const auto found=runtime::read_journal_frame_v1(fd,at,
        observed.size(),kLayout);
    if (found.status!=runtime::JournalFrameStatusV1::Frame ||
        found.bytes.size()>observed.size()-at ||
        !std::equal(found.bytes.begin(),found.bytes.end(),
            observed.begin()+static_cast<std::ptrdiff_t>(at))) {
      valid=false; break;
    }
    if (at==0) valid=found.bytes==encode_common_plugin_header_v1(header);
    else {
      auto outcome=decode_common_plugin_outcome_v1(found.bytes);
      valid=outcome && outcome->qd_index>index &&
          outcome->quote_sequence>sequence &&
          runtime::plugin_rollout_selects_v1(header.selected.manifest,
              outcome->quote_sequence) &&
          qd_frame_matches(header,*outcome) &&
          intent_matches(header,*outcome);
      if (valid) {
        index=outcome->qd_index;
        sequence=outcome->quote_sequence;
        last=std::move(*outcome);
      }
    }
    at+=found.bytes.size();
  }
  Bytes rechecked(observed.size());
  valid=valid && at==observed.size() && last &&
      encode_common_plugin_outcome_v1(*last)==
          encode_common_plugin_outcome_v1(proof->outcome) &&
      original->record.quote.sequence==last->quote_sequence &&
      original->record.evaluation_time_ns==last->evaluation_time_ns &&
      runtime::journal_read_exact_v1(fd,0,rechecked.data(),rechecked.size()) &&
      rechecked==observed && identity();
  ::close(fd);
  if (!valid || !DurableQuoteDecisionV1::read_quote_record_prefix(
          header.qd_path,config,reference_path,raw) ||
      runtime::DurablePluginApprovalV1::recover(approval_paths,scope,
          kQuoteCapability)!=header.selected) return {};
  const auto derived=derive_promoted_quote_decision_v1(config,
      original->record.quote,original->record.decision,last->signal);
  if (derived.status!=QuoteDecisionStatusV1::Candidate ||
      !derived.intent || !last->intent ||
      !trusted.matches_candidate(last->qd_index,*derived.intent)) return {};
  return last;
}
} // namespace gtrader::strategy_sim
