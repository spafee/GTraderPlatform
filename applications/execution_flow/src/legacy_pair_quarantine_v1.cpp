#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

#include <array>
#include <cerrno>
#include <fcntl.h>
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
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return std::nullopt;
  struct stat opened{},named{};
  if (::fstat(fd,&opened)!=0 || ::lstat(path.c_str(),&named)!=0 ||
      !S_ISREG(opened.st_mode) || !S_ISREG(named.st_mode) ||
      opened.st_dev!=named.st_dev || opened.st_ino!=named.st_ino ||
      opened.st_size<20) {
    ::close(fd);
    return std::nullopt;
  }
  const auto size=static_cast<std::uint64_t>(opened.st_size);
  if (size>1024*1024) { ::close(fd); return std::nullopt; }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  struct stat after{};
  const bool okay=read_exact(fd,0,bytes) && ::fstat(fd,&after)==0 &&
      ::lstat(path.c_str(),&named)==0 && after.st_dev==opened.st_dev &&
      after.st_ino==opened.st_ino && after.st_size==opened.st_size &&
      named.st_dev==opened.st_dev && named.st_ino==opened.st_ino;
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
      crc32(bytes.data(),bytes.size())};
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
} // namespace

LegacyPairQuarantineV1::LegacyPairQuarantineV1(
    std::filesystem::path path,
    std::function<void()> after_append_sync_for_test)
    :path_(std::move(path)),
     after_append_sync_for_test_(std::move(after_append_sync_for_test)) {
  descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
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
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0) return;
  std::uint64_t cursor{};
  while (cursor<static_cast<std::uint64_t>(info.st_size)) {
    std::vector<std::uint8_t> header(8);
    if (static_cast<std::uint64_t>(info.st_size)-cursor<header.size() ||
        !read_exact(descriptor_,cursor,header) || header[0]!='L' ||
        header[1]!='P' || header[2]!='Q' || header[3]!='1' ||
        get_u32(header,4)<kFixedSize+kTrailerSize) return;
    const auto length=get_u32(header,4);
    if (length<kFixedSize+kTrailerSize ||
        length>kFixedSize+kMaximumPath+kTrailerSize ||
        length>static_cast<std::uint64_t>(info.st_size)-cursor) return;
    std::vector<std::uint8_t> frame(length);
    if (!read_exact(descriptor_,cursor,frame) || get_u16(frame,8)!=1 ||
        get_u16(frame,10)!=1 || get_u32(frame,length-4)!=kMarker ||
        get_u32(frame,length-8)!=crc32(frame.data(),length-8)) return;
    const auto path_size=get_u32(frame,40);
    if (path_size>kMaximumPath || length!=kFixedSize+path_size+kTrailerSize)
      return;
    const std::string path(frame.begin()+44,frame.begin()+44+path_size);
    LegacyPairQuarantineEntryV1 entry{path,get_u64(frame,12),
        get_u64(frame,20),get_u64(frame,28),get_u32(frame,36)};
    const auto current=inspect_file(entry.original_path);
    if (!current || !same(entry,*current)) return;
    DurablePairRecovery pair(entry.original_path,std::nullopt,
        PairOpenMode::RecoverExisting);
    if (!pair.healthy() || pair.route_binding()) return;
    if (entries_.empty() || !same(entries_.back(),entry))
      entries_.push_back(std::move(entry));
    cursor+=length;
  }
  healthy_=true;
}
LegacyPairQuarantineStatusV1 LegacyPairQuarantineV1::quarantine(
    const std::filesystem::path& legacy_pair_path) {
  if (!healthy_ || descriptor_<0)
    return LegacyPairQuarantineStatusV1::IoError;
  const auto entry=inspect_file(legacy_pair_path);
  if (!entry) return LegacyPairQuarantineStatusV1::InvalidLegacyPair;
  DurablePairRecovery pair(entry->original_path,std::nullopt,
      PairOpenMode::RecoverExisting);
  if (!pair.healthy() || pair.route_binding())
    return LegacyPairQuarantineStatusV1::InvalidLegacyPair;
  const auto confirmed=inspect_file(entry->original_path);
  if (!confirmed || !same(*entry,*confirmed))
    return LegacyPairQuarantineStatusV1::IdentityChanged;
  const auto existing=std::find_if(entries_.begin(),entries_.end(),
      [&](const auto& item) {
        return item.original_path==entry->original_path;
      });
  if (existing!=entries_.end())
    return same(*existing,*entry) ? LegacyPairQuarantineStatusV1::Replay
                                  : LegacyPairQuarantineStatusV1::IdentityChanged;
  const auto bytes=encode(*entry);
  if (!same_file(descriptor_,path_) || ::lseek(descriptor_,0,SEEK_END)<0)
    return LegacyPairQuarantineStatusV1::IoError;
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
  entries_.push_back(*entry);
  return LegacyPairQuarantineStatusV1::Appended;
}

} // namespace gtrader::execution_flow
