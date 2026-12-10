#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::execution_flow {
namespace {
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kFixedSize=44;
constexpr std::size_t kTrailerSize=8;
constexpr std::size_t kMaximumPath=4096;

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
std::uint16_t get_u16(const std::vector<std::uint8_t>& in,std::size_t at) {
  return static_cast<std::uint16_t>((in[at]<<8)|in[at+1]);
}
std::uint32_t get_u32(const std::vector<std::uint8_t>& in,std::size_t at) {
  std::uint32_t value{};
  for (std::size_t i=0;i<4;++i) value=(value<<8)|in[at+i];
  return value;
}
std::uint64_t get_u64(const std::vector<std::uint8_t>& in,std::size_t at) {
  std::uint64_t value{};
  for (std::size_t i=0;i<8;++i) value=(value<<8)|in[at+i];
  return value;
}
std::uint32_t crc32(const std::uint8_t* bytes,std::size_t size) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    crc^=bytes[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  return ~crc;
}
std::uint32_t crc32_update(std::uint32_t state,
                           const std::uint8_t* bytes,std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    state^=bytes[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(state&1U);
      state=(state>>1U)^(0xedb88320U&mask);
    }
  }
  return state;
}
struct FileStamp {
  dev_t device{};
  ino_t inode{};
  off_t size{};
  timespec mtime{};
  timespec ctime{};
  bool operator==(const FileStamp& other) const {
    return device==other.device && inode==other.inode && size==other.size &&
        mtime.tv_sec==other.mtime.tv_sec &&
        mtime.tv_nsec==other.mtime.tv_nsec &&
        ctime.tv_sec==other.ctime.tv_sec &&
        ctime.tv_nsec==other.ctime.tv_nsec;
  }
};
std::optional<FileStamp> file_stamp(const struct stat& info) {
  if (!S_ISREG(info.st_mode) || info.st_size<0) return std::nullopt;
  FileStamp stamp{};
  stamp.device=info.st_dev;
  stamp.inode=info.st_ino;
  stamp.size=info.st_size;
#if defined(__APPLE__)
  stamp.mtime=info.st_mtimespec;
  stamp.ctime=info.st_ctimespec;
#else
  stamp.mtime=info.st_mtim;
  stamp.ctime=info.st_ctim;
#endif
  return stamp;
}
std::optional<LegacyPairQuarantineFileCutV1> file_cut_for_path(
    int descriptor,const std::filesystem::path& path) {
  struct stat before{},named_before{},after{},named_after{};
  if (::fstat(descriptor,&before)!=0 || ::lstat(path.c_str(),&named_before)!=0)
    return std::nullopt;
  const auto opened_stamp=file_stamp(before);
  const auto named_stamp=file_stamp(named_before);
  if (!opened_stamp || !named_stamp ||
      opened_stamp->device!=named_stamp->device ||
      opened_stamp->inode!=named_stamp->inode) return std::nullopt;
  std::uint32_t state=0xffffffffU;
  std::array<std::uint8_t,4096> buffer{};
  std::uint64_t offset{};
  const auto size=static_cast<std::uint64_t>(opened_stamp->size);
  while (offset<size) {
    const auto count=static_cast<std::size_t>(std::min<std::uint64_t>(
        buffer.size(),size-offset));
    std::size_t consumed{};
    while (consumed<count) {
      const auto read=::pread(descriptor,buffer.data()+consumed,
          count-consumed,static_cast<off_t>(offset+consumed));
      if (read<0 && errno==EINTR) continue;
      if (read<=0) return std::nullopt;
      consumed+=static_cast<std::size_t>(read);
    }
    state=crc32_update(state,buffer.data(),count);
    offset+=count;
  }
  if (::fstat(descriptor,&after)!=0 || ::lstat(path.c_str(),&named_after)!=0)
    return std::nullopt;
  const auto after_stamp=file_stamp(after);
  const auto named_after_stamp=file_stamp(named_after);
  if (!after_stamp || !named_after_stamp ||
      *opened_stamp!=*after_stamp || *opened_stamp!=*named_after_stamp)
    return std::nullopt;
  return LegacyPairQuarantineFileCutV1{
      static_cast<std::uint64_t>(opened_stamp->device),
      static_cast<std::uint64_t>(opened_stamp->inode),size,~state,
      static_cast<std::int64_t>(opened_stamp->mtime.tv_sec),
      static_cast<std::int64_t>(opened_stamp->mtime.tv_nsec),
      static_cast<std::int64_t>(opened_stamp->ctime.tv_sec),
      static_cast<std::int64_t>(opened_stamp->ctime.tv_nsec)};
}
bool read_exact(int fd,std::uint64_t offset,std::vector<std::uint8_t>& bytes) {
  std::size_t read{};
  while (read<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+read,bytes.size()-read,
        static_cast<off_t>(offset+read));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    read+=static_cast<std::size_t>(count);
  }
  return true;
}
bool write_all(int fd,const std::vector<std::uint8_t>& bytes) {
  std::size_t written{};
  while (written<bytes.size()) {
    const auto count=::write(fd,bytes.data()+written,bytes.size()-written);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    written+=static_cast<std::size_t>(count);
  }
  return true;
}
std::optional<LegacyPairQuarantineEntryV1> inspect_file(
    const std::filesystem::path& input) {
  std::error_code error;
  const auto path=std::filesystem::absolute(input,error).lexically_normal();
  if (error) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  if (fd<0) return std::nullopt;
  struct stat opened{},named{};
  if (::fstat(fd,&opened)!=0 || ::lstat(path.c_str(),&named)!=0) {
    ::close(fd);
    return std::nullopt;
  }
  const auto opened_stamp=file_stamp(opened);
  const auto named_stamp_before=file_stamp(named);
  if (!opened_stamp || !named_stamp_before ||
      opened_stamp->device!=named_stamp_before->device ||
      opened_stamp->inode!=named_stamp_before->inode || opened.st_size<20) {
    ::close(fd);
    return std::nullopt;
  }
  const auto size=static_cast<std::uint64_t>(opened.st_size);
  if (size>1024*1024) { ::close(fd); return std::nullopt; }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  struct stat after{};
  const auto initial_stamp=opened_stamp;
  const bool read_ok=read_exact(fd,0,bytes) && ::fstat(fd,&after)==0 &&
      ::lstat(path.c_str(),&named)==0;
  const auto after_stamp=read_ok?file_stamp(after):std::nullopt;
  const auto named_stamp=read_ok?file_stamp(named):std::nullopt;
  const bool okay=read_ok && initial_stamp && after_stamp && named_stamp &&
      *initial_stamp==*after_stamp && *initial_stamp==*named_stamp;
  ::close(fd);
  if (!okay || bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='B' ||
      bytes[3]!='1' || bytes[8]!=0 ||
      (bytes[9]!=1 && bytes[9]!=2)) return std::nullopt;
  const auto version=bytes[9];
  const auto record_size=12+(version==1 ? 34U : 36U)*8+8;
  if (size<record_size || size>2*record_size || size%record_size!=0)
    return std::nullopt;
  const auto valid_record=[&](std::size_t offset,std::uint16_t expected_kind) {
    const auto frame_size=static_cast<std::size_t>(get_u32(bytes,offset+4));
    if (frame_size!=record_size || get_u16(bytes,offset+8)!=version ||
        get_u16(bytes,offset+10)!=expected_kind ||
        get_u32(bytes,offset+frame_size-4)!=0x434f4d54U ||
        get_u32(bytes,offset+frame_size-8)!=
            crc32(bytes.data()+offset,frame_size-8)) return false;
    if (expected_kind==2) {
      if (get_u64(bytes,offset+12)!=get_u64(bytes,12+33*8)) return false;
      for (std::size_t i=1;i<(version==1 ? 34U : 36U);++i)
        if (get_u64(bytes,offset+12+i*8)!=0) return false;
    }
    return true;
  };
  if (!valid_record(0,1) ||
      (size==2*record_size && !valid_record(record_size,2)))
    return std::nullopt;
  return LegacyPairQuarantineEntryV1{path,
      static_cast<std::uint64_t>(opened.st_dev),
      static_cast<std::uint64_t>(opened.st_ino),size,
      crc32(bytes.data(),bytes.size()),version,
      LegacyPairDispositionV1::NeedsReconciliation};
}
std::vector<std::uint8_t> encode(
    const LegacyPairQuarantineEntryV1& entry) {
  const auto path=entry.original_path.string();
  std::vector<std::uint8_t> out{'L','P','Q','1'};
  put_u32(out,static_cast<std::uint32_t>(kFixedSize+path.size()+kTrailerSize));
  put_u16(out,1);
  put_u16(out,1);
  put_u64(out,entry.device);
  put_u64(out,entry.inode);
  put_u64(out,entry.byte_size);
  put_u32(out,entry.crc32);
  put_u32(out,static_cast<std::uint32_t>(path.size()));
  out.insert(out.end(),path.begin(),path.end());
  put_u32(out,crc32(out.data(),out.size()));
  put_u32(out,kMarker);
  return out;
}
bool same(const LegacyPairQuarantineEntryV1& a,
          const LegacyPairQuarantineEntryV1& b) {
  return a.original_path==b.original_path && a.device==b.device &&
      a.inode==b.inode && a.byte_size==b.byte_size && a.crc32==b.crc32;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path()?path.parent_path():
      std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}

