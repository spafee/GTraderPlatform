#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::trading_sim {
namespace {
bool same_file(int fd,const std::filesystem::path& path,
               struct stat& opened) noexcept {
  struct stat named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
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
  std::error_code error;
  const auto parent=std::filesystem::canonical(path.parent_path(),error);
  if (error) return false;
  const int fd=::open(parent.c_str(),
                      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
bool read_all(int fd,Grc2FrameV1& frame,std::uint64_t offset) noexcept {
  for (std::size_t at=0;at<frame.size();) {
    const auto count=::pread(fd,frame.data()+at,frame.size()-at,
                             static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
bool write_all(int fd,const Grc2FrameV1& frame,std::uint64_t offset,
               std::size_t fail_after) noexcept {
  for (std::size_t at=0;at<frame.size();) {
    if (fail_after && at>=fail_after) {
      errno=ENOSPC;
      return false;
    }
    const auto available=fail_after ?
        std::min(frame.size()-at,fail_after-at) : frame.size()-at;
    const auto count=::pwrite(fd,frame.data()+at,available,
                              static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
std::uint32_t crc_update(std::uint32_t running,
                         const Grc2FrameV1& frame) noexcept {
  for (const auto byte:frame) {
    running^=byte;
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^((running&1U)?0xedb88320U:0U);
  }
  return running;
}
std::uint32_t frame_crc(const Grc2FrameV1& frame) noexcept {
  return (static_cast<std::uint32_t>(frame[372])<<24U)|
         (static_cast<std::uint32_t>(frame[373])<<16U)|
         (static_cast<std::uint32_t>(frame[374])<<8U)|frame[375];
}
} // namespace

bool valid_grc2_journal_binding(
    const Grc2JournalBindingV1& value) noexcept {
  const auto& p=value.predecessor;
  const auto& g=value.ingress_genesis;
  const auto& s=value.source_authority;
  constexpr auto grc1_size=Grc1FrameV1{}.size();
  return value.identity.partition && value.identity.epoch &&
      value.identity.preload_fingerprint &&
      p.file.device && p.file.inode &&
      p.sequence<=std::numeric_limits<std::uint64_t>::max()/grc1_size &&
      p.byte_size==p.sequence*grc1_size &&
      (p.sequence || !p.prefix_crc32) &&
      g.stream.tenant_id && g.stream.producer_id &&
      g.stream.partition_key && g.stream.epoch &&
      g.file.device && g.file.inode &&
      !g.sequence && !g.byte_size && !g.prefix_crc32 &&
      s.manifest_generation && s.manifest_device && s.manifest_inode &&
      s.registry_device && s.registry_inode && s.registry_byte_size &&
      s.manifest_path_hash && s.registry_path_hash;
}
namespace {
bool same_stream(const Grc2IngressCutV1& a,
                 const Grc2IngressCutV1& b) noexcept {
  return a.stream.tenant_id==b.stream.tenant_id &&
      a.stream.producer_id==b.stream.producer_id &&
      a.stream.partition_key==b.stream.partition_key &&
      a.stream.epoch==b.stream.epoch &&
      a.file.device==b.file.device && a.file.inode==b.file.inode;
}
}

Grc2CausalJournalV1::Grc2CausalJournalV1(
    std::filesystem::path path,Grc2JournalBindingV1 binding,
    std::size_t recovery_capacity,Grc2JournalOpenModeV1 mode,
    Grc2JournalHooksV1 hooks,
    std::optional<Grc2JournalWitnessV1> witness)
    :path_(std::move(path)),binding_(binding),hooks_(hooks),
     recovery_capacity_(recovery_capacity),
     last_ingress_(binding.ingress_genesis) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_ ||
      path_.filename().empty() || !valid_grc2_journal_binding(binding_) ||
      recovery_capacity<1 || recovery_capacity>65536 ||
      (mode==Grc2JournalOpenModeV1::RecoverExisting &&
       (!witness || !witness->file.device ||
        !witness->file.inode ||
        witness->sequence>std::numeric_limits<std::uint64_t>::max()/
            Grc2FrameV1{}.size() ||
        witness->byte_cut!=witness->sequence*Grc2FrameV1{}.size() ||
        (!witness->sequence &&
         (witness->prefix_crc || witness->frame_crc)))) ||
      (mode==Grc2JournalOpenModeV1::CreateIfMissing && witness))
    return;
  recovered_.reserve(recovery_capacity);
  if (mode==Grc2JournalOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),
        O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  } else {
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  }
  if (descriptor_<0) {
    status_=(mode==Grc2JournalOpenModeV1::RecoverExisting &&
             errno==ENOENT) ? Grc2JournalStatusV1::Missing :
            (mode==Grc2JournalOpenModeV1::CreateIfMissing &&
             errno==EEXIST) ? Grc2JournalStatusV1::AlreadyExists :
                            Grc2JournalStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK || errno==EAGAIN ?
        Grc2JournalStatusV1::WriterBusy:Grc2JournalStatusV1::IoError);
    return;
  }
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      hooks_.fail_parent_sync || !sync_parent(path_)) {
    fail(Grc2JournalStatusV1::IoError);
    return;
  }
  if (witness &&
      (witness->file!=Grc2FileIdentityV1{
          static_cast<std::uint64_t>(before.st_dev),
          static_cast<std::uint64_t>(before.st_ino)})) {
    fail(Grc2JournalStatusV1::BindingMismatch);
    return;
  }
  const auto size=static_cast<std::uint64_t>(before.st_size);
  const auto frame_size=Grc2FrameV1{}.size();
  if (size%frame_size) {
    fail(Grc2JournalStatusV1::Corrupt);
    return;
  }
  const auto count=size/frame_size;
  if (witness && count<witness->sequence) {
    fail(Grc2JournalStatusV1::BindingMismatch);
    return;
  }
  if (count>recovery_capacity_) {
    fail(Grc2JournalStatusV1::CapacityExceeded);
    return;
  }
  for (std::uint64_t index=0;index<count;++index) {
    Grc2FrameV1 frame{};
    if (!read_all(descriptor_,frame,index*frame_size)) {
      fail(Grc2JournalStatusV1::IoError);
      return;
    }
    const auto record=decode_grc2(frame,binding_.identity,index+1);
    if (!record) {
      fail(Grc2JournalStatusV1::Corrupt);
      return;
    }
    if (!matches_binding(*record) || !monotone_cut(record->ingress)) {
      fail(Grc2JournalStatusV1::BindingMismatch);
      return;
    }
    crc_running_=crc_update(crc_running_,frame);
    const auto cut=(index+1)*frame_size;
    recovered_.push_back({*record,cut,
        static_cast<std::uint64_t>(before.st_dev),
        static_cast<std::uint64_t>(before.st_ino),frame_crc(frame),
        ~crc_running_});
    last_ingress_=record->ingress;
  }
  if (witness && witness->sequence &&
      (recovered_[static_cast<std::size_t>(witness->sequence-1)].byte_cut!=
           witness->byte_cut ||
       recovered_[static_cast<std::size_t>(witness->sequence-1)].prefix_crc!=
           witness->prefix_crc ||
       recovered_[static_cast<std::size_t>(witness->sequence-1)].frame_crc!=
           witness->frame_crc)) {
    fail(Grc2JournalStatusV1::BindingMismatch);
    return;
  }
  // A complete frame from a failed pre-crash sync is not an authority until
  // this opened journal has crossed a new durability barrier. The anchor is
  // synced only after this constructor succeeds.
  if (mode==Grc2JournalOpenModeV1::RecoverExisting &&
      (hooks_.fail_data_sync || ::fsync(descriptor_)!=0)) {
    fail(Grc2JournalStatusV1::IoError);
    return;
  }
  if (!same_file(descriptor_,path_,after) ||
      before.st_size!=after.st_size || !same_times(before,after)) {
    fail(Grc2JournalStatusV1::IoError);
    return;
  }
  device_=static_cast<std::uint64_t>(after.st_dev);
  inode_=static_cast<std::uint64_t>(after.st_ino);
  byte_cut_=size;
  next_sequence_=count+1;
  status_=Grc2JournalStatusV1::Ready;
}

Grc2CausalJournalV1::~Grc2CausalJournalV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

void Grc2CausalJournalV1::fail(Grc2JournalStatusV1 status) noexcept {
  status_=status;
}

bool Grc2CausalJournalV1::matches_binding(
    const Grc2RecordV1& record) const noexcept {
  return record.identity==binding_.identity &&
      record.predecessor==binding_.predecessor &&
      record.source_authority==binding_.source_authority &&
      same_stream(record.ingress,binding_.ingress_genesis);
}

bool Grc2CausalJournalV1::monotone_cut(
    const Grc2IngressCutV1& cut) const noexcept {
  return cut.sequence==last_ingress_.sequence ?
      cut.byte_size==last_ingress_.byte_size &&
          cut.prefix_crc32==last_ingress_.prefix_crc32 :
      cut.sequence>last_ingress_.sequence &&
          cut.byte_size>last_ingress_.byte_size;
}

std::optional<Grc2JournalAckV1> Grc2CausalJournalV1::append(
    const Grc2RecordV1& record) noexcept {
  if (!healthy() || record.sequence!=next_sequence_ ||
      next_sequence_>recovery_capacity_ ||
      !matches_binding(record) || !monotone_cut(record.ingress))
    return std::nullopt;
  const auto frame=encode_grc2(record);
  if (!frame || byte_cut_>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())-frame->size())
    return std::nullopt;
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=byte_cut_ ||
      static_cast<std::uint64_t>(before.st_dev)!=device_ ||
      static_cast<std::uint64_t>(before.st_ino)!=inode_ ||
      !write_all(descriptor_,*frame,byte_cut_,hooks_.fail_write_after_bytes) ||
      hooks_.fail_data_sync || ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_,after) || after.st_size<0 ||
      static_cast<std::uint64_t>(after.st_size)!=
          byte_cut_+frame->size() ||
      static_cast<std::uint64_t>(after.st_dev)!=device_ ||
      static_cast<std::uint64_t>(after.st_ino)!=inode_) {
    fail(Grc2JournalStatusV1::IoError);
    return std::nullopt;
  }
  crc_running_=crc_update(crc_running_,*frame);
  byte_cut_+=frame->size();
  last_ingress_=record.ingress;
  ++next_sequence_;
  return Grc2JournalAckV1{record,byte_cut_,device_,inode_,
                          frame_crc(*frame),~crc_running_};
}

} // namespace gtrader::trading_sim
