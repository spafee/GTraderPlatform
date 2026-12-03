#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
using FrameStatus=runtime::JournalFrameStatusV1;
constexpr std::size_t kHeaderSize=44,kTrailerSize=8;
constexpr std::size_t kMaxLedgerPath=4096,kMaxPrefix=512*1024;
constexpr std::size_t kMaxFrame=kHeaderSize+kMaxLedgerPath+kMaxPrefix+kTrailerSize;
constexpr std::size_t kGprFrameSize=116;

class Descriptor {
  int value_{-1};
public:
  explicit Descriptor(int value) noexcept :value_(value) {}
  ~Descriptor() { if (value_>=0) ::close(value_); }
  Descriptor(const Descriptor&)=delete;
  Descriptor& operator=(const Descriptor&)=delete;
  [[nodiscard]] int get() const noexcept { return value_; }
};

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
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() &&
      path.native().find('\0')==std::string::npos;
}
bool same_file(int fd,const std::filesystem::path& path,
    std::size_t expected_size) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      (opened.st_uid==::geteuid() || opened.st_uid==0) &&
      (opened.st_mode&022)==0 && (named.st_mode&022)==0 &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      opened.st_size==static_cast<off_t>(expected_size) &&
      named.st_size==static_cast<off_t>(expected_size);
}
bool immutable_approval(int fd) noexcept {
  struct stat info{};
  return ::fstat(fd,&info)==0 && (info.st_mode&0222)==0;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.parent_path();
  const Descriptor directory(::open(parent.c_str(),
      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  return directory.get()>=0 && ::fsync(directory.get())==0;
}
bool verify_source(const RolloutConfirmationCutV1& cut) {
  if (!valid_path(cut.path) || cut.path.string().size()>kMaxLedgerPath ||
      cut.prefix.size()<kGprFrameSize || cut.prefix.size()>kMaxPrefix ||
      cut.prefix.size()%kGprFrameSize!=0 ||
      (cut.prefix.size()/kGprFrameSize)%2==0) return false;
  const Descriptor file(::open(cut.path.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  struct stat info{};
  if (!same_file(file.get(),cut.path,cut.prefix.size()) ||
      ::fstat(file.get(),&info)!=0 ||
      cut.device!=static_cast<std::uint64_t>(info.st_dev) ||
      cut.inode!=static_cast<std::uint64_t>(info.st_ino)) return false;
  Bytes observed(cut.prefix.size());
  if (!runtime::journal_read_exact_v1(file.get(),0,observed.data(),observed.size()) ||
      observed!=cut.prefix || ::fsync(file.get())!=0 ||
      !sync_parent(cut.path)) return false;
  const runtime::JournalReplayLayoutV1 gpr_layout{{'G','P','R','1'},8,12,
      kGprFrameSize,[](std::uint16_t version,std::uint32_t size) noexcept {
        return (version==1 || version==2) && size==kGprFrameSize ?
            FrameStatus::Frame : FrameStatus::Corrupt;
      }};
  for (std::size_t index=0;index<cut.prefix.size()/kGprFrameSize;++index) {
    const auto offset=index*kGprFrameSize;
    const auto frame=runtime::read_journal_frame_v1(file.get(),offset,
        cut.prefix.size(),gpr_layout);
    const auto expected_type=index==0 ? 1U : index%2 ? 2U : 3U;
    if (frame.status!=FrameStatus::Frame ||
        !std::equal(frame.bytes.begin(),frame.bytes.end(),
            cut.prefix.begin()+static_cast<std::ptrdiff_t>(offset)) ||
        get(frame.bytes,10,2)!=expected_type) return false;
  }
  const auto generation=cut.prefix.size()==kGprFrameSize ? 0 :
      get(cut.prefix,cut.prefix.size()-kGprFrameSize+12,8);
  if (generation!=cut.generation) return false;
  Bytes rechecked(cut.prefix.size());
  return runtime::journal_read_exact_v1(file.get(),0,rechecked.data(),
             rechecked.size()) && rechecked==observed &&
      same_file(file.get(),cut.path,cut.prefix.size());
}
Bytes encode(const RolloutConfirmationCutV1& cut) {
  const auto path=cut.path.string();
  Bytes frame{'G','P','A','1'};
  put(frame,kHeaderSize+path.size()+cut.prefix.size()+kTrailerSize,4);
  put(frame,1,2);
  put(frame,1,2);
  put(frame,cut.device,8);
  put(frame,cut.inode,8);
  put(frame,cut.generation,8);
  put(frame,path.size(),4);
  put(frame,cut.prefix.size(),4);
  frame.insert(frame.end(),path.begin(),path.end());
  frame.insert(frame.end(),cut.prefix.begin(),cut.prefix.end());
  put(frame,runtime::journal_crc32_v1(frame),4);
  put(frame,runtime::kJournalCommitMarkerV1,4);
  return frame;
}
FrameStatus validate(std::uint16_t version,std::uint32_t size) noexcept {
  if (version!=1) return FrameStatus::UnsupportedVersion;
  return size>=kHeaderSize+kTrailerSize+2 &&
      size<=kMaxFrame ? FrameStatus::Frame : FrameStatus::Corrupt;
}
constexpr runtime::JournalReplayLayoutV1 kLayout{{'G','P','A','1'},8,
    kHeaderSize,kMaxFrame,validate};
std::optional<RolloutConfirmationCutV1> decode(const Bytes& frame) {
  if (get(frame,10,2)!=1) return {};
  const auto path_size=static_cast<std::size_t>(get(frame,36,4));
  const auto prefix_size=static_cast<std::size_t>(get(frame,40,4));
  if (!path_size || path_size>kMaxLedgerPath || !prefix_size ||
      prefix_size>kMaxPrefix ||
      kHeaderSize+path_size+prefix_size+kTrailerSize!=frame.size()) return {};
  const auto begin=frame.begin()+static_cast<std::ptrdiff_t>(kHeaderSize);
  const std::string path_bytes(begin,begin+
      static_cast<std::ptrdiff_t>(path_size));
  if (path_bytes.find('\0')!=std::string::npos) return {};
  const std::filesystem::path ledger_path(path_bytes);
  if (!valid_path(ledger_path)) return {};
  RolloutConfirmationCutV1 cut;
  cut.path=ledger_path;
  cut.device=get(frame,12,8);
  cut.inode=get(frame,20,8);
  cut.generation=get(frame,28,8);
  cut.prefix.assign(begin+static_cast<std::ptrdiff_t>(path_size),
      begin+static_cast<std::ptrdiff_t>(path_size+prefix_size));
  return cut;
}
}

bool DurableRolloutApprovalV1::publish(
    const std::filesystem::path& approval_path,
    const RolloutConfirmationCutV1& cut) {
  try {
    if (!valid_path(approval_path) || !verify_source(cut)) return false;
    const auto frame=encode(cut);
    const Descriptor output(::open(approval_path.c_str(),
        O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
    if (output.get()<0 ||
        !runtime::journal_write_exact_v1(output.get(),frame.data(),frame.size()) ||
        ::fchmod(output.get(),0400)!=0 || ::fsync(output.get())!=0 ||
        !sync_parent(approval_path) ||
        !same_file(output.get(),approval_path,frame.size())) return false;
    Bytes observed(frame.size());
    return runtime::journal_read_exact_v1(output.get(),0,
        observed.data(),observed.size()) && observed==frame &&
        same_file(output.get(),approval_path,frame.size()) &&
        immutable_approval(output.get()) && verify_source(cut);
  } catch (...) { return false; }
}

std::optional<RolloutConfirmationCutV1> DurableRolloutApprovalV1::read(
    const std::filesystem::path& approval_path) {
  try {
    if (!valid_path(approval_path)) return {};
    const Descriptor input(::open(approval_path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    struct stat info{};
    if (input.get()<0 || ::fstat(input.get(),&info)!=0 ||
        info.st_size<static_cast<off_t>(kHeaderSize+kTrailerSize+2) ||
        info.st_size>static_cast<off_t>(kMaxFrame) ||
        !same_file(input.get(),approval_path,
            static_cast<std::size_t>(info.st_size)) ||
        !immutable_approval(input.get())) return {};
    const auto size=static_cast<std::size_t>(info.st_size);
    Bytes snapshot(size);
    if (!runtime::journal_read_exact_v1(input.get(),0,snapshot.data(),size) ||
        ::fsync(input.get())!=0 || !sync_parent(approval_path)) return {};
    const auto replay=runtime::read_journal_frame_v1(input.get(),0,size,kLayout);
    if (replay.status!=FrameStatus::Frame || replay.bytes!=snapshot) return {};
    auto cut=decode(snapshot);
    if (!cut || !verify_source(*cut)) return {};
    Bytes rechecked(size);
    if (!runtime::journal_read_exact_v1(input.get(),0,rechecked.data(),size) ||
        rechecked!=snapshot || !same_file(input.get(),approval_path,size) ||
        !immutable_approval(input.get()))
      return {};
    return cut;
  } catch (...) { return {}; }
}

std::optional<RolloutConfirmationCutV1>
DurableRolloutApprovalV1::read_historical(
    const std::filesystem::path& approval_path,const RolloutScopeV1& scope,
    const std::filesystem::path& current_approval_path,
    const RolloutConfirmationCutV1& current) {
  try {
    if (!valid_path(approval_path) ||
        read(current_approval_path)!=current) return {};
    const Descriptor input(::open(approval_path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    struct stat info{};
    if (input.get()<0 || ::fstat(input.get(),&info)!=0 ||
        info.st_size<static_cast<off_t>(kHeaderSize+kTrailerSize+2) ||
        info.st_size>static_cast<off_t>(kMaxFrame) ||
        !same_file(input.get(),approval_path,
            static_cast<std::size_t>(info.st_size)) ||
        !immutable_approval(input.get())) return {};
    const auto size=static_cast<std::size_t>(info.st_size);
    Bytes snapshot(size);
    if (!runtime::journal_read_exact_v1(input.get(),0,snapshot.data(),size))
      return {};
    const auto replay=runtime::read_journal_frame_v1(input.get(),0,size,kLayout);
    if (replay.status!=FrameStatus::Frame || replay.bytes!=snapshot) return {};
    auto cut=decode(snapshot);
    Bytes rechecked(size);
    if (!cut || !DurableRolloutPolicyV1::verifies_historical_cut(
            scope,*cut,current) ||
        !runtime::journal_read_exact_v1(input.get(),0,
            rechecked.data(),size) || rechecked!=snapshot ||
        !same_file(input.get(),approval_path,size) ||
        !immutable_approval(input.get()) ||
        read(current_approval_path)!=current) return {};
    return cut;
  } catch (...) { return {}; }
}

} // namespace gtrader::strategy_sim