std::optional<std::vector<LegacyPairQuarantineEntryV1>>
read_inventory_entries(int descriptor,std::uint64_t byte_size) {
  std::uint64_t cursor{};
  std::set<std::filesystem::path> seen_paths;
  std::vector<LegacyPairQuarantineEntryV1> recovered_entries;
  while (cursor<byte_size) {
    std::vector<std::uint8_t> header(8);
    if (byte_size-cursor<header.size() ||
        !read_exact(descriptor,cursor,header) || header[0]!='L' ||
        header[1]!='P' || header[2]!='Q' || header[3]!='1') return std::nullopt;
    const auto length=get_u32(header,4);
    if (length<kFixedSize+kTrailerSize ||
        length>kFixedSize+kMaximumPath+kTrailerSize ||
        length>byte_size-cursor) return std::nullopt;
    std::vector<std::uint8_t> frame(length);
    if (!read_exact(descriptor,cursor,frame) || get_u16(frame,8)!=1 ||
        get_u16(frame,10)!=1 || get_u32(frame,length-4)!=kMarker ||
        get_u32(frame,length-8)!=crc32(frame.data(),length-8)) return std::nullopt;
    const auto path_size=get_u32(frame,40);
    if (path_size>kMaximumPath ||
        length!=kFixedSize+path_size+kTrailerSize) return std::nullopt;
    const std::string encoded_path(frame.begin()+44,
                                  frame.begin()+44+path_size);
    const std::filesystem::path source_path(encoded_path);
    if (!source_path.is_absolute() ||
        source_path.lexically_normal()!=source_path ||
        source_path.string()!=encoded_path) return std::nullopt;
    LegacyPairQuarantineEntryV1 entry{source_path,get_u64(frame,12),
        get_u64(frame,20),get_u64(frame,28),get_u32(frame,36)};
    if (!seen_paths.insert(entry.original_path).second) return std::nullopt;
    const auto current=inspect_file(entry.original_path);
    if (!current || !same(entry,*current)) return std::nullopt;
    DurablePairRecovery pair(entry.original_path,std::nullopt,
        PairOpenMode::InspectExistingReadOnly);
    if (!pair.healthy() || pair.route_binding()) return std::nullopt;
    entry.pair_version=pair.version();
    entry.disposition=LegacyPairDispositionV1::NeedsReconciliation;
    recovered_entries.push_back(std::move(entry));
    cursor+=length;
  }
  return recovered_entries;
}
} // namespace

