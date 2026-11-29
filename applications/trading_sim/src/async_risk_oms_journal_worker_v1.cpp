#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::trading_sim {
namespace {
bool same_file(int fd,const std::filesystem::path& path,
               struct stat* opened=nullptr) noexcept {
  struct stat descriptor{},named{};
  if (::fstat(fd,&descriptor)!=0 ||
      ::lstat(path.c_str(),&named)!=0 ||
      !S_ISREG(descriptor.st_mode) || !S_ISREG(named.st_mode) ||
      descriptor.st_dev!=named.st_dev ||
      descriptor.st_ino!=named.st_ino) return false;
  if (opened) *opened=descriptor;
  return true;
}
bool same_times(const struct stat& a,const struct stat& b) noexcept {
#ifdef __APPLE__
  return a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
         a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
         a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
         a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
  return a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
         a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
         a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
         a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool sync_parent(const std::filesystem::path& path) noexcept {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  std::error_code error;
  const auto canonical_parent=std::filesystem::canonical(parent,error);
  if (error) return false;
  const int fd=::open(canonical_parent.c_str(),
                      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
bool ensure_parent(const std::filesystem::path& path,
                   Grc1WorkerHooksV1 hooks) {
  const auto parent=path.parent_path();
  if (parent.empty()) return true;
  auto current=parent.root_path();
  for (const auto& component:parent.relative_path()) {
    if (component==".") continue;
    if (component=="..") return false;
    current/=component;
    if (hooks.before_io)
      hooks.before_io(hooks.context,Grc1IoPointV1::Directory);
    struct stat info{};
    // Existing ancestors may be platform links (for example macOS /tmp).
    if (::stat(current.c_str(),&info)==0) {
      if (!S_ISDIR(info.st_mode)) return false;
      continue;
    }
    if (errno!=ENOENT || ::mkdir(current.c_str(),0700)!=0) return false;
    if (hooks.before_io)
      hooks.before_io(hooks.context,Grc1IoPointV1::ParentSync);
    if (!sync_parent(current) || ::lstat(current.c_str(),&info)!=0 ||
        !S_ISDIR(info.st_mode)) return false;
  }
  return true;
}
bool write_all_at(int fd,const Grc1FrameV1& frame,
                  std::uint64_t offset,
                  std::size_t fail_after_bytes) noexcept {
  std::size_t at{};
  while (at<frame.size()) {
    if (fail_after_bytes && at>=fail_after_bytes) {
      errno=ENOSPC;
      return false;
    }
    const auto available=fail_after_bytes ?
        std::min(frame.size()-at,fail_after_bytes-at) : frame.size()-at;
    const auto n=::pwrite(fd,frame.data()+at,available,
                          static_cast<off_t>(offset+at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_all_at(int fd,Grc1FrameV1& frame,std::uint64_t offset) noexcept {
  std::size_t at{};
  while (at<frame.size()) {
    const auto n=::pread(fd,frame.data()+at,frame.size()-at,
                         static_cast<off_t>(offset+at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
std::uint32_t frame_crc(const Grc1FrameV1& frame) noexcept {
  std::uint32_t value{};
  for (std::size_t i=180;i<184;++i) value=(value<<8)|frame[i];
  return value;
}
std::uint32_t crc_update(std::uint32_t running,
                         const Grc1FrameV1& frame) noexcept {
  for (const auto byte:frame) {
    running^=byte;
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(running&1U);
      running=(running>>1U)^(0xedb88320U&mask);
    }
  }
  return running;
}
}

bool verify_grc1_durable_cut(const std::filesystem::path& path,
                            const Grc1AckV1& ack,
                            const RiskOmsCommandV1& command) noexcept {
  constexpr auto frame_size=Grc1FrameV1{}.size();
  if (!ack.identity.partition || !ack.identity.epoch ||
      !ack.identity.preload_fingerprint || !ack.sequence ||
      !ack.device || !ack.inode ||
      ack.sequence>std::numeric_limits<std::uint64_t>::max()/frame_size ||
      ack.byte_cut!=ack.sequence*frame_size ||
      ack.byte_cut>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())) return false;
  const Grc1RecordV1 expected{ack.identity,ack.sequence,command,
                              ack.prepared_status,ack.prospective_token};
  const auto expected_frame=encode_grc1(expected);
  if (!expected_frame || frame_crc(*expected_frame)!=ack.frame_crc)
    return false;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  bool verified=same_file(fd,path,&before) &&
      static_cast<std::uint64_t>(before.st_dev)==ack.device &&
      static_cast<std::uint64_t>(before.st_ino)==ack.inode &&
      before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_size)>=ack.byte_cut;
  std::uint32_t running=0xffffffffU;
  for (std::uint64_t sequence=1;verified && sequence<=ack.sequence;
       ++sequence) {
    Grc1FrameV1 frame{};
    const auto offset=(sequence-1)*frame_size;
    verified=read_all_at(fd,frame,offset) &&
             decode_grc1(frame,ack.identity,sequence).has_value();
    if (verified) {
      running=crc_update(running,frame);
      if (sequence==ack.sequence) verified=frame==*expected_frame;
    }
  }
  verified=verified && ~running==ack.prefix_crc &&
           same_file(fd,path,&after) &&
           before.st_size==after.st_size && same_times(before,after) &&
           static_cast<std::uint64_t>(after.st_dev)==ack.device &&
           static_cast<std::uint64_t>(after.st_ino)==ack.inode;
  ::close(fd);
  return verified;
}

AsyncRiskOmsJournalWorkerV1::AsyncRiskOmsJournalWorkerV1(
    std::filesystem::path path,Grc1IdentityV1 identity,
    std::size_t request_capacity,std::size_t ack_capacity,
    std::size_t receipt_capacity,Grc1WorkerHooksV1 hooks)
    :path_(std::move(path)),identity_(identity),hooks_(hooks),
     receipt_capacity_(receipt_capacity),
     valid_(!path_.empty() && identity.partition && identity.epoch &&
            identity.preload_fingerprint && request_capacity>=2 &&
            request_capacity<=65536 && ack_capacity>=2 &&
            ack_capacity<=65536 && receipt_capacity>=1 &&
            receipt_capacity<=65536) {
  if (!valid_) return;
  requests_.resize(request_capacity);
  acks_.resize(ack_capacity);
  recovered_.resize(receipt_capacity);
}
AsyncRiskOmsJournalWorkerV1::~AsyncRiskOmsJournalWorkerV1() {
  stop();
}
Grc1WorkerStartStatusV1 AsyncRiskOmsJournalWorkerV1::start() {
  if (!valid_) return Grc1WorkerStartStatusV1::InvalidConfig;
  if (ever_started_) return Grc1WorkerStartStatusV1::InvalidConfig;
  ever_started_=true;
  started_.store(true,std::memory_order_release);
  try {
    worker_=std::thread([this] { run(); });
  } catch (...) {
    started_.store(false,std::memory_order_release);
    return Grc1WorkerStartStatusV1::IoError;
  }
  while (!startup_done_.load(std::memory_order_acquire))
    std::this_thread::yield();
  const auto status=start_status_.load(std::memory_order_acquire);
  if (status!=Grc1WorkerStartStatusV1::Ready) stop();
  else next_submit_sequence_=worker_next_sequence_;
  return status;
}
bool AsyncRiskOmsJournalWorkerV1::bind_owner() noexcept {
  if (!started_.load(std::memory_order_acquire) || owner_bound_ ||
      start_status_.load(std::memory_order_acquire)!=
          Grc1WorkerStartStatusV1::Ready) return false;
  owner_=std::this_thread::get_id();
  owner_bound_=true;
  return true;
}
Grc1SubmitStatusV1 AsyncRiskOmsJournalWorkerV1::try_submit(
    const Grc1RecordV1& record) noexcept {
  const auto reserved=try_reserve(record);
  switch (reserved) {
    case Grc1ReserveStatusV1::Reserved:
      publish_reserved();
      return Grc1SubmitStatusV1::Accepted;
    case Grc1ReserveStatusV1::Backpressure:
    case Grc1ReserveStatusV1::AlreadyReserved:
      return Grc1SubmitStatusV1::Backpressure;
    case Grc1ReserveStatusV1::WrongThread:
      return Grc1SubmitStatusV1::WrongThread;
    case Grc1ReserveStatusV1::InvalidRecord:
      return Grc1SubmitStatusV1::InvalidRecord;
    case Grc1ReserveStatusV1::SequenceGap:
      return Grc1SubmitStatusV1::SequenceGap;
    case Grc1ReserveStatusV1::NotReady:
      return Grc1SubmitStatusV1::NotReady;
  }
  return Grc1SubmitStatusV1::NotReady;
}
Grc1ReserveStatusV1 AsyncRiskOmsJournalWorkerV1::try_reserve(
    const Grc1RecordV1& record) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return Grc1ReserveStatusV1::WrongThread;
  if (access_==Access::ReplayOnly ||
      !started_.load(std::memory_order_acquire) || faulted() ||
      stop_requested_.load(std::memory_order_acquire))
    return Grc1ReserveStatusV1::NotReady;
  if (reserved_) return Grc1ReserveStatusV1::AlreadyReserved;
  if (record.identity!=identity_ || !encode_grc1(record))
    return Grc1ReserveStatusV1::InvalidRecord;
  if (record.sequence!=next_submit_sequence_)
    return Grc1ReserveStatusV1::SequenceGap;
  if (next_submit_sequence_>receipt_capacity_)
    return Grc1ReserveStatusV1::Backpressure;
  const auto tail=request_tail_.load(std::memory_order_relaxed);
  const auto head=request_head_.load(std::memory_order_acquire);
  if (tail-head>=requests_.size()) return Grc1ReserveStatusV1::Backpressure;
  requests_[static_cast<std::size_t>(tail%requests_.size())]=record;
  reserved_tail_=tail;
  reserved_=true;
  return Grc1ReserveStatusV1::Reserved;
}
void AsyncRiskOmsJournalWorkerV1::publish_reserved() noexcept {
  if (!reserved_ || owner_!=std::this_thread::get_id()) return;
  request_tail_.store(reserved_tail_+1,std::memory_order_release);
  reserved_=false;
  if (next_submit_sequence_==std::numeric_limits<std::uint64_t>::max())
    faulted_.store(true,std::memory_order_release);
  else ++next_submit_sequence_;
}
std::optional<Grc1AckV1> AsyncRiskOmsJournalWorkerV1::try_poll() noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return std::nullopt;
  const auto head=ack_head_.load(std::memory_order_relaxed);
  const auto tail=ack_tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  const auto ack=acks_[static_cast<std::size_t>(head%acks_.size())];
  ack_head_.store(head+1,std::memory_order_release);
  return ack;
}
std::optional<Grc1WorkerErrorV1>
AsyncRiskOmsJournalWorkerV1::try_poll_error() noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id() ||
      !error_pending_.exchange(false,std::memory_order_acquire))
    return std::nullopt;
  return error_;
}
std::size_t AsyncRiskOmsJournalWorkerV1::pending_acks() const noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id()) return 0;
  const auto head=ack_head_.load(std::memory_order_relaxed);
  const auto tail=ack_tail_.load(std::memory_order_acquire);
  return static_cast<std::size_t>(tail-head);
}
std::size_t AsyncRiskOmsJournalWorkerV1::pending_requests() const noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id()) return 0;
  const auto tail=request_tail_.load(std::memory_order_relaxed);
  const auto head=request_head_.load(std::memory_order_acquire);
  return static_cast<std::size_t>(tail-head);
}
std::span<const Grc1RecoveryEntryV1>
AsyncRiskOmsJournalWorkerV1::recovered() const noexcept {
  if (start_status_.load(std::memory_order_acquire)!=
      Grc1WorkerStartStatusV1::Ready || !startup_done_.load(
          std::memory_order_acquire)) return {};
  return {recovered_.data(),recovered_count_};
}
void AsyncRiskOmsJournalWorkerV1::stop() noexcept {
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  started_.store(false,std::memory_order_release);
}

