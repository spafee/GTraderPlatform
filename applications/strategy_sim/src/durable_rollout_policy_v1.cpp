#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <span>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Fields=std::array<std::uint64_t,12>;
using FrameStatus=runtime::JournalFrameStatusV1;
constexpr std::size_t kFrameSize=4+4+2+2+12*8+4+4;
constexpr std::size_t kMaxFrames=4096;
constexpr std::uint16_t kHeader=1,kPrepare=2,kAck=3;

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    bytes.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint64_t get(const Bytes& bytes,std::size_t offset,int width) {
  std::uint64_t value{};
  for (int index=0;index<width;++index)
    value=(value<<8U)|bytes[offset+static_cast<std::size_t>(index)];
  return value;
}
Bytes encode(std::uint16_t type,const Fields& fields,std::uint16_t version=1) {
  Bytes frame{'G','P','R','1'};
  put(frame,kFrameSize,4);
  put(frame,version,2);
  put(frame,type,2);
  for (const auto field:fields) put(frame,field,8);
  put(frame,runtime::journal_crc32_v1(frame),4);
  put(frame,runtime::kJournalCommitMarkerV1,4);
  return frame;
}
Fields fields_of(const Bytes& frame) {
  Fields fields{};
  for (std::size_t i=0;i<fields.size();++i)
    fields[i]=get(frame,12+i*8,8);
  return fields;
}
FrameStatus validate_frame(std::uint16_t version,std::uint32_t size) noexcept {
  if (version!=1 && version!=2) return FrameStatus::UnsupportedVersion;
  return size==kFrameSize ? FrameStatus::Frame : FrameStatus::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kLayout{{'G','P','R','1'},8,12,
    kFrameSize,validate_frame};
bool valid_scope(const RolloutScopeV1& scope) noexcept {
  return scope.tenant && scope.feed && scope.partition && scope.epoch &&
      scope.venue && scope.instrument;
}
Fields header_fields(const RolloutScopeV1& scope) {
  Fields result{};
  result[0]=scope.tenant; result[1]=scope.feed;
  result[2]=scope.partition; result[3]=scope.epoch;
  result[4]=scope.venue; result[5]=scope.instrument;
  return result;
}
bool all_zero_from(const Fields& fields,std::size_t first) {
  return std::all_of(fields.begin()+static_cast<std::ptrdiff_t>(first),
      fields.end(),[](std::uint64_t value) { return value==0; });
}
bool valid_policy(const RolloutPolicyV1& candidate,
    const std::vector<RolloutPolicyV1>& history) noexcept {
  if (!candidate.generation || !candidate.effective_sequence ||
      !candidate.cohort.first_sequence ||
      candidate.cohort.last_sequence<candidate.cohort.first_sequence ||
      !candidate.cohort.every_nth ||
      std::all_of(candidate.expected_artifact_sha256.begin(),
          candidate.expected_artifact_sha256.end(),
          [](std::uint8_t value) { return value==0; }))
    return false;
  if (history.empty())
    return candidate.generation==1 && candidate.stage==RolloutStageV1::Shadow;
  const auto& previous=history.back();
  if (previous.generation==std::numeric_limits<std::uint64_t>::max() ||
      candidate.generation!=previous.generation+1 ||
      candidate.effective_sequence<=previous.effective_sequence) return false;
  switch (previous.stage) {
    case RolloutStageV1::Shadow:
      return candidate.stage==RolloutStageV1::OfflineCanaryVetoOnly &&
          candidate.cohort==previous.cohort &&
          candidate.expected_artifact_sha256==previous.expected_artifact_sha256;
    case RolloutStageV1::OfflineCanaryVetoOnly:
      return (candidate.stage==RolloutStageV1::BuiltinRollback ||
              candidate.stage==RolloutStageV1::OfflinePromoted) &&
          candidate.cohort==previous.cohort &&
          candidate.expected_artifact_sha256==previous.expected_artifact_sha256;
    case RolloutStageV1::OfflinePromoted:
      return candidate.stage==RolloutStageV1::BuiltinRollback &&
          candidate.cohort==previous.cohort &&
          candidate.expected_artifact_sha256==previous.expected_artifact_sha256;
    case RolloutStageV1::BuiltinRollback:
      return candidate.stage==RolloutStageV1::Shadow;
    case RolloutStageV1::Builtin:
      return false;
  }
  return false;
}
std::uint16_t policy_version(const RolloutPolicyV1& policy,
    const std::vector<RolloutPolicyV1>& history) noexcept {
  return policy.stage==RolloutStageV1::OfflinePromoted ||
      (policy.stage==RolloutStageV1::BuiltinRollback && !history.empty() &&
       history.back().stage==RolloutStageV1::OfflinePromoted) ? 2 : 1;
}
Fields policy_fields(const RolloutPolicyV1& policy) {
  Fields fields{};
  fields[0]=policy.generation;
  fields[1]=policy.effective_sequence;
  fields[2]=static_cast<std::uint64_t>(policy.stage);
  fields[3]=policy.cohort.first_sequence;
  fields[4]=policy.cohort.last_sequence;
  fields[5]=policy.cohort.every_nth;
  for (std::size_t word=0;word<4;++word)
    for (std::size_t byte=0;byte<8;++byte)
      fields[6+word]=(fields[6+word]<<8U)|
          policy.expected_artifact_sha256[word*8+byte];
  return fields;
}
RolloutPolicyV1 policy_of(const Fields& fields) {
  RolloutPolicyV1 policy{fields[0],fields[1],
      static_cast<RolloutStageV1>(fields[2]),{fields[3],fields[4],fields[5]},{}};
  for (std::size_t word=0;word<4;++word)
    for (std::size_t byte=0;byte<8;++byte)
      policy.expected_artifact_sha256[word*8+byte]=static_cast<std::uint8_t>(
          fields[6+word]>>((7-byte)*8));
  return policy;
}
Fields ack_fields(std::uint64_t generation,const Bytes& prepare) {
  Fields fields{};
  fields[0]=generation;
  fields[1]=get(prepare,kFrameSize-8,4);
  return fields;
}
bool same_file(int fd,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
      : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
}

bool cohort_selects(const RolloutPolicyV1& policy,
    std::uint64_t quote_sequence) noexcept {
  if (policy.stage!=RolloutStageV1::Shadow &&
      policy.stage!=RolloutStageV1::OfflineCanaryVetoOnly &&
      policy.stage!=RolloutStageV1::OfflinePromoted) return false;
  const auto& cohort=policy.cohort;
  return cohort.first_sequence && cohort.every_nth &&
      quote_sequence>=cohort.first_sequence &&
      quote_sequence<=cohort.last_sequence &&
      (quote_sequence-cohort.first_sequence)%cohort.every_nth==0;
}

DurableRolloutPolicyV1::DurableRolloutPolicyV1(
    std::filesystem::path path,RolloutScopeV1 scope,RolloutLedgerOpenModeV1 mode,
    std::optional<RolloutConfirmationCutV1> confirmed,std::size_t max_frames,
    std::function<int(int)> sync)
    :path_(std::move(path)),scope_(scope),owner_pid_(::getpid()),
     max_frames_(max_frames),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)) {
  if (!path_.is_absolute() || path_.native().find('\0')!=std::string::npos ||
      !valid_scope(scope_) || max_frames_<1 || max_frames_>kMaxFrames) {
    status_=RolloutLedgerStatusV1::Corrupt;
    return;
  }
  if (mode==RolloutLedgerOpenModeV1::CreateNew) {
    if (confirmed) {
      status_=RolloutLedgerStatusV1::Unacknowledged;
      return;
    }
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
  } else {
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  }
  if (descriptor_<0) {
    status_=errno==ENOENT ? RolloutLedgerStatusV1::Missing
                          : RolloutLedgerStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK ? RolloutLedgerStatusV1::WriterBusy
                              : RolloutLedgerStatusV1::IoError;
    return;
  }
  if (!path_identity_matches()) return;
  if (mode==RolloutLedgerOpenModeV1::RecoverExisting) {
    recover(confirmed);
    return;
  }
  bytes_=encode(kHeader,header_fields(scope_));
  if (!runtime::journal_write_exact_v1(descriptor_,bytes_.data(),bytes_.size()) ||
      sync_(descriptor_)!=0 || !sync_parent(path_) || !path_identity_matches())
    return;
  status_=RolloutLedgerStatusV1::Ready;
  confirmed_generation_=0;
}
DurableRolloutPolicyV1::~DurableRolloutPolicyV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool DurableRolloutPolicyV1::path_identity_matches() const noexcept {
  return owner_pid_==::getpid() && same_file(descriptor_,path_);
}
bool DurableRolloutPolicyV1::bytes_match() const {
  struct stat info{};
  Bytes current(bytes_.size());
  return path_identity_matches() && ::fstat(descriptor_,&info)==0 &&
      info.st_size==static_cast<off_t>(bytes_.size()) &&
      runtime::journal_read_exact_v1(descriptor_,0,current.data(),current.size()) &&
      current==bytes_ && path_identity_matches();
}
bool DurableRolloutPolicyV1::matches_confirmation(
    const RolloutConfirmationCutV1& confirmed) const {
  struct stat info{};
  const auto latest=history_.empty() ? 0 : history_.back().generation;
  return confirmed.path==path_ && confirmed.generation==latest &&
      confirmed.prefix==bytes_ && path_identity_matches() &&
      ::fstat(descriptor_,&info)==0 &&
      confirmed.device==static_cast<std::uint64_t>(info.st_dev) &&
      confirmed.inode==static_cast<std::uint64_t>(info.st_ino);
}

