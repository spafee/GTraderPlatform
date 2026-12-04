#include <gtrader/ems/crossing_hold_handoff_v1.hpp>

#include <array>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::ems {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::uint64_t kFieldCount=64;
constexpr std::size_t kFrameSize=4+4+2+2+kFieldCount*8+4+4;
constexpr std::uint32_t kCommit=0x434f4d54;

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8)|bytes[at+static_cast<std::size_t>(i)];
  return value;
}
std::uint32_t crc_update(std::uint32_t value,const std::uint8_t* bytes,
                         std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    value^=bytes[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return value;
}
std::uint32_t crc(const std::uint8_t* bytes,std::size_t size) {
  return ~crc_update(0xffffffffU,bytes,size);
}
std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t value=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    value^=byte;
    value*=1099511628211ULL;
  }
  return value;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto count=::write(fd,bytes.data()+at,bytes.size()-at);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+at,bytes.size()-at,
                             static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool good=::fsync(fd)==0;
  ::close(fd);
  return good;
}
bool valid(const CrossingHoldHandoffPayloadV1& p) {
  if (!p.plan_id || !p.tenant || !p.reservation ||
      (p.route_kind!=1 && p.route_kind!=2) || !p.risk_token ||
      !p.order_id || !p.order_revision || !p.lots ||
      (p.side!=1 && p.side!=2) ||
      std::bit_cast<std::int64_t>(p.price_ticks)<=0 ||
      !p.venue_session || !p.account || !p.venue || !p.instrument ||
      p.route_owner[4]!=p.route_kind) return false;
  for (const auto value:p.external_stream) if (!value) return false;
  for (const auto value:p.route_owner) if (!value) return false;
  for (const auto& cut:p.cuts) {
    for (std::size_t i=0;i<4;++i) if (!cut[i]) return false;
    if (cut[4]>UINT32_MAX) return false;
  }
  return true;
}
Bytes encode(const CrossingHoldHandoffPayloadV1& p) {
  Bytes bytes{'C','H','H','1'};
  put(bytes,kFrameSize,4); put(bytes,1,2); put(bytes,kFieldCount,2);
  put(bytes,p.plan_id,8); put(bytes,p.tenant,8);
  put(bytes,p.reservation,8); put(bytes,p.route_kind,8);
  put(bytes,p.risk_token,8);
  put(bytes,p.order_id,8); put(bytes,p.order_revision,8);
  put(bytes,p.lots,8); put(bytes,p.side,8); put(bytes,p.price_ticks,8);
  put(bytes,p.venue_session,8); put(bytes,p.account,8);
  put(bytes,p.venue,8); put(bytes,p.instrument,8);
  for (const auto value:p.external_stream) put(bytes,value,8);
  for (const auto& cut:p.cuts)
    for (const auto value:cut) put(bytes,value,8);
  for (const auto value:p.route_owner) put(bytes,value,8);
  put(bytes,crc(bytes.data(),bytes.size()),4);
  put(bytes,kCommit,4);
  return bytes;
}
std::optional<CrossingHoldHandoffPayloadV1> decode(const Bytes& bytes) {
  if (bytes.size()!=kFrameSize || bytes[0]!='C' || bytes[1]!='H' ||
      bytes[2]!='H' || bytes[3]!='1' || get(bytes,4,4)!=kFrameSize ||
      get(bytes,8,2)!=1 || get(bytes,10,2)!=kFieldCount ||
      get(bytes,kFrameSize-4,4)!=kCommit ||
      get(bytes,kFrameSize-8,4)!=crc(bytes.data(),kFrameSize-8))
    return std::nullopt;
  std::size_t at=12;
  const auto next=[&] { const auto value=get(bytes,at,8); at+=8; return value; };
  CrossingHoldHandoffPayloadV1 p{};
  p.plan_id=next(); p.tenant=next(); p.reservation=next();
  p.route_kind=next(); p.risk_token=next();
  p.order_id=next(); p.order_revision=next(); p.lots=next();
  p.side=next(); p.price_ticks=next(); p.venue_session=next();
  p.account=next(); p.venue=next(); p.instrument=next();
  for (auto& value:p.external_stream) value=next();
  for (auto& cut:p.cuts)
    for (auto& value:cut) value=next();
  for (auto& value:p.route_owner) value=next();
  return valid(p) ? std::optional{p} : std::nullopt;
}
using ReadResult=std::pair<CrossingHoldHandoffPayloadV1,
                           CrossingHoldHandoffWitnessV1>;