void AsyncRiskOmsJournalWorkerV1::probe(Grc1IoPointV1 point) const noexcept {
  if (hooks_.before_io) hooks_.before_io(hooks_.context,point);
}

void AsyncRiskOmsJournalWorkerV1::run() noexcept {
  if (!ensure_parent(path_,hooks_)) {
    start_status_.store(Grc1WorkerStartStatusV1::IoError,
                        std::memory_order_release);
    startup_done_.store(true,std::memory_order_release);
    return;
  }
  bool created=false;
  probe(Grc1IoPointV1::Open);
  int fd=-1;
  if (access_==Access::ReplayOnly) {
    fd=::open(path_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  } else {
    fd=::open(path_.c_str(),
              O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd>=0) created=true;
    else if (errno==EEXIST)
      fd=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  }
  if (fd<0) {
    start_status_.store(Grc1WorkerStartStatusV1::IoError,
                        std::memory_order_release);
    startup_done_.store(true,std::memory_order_release);
    return;
  }
  Grc1WorkerStartStatusV1 status=Grc1WorkerStartStatusV1::Ready;
  struct stat info{};
  probe(Grc1IoPointV1::Lock);
  if (::flock(fd,(access_==Access::ReplayOnly ? LOCK_SH : LOCK_EX)|
                 LOCK_NB)!=0)
    status=Grc1WorkerStartStatusV1::WriterBusy;
  else {
    probe(Grc1IoPointV1::IdentityCheck);
    if (!same_file(fd,path_,&info) || info.st_size<0)
      status=Grc1WorkerStartStatusV1::IoError;
    else {
      struct stat marker{};
      const auto marker_path=grc2_source_witness_path_v1(path_);
      if (::lstat(marker_path.c_str(),&marker)==0) {
        if (!S_ISREG(marker.st_mode))
          status=Grc1WorkerStartStatusV1::IoError;
        else if (access_==Access::Writable)
          status=Grc1WorkerStartStatusV1::Retired;
      } else if (errno!=ENOENT || access_==Access::ReplayOnly) {
        status=Grc1WorkerStartStatusV1::IoError;
      }
    }
    if (status==Grc1WorkerStartStatusV1::Ready && created) {
      probe(Grc1IoPointV1::ParentSync);
      if (!sync_parent(path_)) status=Grc1WorkerStartStatusV1::IoError;
    }
  }
  if (status==Grc1WorkerStartStatusV1::Ready) {
    const auto size=static_cast<std::uint64_t>(info.st_size);
    const auto complete=size/Grc1FrameV1{}.size();
    if (complete>recovered_.size())
      status=Grc1WorkerStartStatusV1::CapacityExceeded;
    else {
      for (std::uint64_t index=0;index<complete;++index) {
        Grc1FrameV1 frame{};
        probe(Grc1IoPointV1::IdentityCheck);
        if (!read_all_at(fd,frame,index*frame.size())) {
          status=Grc1WorkerStartStatusV1::IoError;
          break;
        }
        const auto record=decode_grc1(frame,identity_,index+1);
        if (!record) {
          status=Grc1WorkerStartStatusV1::Corrupt;
          break;
        }
        worker_crc_running_=crc_update(worker_crc_running_,frame);
        recovered_[static_cast<std::size_t>(index)]={
            *record,(index+1)*frame.size(),
            static_cast<std::uint64_t>(info.st_dev),
            static_cast<std::uint64_t>(info.st_ino),frame_crc(frame),
            ~worker_crc_running_};
        ++recovered_count_;
      }
      if (status==Grc1WorkerStartStatusV1::Ready) {
        const auto complete_cut=complete*Grc1FrameV1{}.size();
        if (size!=complete_cut) {
          if (access_==Access::ReplayOnly)
            status=Grc1WorkerStartStatusV1::Corrupt;
          else {
            probe(Grc1IoPointV1::IdentityCheck);
            const bool same_before=same_file(fd,path_);
            probe(Grc1IoPointV1::Append);
            const bool truncated=same_before &&
                ::ftruncate(fd,static_cast<off_t>(complete_cut))==0;
            probe(Grc1IoPointV1::DataSync);
            struct stat repaired{};
            if (!truncated || ::fsync(fd)!=0 ||
                !same_file(fd,path_,&repaired))
              status=Grc1WorkerStartStatusV1::IoError;
            else info=repaired;
          }
        }
        if (status==Grc1WorkerStartStatusV1::Ready) {
          worker_next_sequence_=complete+1;
          worker_byte_cut_=complete_cut;
        }
      }
    }
  }
  if (status==Grc1WorkerStartStatusV1::Ready) {
    struct stat after{};
    probe(Grc1IoPointV1::IdentityCheck);
    if (!same_file(fd,path_,&after) || after.st_size<0 ||
        static_cast<std::uint64_t>(after.st_size)!=worker_byte_cut_ ||
        after.st_dev!=info.st_dev || after.st_ino!=info.st_ino ||
        !same_times(info,after))
      status=Grc1WorkerStartStatusV1::IoError;
    else file_identity_={
        static_cast<std::uint64_t>(after.st_dev),
        static_cast<std::uint64_t>(after.st_ino)};
  }
  start_status_.store(status,std::memory_order_release);
  startup_done_.store(true,std::memory_order_release);
  if (status!=Grc1WorkerStartStatusV1::Ready) {
    ::close(fd);
    return;
  }

  if (access_==Access::ReplayOnly) {
    while (!stop_requested_.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    ::close(fd);
    return;
  }

  std::uint64_t expected_sequence=worker_next_sequence_;
  std::uint64_t byte_cut=worker_byte_cut_;
  while (!stop_requested_.load(std::memory_order_acquire)) {
    if (hooks_.pause_before_pop &&
        hooks_.pause_before_pop->load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      continue;
    }
    const auto head=request_head_.load(std::memory_order_relaxed);
    const auto tail=request_tail_.load(std::memory_order_acquire);
    if (head==tail) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      continue;
    }
    const auto ack_tail=ack_tail_.load(std::memory_order_relaxed);
    const auto ack_head=ack_head_.load(std::memory_order_acquire);
    if (ack_tail-ack_head>=acks_.size()) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      continue;
    }
    const auto& record=requests_[static_cast<std::size_t>(head%requests_.size())];
    const auto frame=encode_grc1(record);
    if (!frame || record.identity!=identity_ ||
        record.sequence!=expected_sequence ||
        byte_cut>static_cast<std::uint64_t>(
            std::numeric_limits<off_t>::max())-frame->size()) {
      error_={record.sequence,record.sequence!=expected_sequence ?
          Grc1WorkerErrorStatusV1::SequenceMismatch :
          Grc1WorkerErrorStatusV1::InvalidRecord};
      error_pending_.store(true,std::memory_order_release);
      faulted_.store(true,std::memory_order_release);
      break;
    }
    struct stat before{},after{};
    probe(Grc1IoPointV1::IdentityCheck);
    const bool before_ok=same_file(fd,path_,&before);
    probe(Grc1IoPointV1::Append);
    const bool write_ok=before_ok && before.st_size>=0 &&
        static_cast<std::uint64_t>(before.st_size)==byte_cut &&
        write_all_at(fd,*frame,byte_cut,hooks_.fail_write_after_bytes);
    probe(Grc1IoPointV1::DataSync);
    const bool sync_ok=write_ok && !hooks_.fail_data_sync && ::fsync(fd)==0;
    probe(Grc1IoPointV1::IdentityCheck);
    if (!before_ok || before.st_size<0 ||
        static_cast<std::uint64_t>(before.st_size)!=byte_cut ||
        !write_ok || !sync_ok ||
        !same_file(fd,path_,&after) || after.st_size<0 ||
        static_cast<std::uint64_t>(after.st_size)!=
            byte_cut+frame->size()) {
      error_={record.sequence,Grc1WorkerErrorStatusV1::IoError};
      error_pending_.store(true,std::memory_order_release);
      faulted_.store(true,std::memory_order_release);
      break;
    }
    byte_cut+=frame->size();
    worker_crc_running_=crc_update(worker_crc_running_,*frame);
    acks_[static_cast<std::size_t>(ack_tail%acks_.size())]={
        identity_,record.sequence,record.prospective_token,byte_cut,
        static_cast<std::uint64_t>(after.st_dev),
        static_cast<std::uint64_t>(after.st_ino),
        record.prepared_status,frame_crc(*frame),~worker_crc_running_};
    ack_tail_.store(ack_tail+1,std::memory_order_release);
    request_head_.store(head+1,std::memory_order_release);
    if (expected_sequence==std::numeric_limits<std::uint64_t>::max()) {
      faulted_.store(true,std::memory_order_release);
      break;
    }
    ++expected_sequence;
  }
  ::close(fd);
}

} // namespace gtrader::trading_sim