void DurableRolloutPolicyV1::recover(
    const std::optional<RolloutConfirmationCutV1>& confirmed) {
  struct stat info{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<static_cast<off_t>(kFrameSize) ||
      info.st_size>static_cast<off_t>(max_frames_*kFrameSize) ||
      info.st_size%static_cast<off_t>(kFrameSize)!=0) {
    status_=RolloutLedgerStatusV1::Corrupt; return;
  }
  const auto total=static_cast<std::uint64_t>(info.st_size);
  Bytes snapshot(static_cast<std::size_t>(total));
  if (!runtime::journal_read_exact_v1(descriptor_,0,snapshot.data(),snapshot.size()) ||
      ::fsync(descriptor_)!=0 || !sync_parent(path_)) {
    status_=RolloutLedgerStatusV1::IoError; return;
  }
  std::uint64_t offset{};
  std::optional<RolloutPolicyV1> prepared;
  Bytes prepare_frame;
  while (offset<total) {
    auto result=runtime::read_journal_frame_v1(descriptor_,offset,total,kLayout);
    if (result.status!=FrameStatus::Frame ||
        !std::ranges::equal(result.bytes,std::span<const std::uint8_t>(snapshot)
            .subspan(static_cast<std::size_t>(offset),kFrameSize))) {
      status_=RolloutLedgerStatusV1::Corrupt; return;
    }
    const auto type=static_cast<std::uint16_t>(get(result.bytes,10,2));
    const auto fields=fields_of(result.bytes);
    if (offset==0) {
      if (type!=kHeader || result.version!=1 ||
          fields!=header_fields(scope_)) {
        status_=RolloutLedgerStatusV1::Corrupt; return;
      }
    } else if (!prepared) {
      if (type!=kPrepare || !all_zero_from(fields,10)) {
        status_=RolloutLedgerStatusV1::Corrupt; return;
      }
      auto candidate=policy_of(fields);
      if (!valid_policy(candidate,history_) ||
          result.version!=policy_version(candidate,history_)) {
        status_=RolloutLedgerStatusV1::Corrupt; return;
      }
      prepared=candidate;
      prepare_frame=std::move(result.bytes);
    } else {
      if (type!=kAck || result.version!=get(prepare_frame,8,2) ||
          fields!=ack_fields(prepared->generation,prepare_frame)) {
        status_=RolloutLedgerStatusV1::Corrupt; return;
      }
      history_.push_back(*prepared);
      prepared.reset();
    }
    offset+=kFrameSize;
  }
  if (prepared) { status_=RolloutLedgerStatusV1::Corrupt; return; }
  struct stat after{};
  Bytes verified(snapshot.size());
  if (::fstat(descriptor_,&after)!=0 || after.st_size!=info.st_size ||
      !runtime::journal_read_exact_v1(descriptor_,0,verified.data(),verified.size()) ||
      verified!=snapshot || !path_identity_matches()) {
    status_=RolloutLedgerStatusV1::Corrupt; return;
  }
  bytes_=std::move(snapshot);
  if (!confirmed) {
    status_=RolloutLedgerStatusV1::HistoryOnly;
  } else if (matches_confirmation(*confirmed) && bytes_match()) {
    status_=RolloutLedgerStatusV1::Ready;
    confirmed_generation_=confirmed->generation;
  } else {
    status_=RolloutLedgerStatusV1::Unacknowledged;
  }
}
bool DurableRolloutPolicyV1::append(const RolloutPolicyV1& policy) {
  if (status_!=RolloutLedgerStatusV1::Ready) return false;
  if (!valid_policy(policy,history_)) return false;
  if (1+2*(history_.size()+1)>max_frames_) {
    status_=RolloutLedgerStatusV1::Capacity; return false;
  }
  if (!bytes_match() ||
      ::lseek(descriptor_,static_cast<off_t>(bytes_.size()),SEEK_SET)!=
          static_cast<off_t>(bytes_.size())) {
    status_=RolloutLedgerStatusV1::Corrupt; return false;
  }
  const auto version=policy_version(policy,history_);
  const auto prepare=encode(kPrepare,policy_fields(policy),version);
  const auto ack=encode(kAck,ack_fields(policy.generation,prepare),version);
  if (!runtime::journal_write_exact_v1(descriptor_,prepare.data(),prepare.size()) ||
      sync_(descriptor_)!=0 || !path_identity_matches() ||
      !runtime::journal_write_exact_v1(descriptor_,ack.data(),ack.size()) ||
      sync_(descriptor_)!=0 || !path_identity_matches()) {
    status_=RolloutLedgerStatusV1::IoError; return false;
  }
  history_.push_back(policy);
  bytes_.insert(bytes_.end(),prepare.begin(),prepare.end());
  bytes_.insert(bytes_.end(),ack.begin(),ack.end());
  status_=RolloutLedgerStatusV1::HistoryOnly;
  return true;
}
std::optional<RolloutConfirmationCutV1>
DurableRolloutPolicyV1::confirmation_cut() const {
  struct stat info{};
  if ((status_!=RolloutLedgerStatusV1::Ready &&
       status_!=RolloutLedgerStatusV1::HistoryOnly) ||
      !bytes_match() || ::fstat(descriptor_,&info)!=0) return {};
  return RolloutConfirmationCutV1{
      path_,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      history_.empty() ? 0 : history_.back().generation,bytes_};
}

