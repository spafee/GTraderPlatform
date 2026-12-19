#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <span>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::trading_sim {
namespace {
using Bytes=std::array<std::uint8_t,32>;
using FillBytes=std::array<std::uint8_t,192>;
constexpr std::size_t kReportOffset=28;
constexpr std::size_t kFillChecksumOffset=FillBytes{}.size()-4;
static_assert(kReportOffset+Grc2FillReportImageV1{}.size()<=kFillChecksumOffset);
constexpr std::uint32_t kMarker=0x434f4d54U;

void put(std::span<std::uint8_t> bytes,std::size_t at,std::uint64_t value,unsigned width)
    noexcept {
  for (unsigned i=0;i<width;++i)
    bytes[at+i]=static_cast<std::uint8_t>(value>>((width-i-1)*8));
}
std::uint64_t get(std::span<const std::uint8_t> bytes,std::size_t at,unsigned width) noexcept {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8U)|bytes[at+i];
  return value;
}
std::uint32_t crc(std::span<const std::uint8_t> bytes,std::size_t size,
                 std::uint32_t running=0xffffffffU) noexcept {
  for (std::size_t at=0;at<size;++at) {
    running^=bytes[at];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^((running&1U)?0xedb88320U:0U);
  }
  return ~running;
}
void hash_u64(std::uint64_t& hash,std::uint64_t value) noexcept {
  for (int shift=56;shift>=0;shift-=8) {
    hash^=static_cast<std::uint8_t>(value>>shift);
    hash*=1099511628211ULL;
  }
}
std::uint64_t binding_hash(const Grc2JournalBindingV1& b) noexcept {
  std::uint64_t hash=14695981039346656037ULL;
  const auto& i=b.identity;
  const auto& p=b.predecessor;
  const auto& g=b.ingress_genesis;
  const auto& s=b.source_authority;
  for (const auto value:{i.partition,i.epoch,i.preload_fingerprint,
       p.file.device,p.file.inode,p.sequence,p.byte_size,
       static_cast<std::uint64_t>(p.prefix_crc32),
       g.stream.tenant_id,g.stream.producer_id,g.stream.partition_key,
       g.stream.epoch,g.file.device,g.file.inode,
       s.manifest_generation,s.manifest_device,s.manifest_inode,
       static_cast<std::uint64_t>(s.manifest_checksum),
       s.registry_device,s.registry_inode,s.registry_byte_size,
       static_cast<std::uint64_t>(s.registry_prefix_crc32),
       s.manifest_path_hash,s.registry_path_hash})
    hash_u64(hash,value);
  return hash;
}
Bytes header(const Grc2JournalBindingV1& binding) noexcept {
  Bytes bytes{};
  bytes[0]='G'; bytes[1]='S'; bytes[2]='W'; bytes[3]='2';
  put(bytes,4,1,4);
  put(bytes,8,bytes.size(),4);
  put(bytes,12,binding_hash(binding),8);
  put(bytes,20,crc(bytes,20),4);
  put(bytes,24,kMarker,4);
  return bytes;
}
Bytes frame(const Grc2IngressCutV1& cut) noexcept {
  Bytes bytes{};
  bytes[0]='G'; bytes[1]='S'; bytes[2]='C'; bytes[3]='2';
  put(bytes,4,cut.sequence,8);
  put(bytes,12,cut.byte_size,8);
  put(bytes,20,cut.prefix_crc32,4);
  put(bytes,24,crc(bytes,24),4);
  put(bytes,28,kMarker,4);
  return bytes;
}
Bytes fill_intent_frame(const Grc2FillIntentV1& intent) noexcept {
  Bytes bytes{};
  bytes[0]='G'; bytes[1]='S'; bytes[2]='F'; bytes[3]='2';
  put(bytes,4,intent.sequence,8);
  put(bytes,12,intent.event_id,8);
  put(bytes,20,intent.oms_command_id,8);
  put(bytes,28,crc(bytes,28),4);
  return bytes;
}
FillBytes fill_report_frame(const Grc2FillIntentV1& intent,
                            const Grc2FillReportImageV1& report) noexcept {
  FillBytes bytes{};
  bytes[0]='G'; bytes[1]='S'; bytes[2]='F'; bytes[3]='3';
  put(bytes,4,intent.sequence,8);
  put(bytes,12,intent.event_id,8);
  put(bytes,20,intent.oms_command_id,8);
  std::copy(report.begin(),report.end(),bytes.begin()+kReportOffset);
  put(bytes,kFillChecksumOffset,crc(bytes,kFillChecksumOffset),4);
  return bytes;
}
bool is_fill_intent(std::span<const std::uint8_t> bytes) noexcept {
  return bytes[0]=='G' && bytes[1]=='S' && bytes[2]=='F' &&
      (bytes[3]=='2' || bytes[3]=='3');
}
bool has_fill_report(std::span<const std::uint8_t> bytes) noexcept {
  return is_fill_intent(bytes) && bytes[3]=='3';
}
bool valid_frame(std::span<const std::uint8_t> bytes) noexcept {
  return bytes[0]=='G' && bytes[1]=='S' && bytes[2]=='C' &&
      bytes[3]=='2' && get(bytes,4,8) && get(bytes,12,8) &&
      get(bytes,24,4)==crc(bytes,24) && get(bytes,28,4)==kMarker;
}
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
bool read_all(int fd,std::span<std::uint8_t> bytes,std::uint64_t offset) noexcept {
  for (std::size_t at=0;at<bytes.size();) {
    const auto count=::pread(fd,bytes.data()+at,bytes.size()-at,
                             static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
std::span<const std::uint8_t> read_record(int fd,FillBytes& storage,
    std::uint64_t offset,std::uint64_t limit) noexcept {
  auto first=std::span(storage).first(Bytes{}.size());
  if (offset>limit || first.size()>limit-offset || !read_all(fd,first,offset))
    return {};
  if (!has_fill_report(first)) return first;
  auto rest=std::span(storage).subspan(first.size());
  if (storage.size()>limit-offset || !read_all(fd,rest,offset+first.size()))
    return {};
  return storage;
}
bool write_all(int fd,std::span<const std::uint8_t> bytes,std::uint64_t offset) noexcept {
  for (std::size_t at=0;at<bytes.size();) {
    const auto count=::pwrite(fd,bytes.data()+at,bytes.size()-at,
                              static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
bool sync_parent(const std::filesystem::path& path) noexcept {
  const auto parent=path.has_parent_path() ? path.parent_path() :
      std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool same_source(const Grc2IngressCutV1& a,
                 const Grc2IngressCutV1& b) noexcept {
  return a.stream.tenant_id==b.stream.tenant_id &&
      a.stream.producer_id==b.stream.producer_id &&
      a.stream.partition_key==b.stream.partition_key &&
      a.stream.epoch==b.stream.epoch &&
      a.file.device==b.file.device && a.file.inode==b.file.inode;
}
} // namespace

std::filesystem::path grc2_source_witness_path_v1(
    const std::filesystem::path& grc1_path) {
  auto path=grc1_path;
  path+=".grs2";
  return path;
}

Grc2SourceWitnessV1::Grc2SourceWitnessV1(
    std::filesystem::path path,Grc2JournalBindingV1 binding,
    Grc2SourceWitnessOpenModeV1 mode)
    :path_(std::move(path)),binding_(binding),
     high_water_(binding.ingress_genesis) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_ ||
      path_.filename().empty() ||
      !valid_grc2_journal_binding(binding_)) return;
  const bool create=mode==Grc2SourceWitnessOpenModeV1::CreateNew;
  descriptor_=::open(path_.c_str(),
      (create ? O_RDWR|O_CREAT|O_EXCL : O_RDWR)|O_NOFOLLOW|O_CLOEXEC,0600);
  if (descriptor_<0) {
    status_=create && errno==EEXIST ?
        Grc2SourceWitnessStatusV1::AlreadyExists :
        !create && errno==ENOENT ? Grc2SourceWitnessStatusV1::Missing :
        Grc2SourceWitnessStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK || errno==EAGAIN ?
        Grc2SourceWitnessStatusV1::WriterBusy :
        Grc2SourceWitnessStatusV1::IoError;
    return;
  }
  struct stat before{},after{};
  if (!same_file(descriptor_,path_,before) || before.st_size<0) {
    status_=Grc2SourceWitnessStatusV1::IoError;
    return;
  }
  if (create) {
    const auto bytes=header(binding_);
    if (before.st_size!=0 || !write_all(descriptor_,bytes,0) ||
        ::fsync(descriptor_)!=0 || !sync_parent(path_) ||
        !same_file(descriptor_,path_,after) ||
        after.st_size!=static_cast<off_t>(bytes.size())) {
      status_=Grc2SourceWitnessStatusV1::IoError;
      return;
    }
    byte_cut_=bytes.size();
    prefix_crc_=crc(bytes,bytes.size());
  } else {
    const auto size=static_cast<std::uint64_t>(before.st_size);
    if (size<Bytes{}.size() || size%Bytes{}.size()) {
      status_=Grc2SourceWitnessStatusV1::Corrupt;
      return;
    }
    Bytes bytes{};
    if (!read_all(descriptor_,bytes,0) || bytes!=header(binding_)) {
      status_=Grc2SourceWitnessStatusV1::BindingMismatch;
      return;
    }
    prefix_crc_=crc(bytes,bytes.size());
    FillBytes storage{};
    for (std::uint64_t offset=bytes.size();offset<size;) {
      const auto record=read_record(descriptor_,storage,offset,size);
      if (record.empty()) {
        status_=Grc2SourceWitnessStatusV1::Corrupt;
        return;
      }
      offset+=record.size();
      prefix_crc_=crc(record,record.size(),~prefix_crc_);
      const auto sequence=get(record,4,8);
      if (is_fill_intent(record)) {
        const Grc2FillIntentV1 intent{sequence,get(record,12,8),get(record,20,8)};
        if (pending_fill_ || sequence<=high_water_.sequence ||
            sequence-high_water_.sequence!=1 || !intent.event_id || !intent.oms_command_id) {
          status_=Grc2SourceWitnessStatusV1::Corrupt;
          return;
        }
        if (has_fill_report(record)) {
          Grc2FillReportImageV1 image{};
          std::copy_n(record.begin()+kReportOffset,image.size(),image.begin());
          if (!std::ranges::equal(record,fill_report_frame(intent,image))) {
            status_=Grc2SourceWitnessStatusV1::Corrupt;
            return;
          }
          pending_report_=image;
        } else if (!std::ranges::equal(record,fill_intent_frame(intent))) {
          status_=Grc2SourceWitnessStatusV1::Corrupt;
          return;
        }
        pending_fill_=intent;
        continue;
      }
      const auto byte_size=get(record,12,8);
      if (!valid_frame(record) || sequence<=high_water_.sequence ||
          byte_size<=high_water_.byte_size ||
          (pending_fill_ && pending_fill_->sequence!=sequence)) {
        status_=Grc2SourceWitnessStatusV1::Corrupt;
        return;
      }
      pending_fill_.reset();
      pending_report_.reset();
      high_water_.sequence=sequence;
      high_water_.byte_size=byte_size;
      high_water_.prefix_crc32=static_cast<std::uint32_t>(get(record,20,4));
    }
    if (::fsync(descriptor_)!=0 || !sync_parent(path_) ||
        !same_file(descriptor_,path_,after) ||
        before.st_size!=after.st_size || !same_times(before,after)) {
      status_=Grc2SourceWitnessStatusV1::IoError;
      return;
    }
    byte_cut_=size;
  }
  durable_file_=after;
  status_=Grc2SourceWitnessStatusV1::Ready;
}

Grc2SourceWitnessV1::~Grc2SourceWitnessV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

bool Grc2SourceWitnessV1::verifies_fill_intents(
    const std::function<bool(const Grc2FillIntentV1&)>& matches) const {
  if (!durable_state_current()) return false;
  FillBytes storage{};
  for (std::uint64_t offset=Bytes{}.size();offset<byte_cut_;) {
    const auto record=read_record(descriptor_,storage,offset,byte_cut_);
    if (record.empty()) return false;
    offset+=record.size();
    if (is_fill_intent(record) &&
        (!matches || !matches({get(record,4,8),get(record,12,8),get(record,20,8)})))
      return false;
  }
  return validates_durable_prefix();
}

bool Grc2SourceWitnessV1::prepare_fill(const Grc2FillIntentV1& intent,
    const Grc2FillReportImageV1& report) noexcept {
  if (!healthy() || !intent.event_id || !intent.oms_command_id ||
      intent.sequence<=high_water_.sequence ||
      intent.sequence-high_water_.sequence!=1) return false;
  if (pending_fill_)
    return *pending_fill_==intent && pending_report_==report && durable_state_current();
  if (!append_frame(fill_report_frame(intent,report))) return false;
  pending_fill_=intent;
  pending_report_=report;
  return true;
}

bool Grc2SourceWitnessV1::append(const Grc2IngressCutV1& cut) noexcept {
  if (!healthy() || !same_source(cut,high_water_) ||
      cut.sequence<=high_water_.sequence || cut.byte_size<=high_water_.byte_size ||
      (pending_fill_ && pending_fill_->sequence!=cut.sequence) ||
      !append_frame(frame(cut))) return false;
  pending_fill_.reset();
  pending_report_.reset();
  high_water_=cut;
  return true;
}

bool Grc2SourceWitnessV1::append_frame(std::span<const std::uint8_t> bytes) noexcept {
  if (byte_cut_>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())-bytes.size()) return false;
  struct stat before{},after{},confirmed{};
  FillBytes storage{};
  const auto observed=std::span(storage).first(bytes.size());
  if (!same_file(descriptor_,path_,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=byte_cut_ ||
      !same_times(before,durable_file_) ||
      !write_all(descriptor_,bytes,byte_cut_) ||
      ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_,after) || after.st_size<0 ||
      static_cast<std::uint64_t>(after.st_size)!=byte_cut_+bytes.size() ||
      !read_all(descriptor_,observed,byte_cut_) || !std::ranges::equal(observed,bytes) ||
      !same_file(descriptor_,path_,confirmed) ||
      confirmed.st_size!=after.st_size || !same_times(confirmed,after)) {
    status_=Grc2SourceWitnessStatusV1::IoError;
    return false;
  }
  byte_cut_+=bytes.size();
  prefix_crc_=crc(bytes,bytes.size(),~prefix_crc_);
  durable_file_=confirmed;
  return true;
}

bool Grc2SourceWitnessV1::durable_state_current() const noexcept {
  struct stat current{};
  return healthy() && same_file(descriptor_,path_,current) &&
      current.st_dev==durable_file_.st_dev && current.st_ino==durable_file_.st_ino &&
      current.st_size==durable_file_.st_size && same_times(current,durable_file_);
}

bool Grc2SourceWitnessV1::validates_durable_prefix() const noexcept {
  if (!durable_state_current()) return false;
  std::array<std::uint8_t,4096> bytes{};
  runtime::JournalCrc32V1 fingerprint;
  for (std::uint64_t offset=0;offset<byte_cut_;) {
    auto block=std::span(bytes).first(static_cast<std::size_t>(
        std::min<std::uint64_t>(bytes.size(),byte_cut_-offset)));
    if (!read_all(descriptor_,block,offset)) return false;
    fingerprint.update(block);
    offset+=block.size();
  }
  return fingerprint.value()==prefix_crc_ && durable_state_current();
}

} // namespace gtrader::trading_sim