LegacyPairQuarantineReaderV1::LegacyPairQuarantineReaderV1(
    std::filesystem::path path):path_(std::move(path)) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_) return;
  descriptor_=::open(path_.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  if (descriptor_<0) return;
  if (::flock(descriptor_,LOCK_SH|LOCK_NB)!=0) {
    ::close(descriptor_); descriptor_=-1; return;
  }
  recover();
}
LegacyPairQuarantineReaderV1::~LegacyPairQuarantineReaderV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void LegacyPairQuarantineReaderV1::recover() {
  const auto initial=file_cut_for_path(descriptor_,path_);
  if (!initial) return;
  auto entries=read_inventory_entries(descriptor_,initial->byte_size);
  if (!entries) return;
  entries_=std::move(*entries);
  file_cut_=initial;
  healthy_=still_valid();
  if (!healthy_) {
    entries_.clear();
    file_cut_.reset();
  }
}
bool LegacyPairQuarantineReaderV1::still_valid() const {
  if (!healthy_ && !file_cut_) return false;
  if (descriptor_<0 || !file_cut_ ||
      file_cut_for_path(descriptor_,path_)!=file_cut_) return false;
  for (const auto& entry:entries_) {
    const auto current=inspect_file(entry.original_path);
    if (!current || !same(entry,*current)) return false;
    DurablePairRecovery pair(entry.original_path,std::nullopt,
        PairOpenMode::InspectExistingReadOnly);
    if (!pair.healthy() || pair.route_binding()) return false;
  }
  return true;
}