bool DurableRolloutPolicyV1::attach_confirmed_cut(
    const RolloutConfirmationCutV1& confirmed) {
  if ((status_!=RolloutLedgerStatusV1::Ready &&
       status_!=RolloutLedgerStatusV1::HistoryOnly) ||
      !matches_confirmation(confirmed) || !bytes_match() ||
      ::fsync(descriptor_)!=0 || !sync_parent(path_) || !bytes_match()) return false;
  status_=RolloutLedgerStatusV1::Ready;
  confirmed_generation_=confirmed.generation;
  return true;
}
bool DurableRolloutPolicyV1::verifies_cut(const RolloutConfirmationCutV1& confirmed) {
  const auto bytes=confirmed.prefix.size();
  if (!confirmed.path.is_absolute() ||
      confirmed.path.native().find('\0')!=std::filesystem::path::string_type::npos ||
      bytes<kFrameSize || bytes>kMaxFrames*kFrameSize || bytes%kFrameSize)
    return false;
  const int fd=::open(confirmed.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return false;
  struct HeldFile {
    int fd;
    ~HeldFile() { ::close(fd); }
  } held{fd};
  const auto matches_file=[&] {
    struct stat info{};
    return same_file(held.fd,confirmed.path) && ::fstat(held.fd,&info)==0 &&
        info.st_size==static_cast<off_t>(bytes) &&
        static_cast<std::uint64_t>(info.st_dev)==confirmed.device &&
        static_cast<std::uint64_t>(info.st_ino)==confirmed.inode;
  };
  if (!matches_file()) return false;
  Bytes observed(bytes);
  return runtime::journal_read_exact_v1(held.fd,0,observed.data(),bytes) &&
      observed==confirmed.prefix && matches_file();
}

std::optional<RolloutPolicyV1> DurableRolloutPolicyV1::approved_policy_for(
    const RolloutScopeV1& scope,const RolloutConfirmationCutV1& confirmed,
    std::uint64_t quote_sequence) {
  if (!quote_sequence || !verifies_cut(confirmed)) return {};
  const int fd=::open(confirmed.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return {};
  struct HeldFile {
    int fd;
    ~HeldFile() { ::close(fd); }
  } held{fd};
  const auto size=confirmed.prefix.size();
  std::vector<RolloutPolicyV1> history;
  std::optional<RolloutPolicyV1> prepared;
  Bytes prepare_frame;
  for (std::size_t offset=0;offset<size;offset+=kFrameSize) {
    const auto found=runtime::read_journal_frame_v1(fd,offset,size,kLayout);
    if (found.status!=FrameStatus::Frame ||
        !std::ranges::equal(found.bytes,
            std::span<const std::uint8_t>(confirmed.prefix)
                .subspan(offset,kFrameSize))) return {};
    const auto type=static_cast<std::uint16_t>(get(found.bytes,10,2));
    const auto fields=fields_of(found.bytes);
    if (offset==0) {
      if (type!=kHeader || found.version!=1 ||
          fields!=header_fields(scope)) return {};
    } else if (!prepared) {
      if (type!=kPrepare || !all_zero_from(fields,10)) return {};
      auto candidate=policy_of(fields);
      if (!valid_policy(candidate,history) ||
          found.version!=policy_version(candidate,history)) return {};
      prepared=candidate;
      prepare_frame=found.bytes;
    } else {
      if (type!=kAck || found.version!=get(prepare_frame,8,2) ||
          fields!=ack_fields(prepared->generation,prepare_frame)) return {};
      history.push_back(*prepared);
      prepared.reset();
    }
  }
  if (prepared || history.empty() ||
      history.back().generation!=confirmed.generation ||
      !verifies_cut(confirmed)) return {};
  const auto it=std::upper_bound(history.begin(),history.end(),quote_sequence,
      [](std::uint64_t sequence,const RolloutPolicyV1& policy) {
        return sequence<policy.effective_sequence;
      });
  return it==history.begin() ? std::optional<RolloutPolicyV1>(RolloutPolicyV1{}) :
      std::optional<RolloutPolicyV1>(*(it-1));
}
bool DurableRolloutPolicyV1::verifies_historical_cut(
    const RolloutScopeV1& scope,const RolloutConfirmationCutV1& historical,
    const RolloutConfirmationCutV1& current) {
  if (historical.path!=current.path || historical.device!=current.device ||
      historical.inode!=current.inode ||
      !historical.generation || historical.generation>=current.generation ||
      historical.prefix.size()!=
          (1+2*historical.generation)*kFrameSize ||
      historical.prefix.size()>=current.prefix.size() ||
      !std::equal(historical.prefix.begin(),historical.prefix.end(),
          current.prefix.begin()) ||
      !approved_policy_for(scope,current,
          std::numeric_limits<std::uint64_t>::max())) return false;
  return true;
}

std::optional<RolloutPolicyV1> DurableRolloutPolicyV1::policy_for(
    std::uint64_t quote_sequence) const {
  if (!quote_sequence || !bytes_match())
    return {};
  auto end=history_.end();
  if (status_==RolloutLedgerStatusV1::HistoryOnly &&
      confirmed_generation_ && !history_.empty() &&
      history_.back().generation-1==*confirmed_generation_ &&
      quote_sequence<history_.back().effective_sequence) {
    --end;
  } else if (status_!=RolloutLedgerStatusV1::Ready) {
    return {};
  }
  const auto it=std::upper_bound(history_.begin(),end,quote_sequence,
      [](std::uint64_t sequence,const RolloutPolicyV1& policy) {
        return sequence<policy.effective_sequence;
      });
  if (it==history_.begin()) return RolloutPolicyV1{};
  return *(it-1);
}

} // namespace gtrader::strategy_sim