std::optional<ReadResult> read_file(const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  const bool started=same_file(fd,path) && ::fstat(fd,&before)==0 &&
      before.st_size==static_cast<off_t>(kFrameSize);
  Bytes bytes(kFrameSize);
  Bytes second(kFrameSize);
  const bool read=started && read_all(fd,bytes) &&
      read_all(fd,second) && bytes==second;
  const bool retained=read && ::fstat(fd,&after)==0 &&
      after.st_size==before.st_size && same_file(fd,path);
  ::close(fd);
  if (!retained) return std::nullopt;
  const auto payload=decode(bytes);
  if (!payload) return std::nullopt;
  return ReadResult{*payload,{path_hash(path),
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),kFrameSize,
      crc(bytes.data(),bytes.size())}};
}
} // namespace

std::optional<std::array<std::uint64_t,5>>
CrossingHoldHandoffV1::capture_file_cut(
    const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  bool good=same_file(fd,path) && ::fstat(fd,&before)==0 &&
      before.st_size>=0;
  const auto length=good ? static_cast<std::uint64_t>(before.st_size) : 0;
  std::array<std::uint8_t,4096> block{};
  std::uint32_t value=0xffffffffU;
  std::uint64_t at{};
  while (good && at<length) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),length-at));
    const auto count=::pread(fd,block.data(),wanted,static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { good=false; break; }
    value=crc_update(value,block.data(),static_cast<std::size_t>(count));
    at+=static_cast<std::uint64_t>(count);
  }
  good=good && ::fstat(fd,&after)==0 && after.st_size==before.st_size &&
      same_file(fd,path);
  ::close(fd);
  if (!good) return std::nullopt;
  return std::array<std::uint64_t,5>{path_hash(path),
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),length,~value};
}

bool CrossingHoldHandoffV1::verify_file_prefix(
    const std::filesystem::path& path,
    const std::array<std::uint64_t,5>& cut) {
  if (path_hash(path)!=cut[0] || !cut[1] || !cut[2] ||
      cut[4]>UINT32_MAX) return false;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat info{};
  bool good=same_file(fd,path) && ::fstat(fd,&info)==0 && info.st_size>=0 &&
      static_cast<std::uint64_t>(info.st_dev)==cut[1] &&
      static_cast<std::uint64_t>(info.st_ino)==cut[2] &&
      static_cast<std::uint64_t>(info.st_size)>=cut[3];
  std::array<std::uint8_t,4096> block{};
  std::uint32_t value=0xffffffffU;
  std::uint64_t at{};
  while (good && at<cut[3]) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),cut[3]-at));
    const auto count=::pread(fd,block.data(),wanted,static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { good=false; break; }
    value=crc_update(value,block.data(),static_cast<std::size_t>(count));
    at+=static_cast<std::uint64_t>(count);
  }
  good=good && ~value==cut[4] && same_file(fd,path);
  ::close(fd);
  return good;
}

std::filesystem::path crossing_hold_handoff_path_v1(
    const std::filesystem::path& gro1_path,std::uint64_t plan_id) {
  return std::filesystem::path(gro1_path.string()+".crossing-"+
                               std::to_string(plan_id)+".chh1");
}

std::optional<CrossingHoldHandoffWitnessV1>
CrossingHoldHandoffV1::publish(const std::filesystem::path& path,
    const CrossingHoldHandoffPayloadV1& payload) {
  if (!valid(payload)) return std::nullopt;
  const auto bytes=encode(payload);
  const int fd=::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,
                      0600);
  if (fd<0) {
    if (errno!=EEXIST) return std::nullopt;
    const auto existing=read_file(path);
    return existing && existing->first==payload
        ? std::optional{existing->second} : std::nullopt;
  }
  const bool written=same_file(fd,path) && write_all(fd,bytes) &&
      ::fsync(fd)==0 && same_file(fd,path);
  ::close(fd);
  if (!written || !sync_parent(path)) return std::nullopt;
  const auto current=read_file(path);
  return current && current->first==payload
      ? std::optional{current->second} : std::nullopt;
}

std::optional<CrossingHoldHandoffPayloadV1>
CrossingHoldHandoffV1::read(const std::filesystem::path& path,
    const CrossingHoldHandoffWitnessV1& witness) {
  const auto current=read_file(path);
  return current && current->second==witness
      ? std::optional{current->first} : std::nullopt;
}

} // namespace gtrader::ems
