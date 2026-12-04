#include <gtrader/strategy_sim/common_plugin_rollback_fence_v1.hpp>
#include <gtrader/strategy_sim/common_plugin_decision_format_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/plugin_operator_deployment_v1.hpp>

#include <algorithm>
#include <fcntl.h>
#include <span>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kFenceSize=140,kMaxGqpBytes=8192+4096*129;
void put(Bytes& out,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    out.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint64_t get(std::span<const std::uint8_t> bytes,
                  std::size_t at,int width) {
  std::uint64_t result=0;
  for (int i=0;i<width;++i)
    result=(result<<8U)|bytes[at+static_cast<std::size_t>(i)];
  return result;
}
bool nonzero(const std::array<std::uint8_t,32>& digest) {
  return std::any_of(digest.begin(),digest.end(),
      [](auto byte){return byte!=0;});
}
Bytes encode(const CommonPluginRollbackFenceRecordV1& x) {
  if (!nonzero(x.prior_approval_digest) ||
      !nonzero(x.rollback_approval_digest) ||
      x.prior_approval_digest==x.rollback_approval_digest ||
      !x.gqp_device || !x.gqp_inode || !x.gqp_bytes ||
      x.gqp_bytes>kMaxGqpBytes || !nonzero(x.prefix_sha256)) return {};
  Bytes bytes{'G','Q','F','2'};
  put(bytes,kFenceSize,4); put(bytes,1,2); put(bytes,1,2);
  bytes.insert(bytes.end(),x.prior_approval_digest.begin(),
      x.prior_approval_digest.end());
  bytes.insert(bytes.end(),x.rollback_approval_digest.begin(),
      x.rollback_approval_digest.end());
  put(bytes,x.gqp_device,8); put(bytes,x.gqp_inode,8);
  put(bytes,x.gqp_bytes,8);
  bytes.insert(bytes.end(),x.prefix_sha256.begin(),x.prefix_sha256.end());
  put(bytes,runtime::journal_crc32_v1(bytes),4);
  put(bytes,runtime::kJournalCommitMarkerV1,4);
  return bytes;
}
std::optional<CommonPluginRollbackFenceRecordV1> decode(
    std::span<const std::uint8_t> bytes) {
  if (bytes.size()!=kFenceSize ||
      !std::equal(bytes.begin(),bytes.begin()+4,"GQF2") ||
      get(bytes,4,4)!=kFenceSize || get(bytes,8,2)!=1 ||
      get(bytes,10,2)!=1 ||
      get(bytes,kFenceSize-8,4)!=runtime::journal_crc32_v1(
          bytes.first(kFenceSize-8)) ||
      get(bytes,kFenceSize-4,4)!=runtime::kJournalCommitMarkerV1)
    return {};
  CommonPluginRollbackFenceRecordV1 x;
  std::copy_n(bytes.begin()+12,32,x.prior_approval_digest.begin());
  std::copy_n(bytes.begin()+44,32,x.rollback_approval_digest.begin());
  x.gqp_device=get(bytes,76,8);
  x.gqp_inode=get(bytes,84,8);
  x.gqp_bytes=get(bytes,92,8);
  std::copy_n(bytes.begin()+100,32,x.prefix_sha256.begin());
  return encode(x)==Bytes(bytes.begin(),bytes.end()) ?
      std::optional(x) : std::nullopt;
}
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.lexically_normal()==path &&
      path.native().find('\0')==std::string::npos;
}
bool root_parent(const std::filesystem::path& path) {
  if (!valid_path(path)) return false;
  std::filesystem::path prefix;
  for (const auto& part:path.parent_path()) {
    if (part=="/") {prefix=part; continue;}
    if (part.empty() || part=="." || part=="..") return false;
    prefix/=part;
    struct stat info{};
    if (::lstat(prefix.c_str(),&info)!=0 || !S_ISDIR(info.st_mode) ||
        info.st_uid!=0 || (info.st_mode&022)!=0) return false;
  }
  return true;
}
bool identity(int fd,const std::filesystem::path& path,
              struct stat& info,std::size_t length,bool exact) {
  struct stat named{};
  return fd>=0 && ::fstat(fd,&info)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(info.st_mode) && S_ISREG(named.st_mode) &&
      info.st_dev==named.st_dev && info.st_ino==named.st_ino &&
      (exact ? info.st_size==static_cast<off_t>(length) :
          info.st_size>=static_cast<off_t>(length));
}
runtime::JournalFrameStatusV1 validate(std::uint16_t version,
                                      std::uint32_t size) noexcept {
  if (version!=1) return runtime::JournalFrameStatusV1::UnsupportedVersion;
  return size>=20 && size<=8192 ? runtime::JournalFrameStatusV1::Frame :
      runtime::JournalFrameStatusV1::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kLayout{{'G','Q','P','2'},8,12,
    8192,validate};
bool valid_gqp(int fd,std::size_t length,
               const std::array<std::uint8_t,32>& selected) {
  std::uint64_t at=0,index=0,sequence=0;
  bool header_seen=false;
  while (at<length) {
    const auto frame=runtime::read_journal_frame_v1(fd,at,length,kLayout);
    if (frame.status!=runtime::JournalFrameStatusV1::Frame ||
        frame.bytes.size()>length-at) return false;
    if (!at) {
      const auto header=decode_common_plugin_header_v1(frame.bytes);
      if (!header || header->selected.approval_digest!=selected) return false;
      header_seen=true;
    } else {
      const auto outcome=decode_common_plugin_outcome_v1(frame.bytes);
      if (!outcome || outcome->qd_index<=index ||
          outcome->quote_sequence<=sequence) return false;
      index=outcome->qd_index;
      sequence=outcome->quote_sequence;
    }
    at+=frame.bytes.size();
  }
  return header_seen && at==length;
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
}

bool CommonPluginRollbackFenceV1::publish(
    const std::filesystem::path& fence_path,
    const std::filesystem::path& gqp_path,
    const std::array<std::uint8_t,32>& prior,
    const std::array<std::uint8_t,32>& rollback) {
  if (::geteuid()!=0 || !root_parent(fence_path) ||
      !valid_path(gqp_path) || !nonzero(prior) ||
      !nonzero(rollback) || prior==rollback) return false;
  const int journal=::open(gqp_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (journal<0) return false;
  struct stat opened{};
  bool okay=::flock(journal,LOCK_EX|LOCK_NB)==0 &&
      ::fstat(journal,&opened)==0 && opened.st_size>0 &&
      opened.st_size<=static_cast<off_t>(kMaxGqpBytes) &&
      identity(journal,gqp_path,opened,
          static_cast<std::size_t>(opened.st_size),true);
  Bytes prefix(okay ? static_cast<std::size_t>(opened.st_size) : 0);
  okay=okay && runtime::journal_read_exact_v1(journal,0,
      prefix.data(),prefix.size()) &&
      valid_gqp(journal,prefix.size(),prior);
  Bytes checked(prefix.size());
  okay=okay && runtime::journal_read_exact_v1(journal,0,
      checked.data(),checked.size()) && checked==prefix;
  CommonPluginRollbackFenceRecordV1 record;
  if (okay) {
    record.prior_approval_digest=prior;
    record.rollback_approval_digest=rollback;
    record.gqp_device=static_cast<std::uint64_t>(opened.st_dev);
    record.gqp_inode=static_cast<std::uint64_t>(opened.st_ino);
    record.gqp_bytes=prefix.size();
    okay=runtime::plugin_sha256_bytes_v1(prefix,record.prefix_sha256) &&
        identity(journal,gqp_path,opened,prefix.size(),true);
  }
  ::close(journal);
  if (!okay) return false;
  const auto bytes=encode(record);
  if (bytes.size()!=kFenceSize) return false;
  const int fd=::open(fence_path.c_str(),O_WRONLY|O_CREAT|O_EXCL|
      O_NOFOLLOW|O_CLOEXEC,0400);
  if (fd<0) return false;
  okay=runtime::journal_write_exact_v1(fd,bytes.data(),bytes.size()) &&
      ::fchmod(fd,0444)==0 && ::fsync(fd)==0;
  ::close(fd);
  okay=okay && sync_parent(fence_path);
  if (!okay) (void)::unlink(fence_path.c_str());
  return okay;
}

std::optional<CommonPluginRollbackFenceRecordV1>
CommonPluginRollbackFenceV1::verify(
    const std::filesystem::path& fence_path,
    const std::filesystem::path& gqp_path,
    const std::array<std::uint8_t,32>& prior,
    const std::array<std::uint8_t,32>& rollback,
    std::size_t candidate_prefix_bytes) {
  if (!runtime::plugin_operator_owned_deployment_path_v1(fence_path) ||
      !valid_path(gqp_path) || !candidate_prefix_bytes) return {};
  const int fence=::open(fence_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fence<0) return {};
  struct stat info{};
  Bytes bytes(kFenceSize);
  const bool fence_ok=identity(fence,fence_path,info,kFenceSize,true) &&
      runtime::journal_read_exact_v1(fence,0,bytes.data(),bytes.size()) &&
      identity(fence,fence_path,info,kFenceSize,true) &&
      runtime::plugin_operator_owned_deployment_path_v1(fence_path);
  ::close(fence);
  const auto record=fence_ok ? decode(bytes) : std::nullopt;
  if (!record || record->prior_approval_digest!=prior ||
      record->rollback_approval_digest!=rollback ||
      candidate_prefix_bytes>record->gqp_bytes) return {};
  const int journal=::open(gqp_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (journal<0) return {};
  const bool present=identity(journal,gqp_path,info,
      static_cast<std::size_t>(record->gqp_bytes),false) &&
      static_cast<std::uint64_t>(info.st_dev)==record->gqp_device &&
      static_cast<std::uint64_t>(info.st_ino)==record->gqp_inode;
  Bytes prefix(present ? static_cast<std::size_t>(record->gqp_bytes) : 0);
  Bytes rechecked(prefix.size());
  std::array<std::uint8_t,32> digest{};
  const bool okay=present && runtime::journal_read_exact_v1(journal,0,
      prefix.data(),prefix.size()) &&
      runtime::plugin_sha256_bytes_v1(prefix,digest) &&
      digest==record->prefix_sha256 &&
      runtime::journal_read_exact_v1(journal,0,
          rechecked.data(),rechecked.size()) && rechecked==prefix &&
      identity(journal,gqp_path,info,prefix.size(),false) &&
      static_cast<std::uint64_t>(info.st_dev)==record->gqp_device &&
      static_cast<std::uint64_t>(info.st_ino)==record->gqp_inode;
  ::close(journal);
  return okay ? record : std::nullopt;
}
} // namespace gtrader::strategy_sim