LegacyPairQuarantineV1::LegacyPairQuarantineV1(
    std::filesystem::path path,
    std::function<void()> after_append_sync_for_test,
    std::function<void()> before_decision_for_test)
    :path_(std::move(path)),
     after_append_sync_for_test_(std::move(after_append_sync_for_test)),
     before_decision_for_test_(std::move(before_decision_for_test)) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_) return;
  descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
  if (descriptor_<0) return;
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    ::close(descriptor_); descriptor_=-1; return;
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || !S_ISREG(info.st_mode) ||
      !same_file(descriptor_,path_)) return;
  if (info.st_size==0 && !sync_parent(path_)) return;
  recover();
}
LegacyPairQuarantineV1::~LegacyPairQuarantineV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void LegacyPairQuarantineV1::recover() {
  const auto initial=file_cut_for_path(descriptor_,path_);
  if (!initial) return;
  auto entries=read_inventory_entries(descriptor_,initial->byte_size);
  if (!entries || file_cut_for_path(descriptor_,path_)!=initial) return;
  entries_=std::move(*entries);
  healthy_=true;
}
LegacyPairQuarantineStatusV1 LegacyPairQuarantineV1::quarantine(
    const std::filesystem::path& legacy_pair_path) {
  if (!healthy_ || descriptor_<0)
    return LegacyPairQuarantineStatusV1::IoError;
  const auto inventory_cut=file_cut_for_path(descriptor_,path_);
  const auto recorded=inventory_cut
      ? read_inventory_entries(descriptor_,inventory_cut->byte_size)
      : std::nullopt;
  if (!recorded || recorded->size()!=entries_.size() ||
      !std::equal(recorded->begin(),recorded->end(),entries_.begin(),same) ||
      file_cut_for_path(descriptor_,path_)!=inventory_cut) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IoError;
  }
  const auto entry=inspect_file(legacy_pair_path);
  if (!entry) return LegacyPairQuarantineStatusV1::InvalidLegacyPair;
  DurablePairRecovery pair(entry->original_path,std::nullopt,
      PairOpenMode::InspectExistingReadOnly);
  if (!pair.healthy() || pair.route_binding())
    return LegacyPairQuarantineStatusV1::InvalidLegacyPair;
  const auto confirmed=inspect_file(entry->original_path);
  if (!confirmed || !same(*entry,*confirmed))
    return LegacyPairQuarantineStatusV1::IdentityChanged;
  const auto existing=std::find_if(entries_.begin(),entries_.end(),
      [&](const auto& item) {
        return item.original_path==entry->original_path;
      });
  if (before_decision_for_test_) {
    try {
      before_decision_for_test_();
    } catch (...) {
      healthy_=false;
      return LegacyPairQuarantineStatusV1::IoError;
    }
  }
  for (const auto& retained:entries_) {
    if (retained.original_path==entry->original_path) continue;
    const auto current=inspect_file(retained.original_path);
    if (!current || !same(retained,*current)) {
      healthy_=false;
      return LegacyPairQuarantineStatusV1::IoError;
    }
  }
  if (file_cut_for_path(descriptor_,path_)!=inventory_cut) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IoError;
  }
  const auto current=inspect_file(entry->original_path);
  if (!current || !same(*entry,*current)) {
    if (existing!=entries_.end()) healthy_=false;
    return LegacyPairQuarantineStatusV1::IdentityChanged;
  }
  if (existing!=entries_.end())
    return same(*existing,*entry) ? LegacyPairQuarantineStatusV1::Replay
                                  : LegacyPairQuarantineStatusV1::IdentityChanged;
  const auto bytes=encode(*entry);
  const auto end=::lseek(descriptor_,0,SEEK_END);
  if (end<0 || static_cast<std::uint64_t>(end)!=inventory_cut->byte_size ||
      !same_file(descriptor_,path_)) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IoError;
  }
  if (!write_all(descriptor_,bytes) || ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_) || !sync_parent(path_) ||
      !same_file(descriptor_,path_)) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IoError;
  }
  if (after_append_sync_for_test_) {
    try {
      after_append_sync_for_test_();
    } catch (...) {
      healthy_=false;
      return LegacyPairQuarantineStatusV1::IoError;
    }
  }
  const auto persisted_source=inspect_file(entry->original_path);
  if (!persisted_source || !same(*entry,*persisted_source)) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IdentityChanged;
  }
  const auto appended_cut=file_cut_for_path(descriptor_,path_);
  const auto appended=appended_cut &&
      appended_cut->byte_size>=inventory_cut->byte_size &&
      appended_cut->byte_size-inventory_cut->byte_size==bytes.size()
      ? read_inventory_entries(descriptor_,appended_cut->byte_size)
      : std::nullopt;
  if (!appended || appended->size()!=entries_.size()+1 ||
      !std::equal(entries_.begin(),entries_.end(),appended->begin(),same) ||
      !same(appended->back(),*entry) ||
      file_cut_for_path(descriptor_,path_)!=appended_cut) {
    healthy_=false;
    return LegacyPairQuarantineStatusV1::IoError;
  }
  entries_.push_back(*entry);
  return LegacyPairQuarantineStatusV1::Appended;
}

} // namespace gtrader::execution_flow
