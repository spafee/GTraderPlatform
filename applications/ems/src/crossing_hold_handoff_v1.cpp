#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

#include <array>
#include <algorithm>
#include <atomic>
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
constexpr std::uint64_t kMigrationFields=11;
constexpr std::size_t kMaxPath=4096;
constexpr std::size_t kMigrationFixed=kFrameSize+kMigrationFields*8+4;
constexpr std::size_t kMaxFrameSize=kMigrationFixed+2*kMaxPath;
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
bool valid_cut(const std::array<std::uint64_t,5>& cut) {
  return std::all_of(cut.begin(),cut.begin()+4,[](auto value) { return value!=0; }) &&
      cut[4]<=UINT32_MAX;
}
bool valid_migration_path(const std::filesystem::path& path,
    const std::array<std::uint64_t,5>& cut) {
  return path.is_absolute() && path.lexically_normal()==path &&
      path.native().size()<=kMaxPath && path.native().find('\0')==std::string::npos &&
      valid_cut(cut) && path_hash(path)==cut[0];
}
bool valid_migration(const CrossingMigrationHandoffV1& migration) {
  return (migration.pair_version==1 || migration.pair_version==2) &&
      migration.inventory_path!=migration.record_path &&
      valid_migration_path(migration.inventory_path,migration.inventory_cut) &&
      valid_migration_path(migration.record_path,migration.record_cut);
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
  if (!std::all_of(p.cuts.begin(),p.cuts.end(),valid_cut)) return false;
  return !p.migration || (valid_migration(*p.migration) &&
      (p.cuts[6]==p.cuts[7])==(p.migration->pair_version==1));
}
Bytes encode(const CrossingHoldHandoffPayloadV1& p) {
  Bytes bytes{'C','H','H','1'};
  const auto size=p.migration ? kMigrationFixed+p.migration->inventory_path.native().size()+
      p.migration->record_path.native().size() : kFrameSize;
  put(bytes,size,4); put(bytes,p.migration ? 2 : 1,2);
  put(bytes,kFieldCount+(p.migration ? kMigrationFields : 0),2);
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
  if (p.migration) {
    const auto& migration=*p.migration;
    put(bytes,migration.pair_version,8);
    for (const auto& cut:{migration.inventory_cut,migration.record_cut})
      for (const auto value:cut) put(bytes,value,8);
    for (const auto* path:{&migration.inventory_path,&migration.record_path}) {
      const auto& name=path->native();
      put(bytes,name.size(),2);
      bytes.insert(bytes.end(),name.begin(),name.end());
    }
  }
  put(bytes,crc(bytes.data(),bytes.size()),4);
  put(bytes,kCommit,4);
  return bytes;
}
std::optional<CrossingHoldHandoffPayloadV1> decode(const Bytes& bytes) {
  const auto size=bytes.size();
  if (size<kFrameSize || size>kMaxFrameSize || bytes[0]!='C' || bytes[1]!='H' ||
      bytes[2]!='H' || bytes[3]!='1' || get(bytes,4,4)!=size ||
      get(bytes,size-4,4)!=kCommit ||
      get(bytes,size-8,4)!=crc(bytes.data(),size-8))
    return std::nullopt;
  const auto version=get(bytes,8,2);
  if (version==1 ? size!=kFrameSize || get(bytes,10,2)!=kFieldCount :
      version!=2 || size<kMigrationFixed+2 ||
        get(bytes,10,2)!=kFieldCount+kMigrationFields)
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
  if (version==2) {
    auto& migration=p.migration.emplace();
    const auto pair_version=next();
    if (pair_version!=1 && pair_version!=2) return std::nullopt;
    migration.pair_version=static_cast<std::uint16_t>(pair_version);
    for (auto* cut:{&migration.inventory_cut,&migration.record_cut})
      for (auto& value:*cut) value=next();
    const auto end=size-8;
    for (auto* path:{&migration.inventory_path,&migration.record_path}) {
      if (end-at<2) return std::nullopt;
      const auto length=get(bytes,at,2);
      at+=2;
      if (!length || length>kMaxPath || length>end-at) return std::nullopt;
      *path=std::string(bytes.begin()+at,bytes.begin()+at+length);
      at+=length;
    }
    if (at!=end) return std::nullopt;
  }
  return valid(p) ? std::optional{p} : std::nullopt;
}
using ReadResult=std::pair<CrossingHoldHandoffPayloadV1,
                           CrossingHoldHandoffWitnessV1>;
std::optional<ReadResult> read_file(const std::filesystem::path& path,
    bool confirm_durability=false) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  const bool started=same_file(fd,path) && ::fstat(fd,&before)==0 &&
      before.st_size>=static_cast<off_t>(kFrameSize) &&
      before.st_size<=static_cast<off_t>(kMaxFrameSize);
  const auto size=started ? static_cast<std::size_t>(before.st_size) : 0;
  Bytes bytes(size);
  Bytes second(size);
  const bool read=started && read_all(fd,bytes) &&
      (!confirm_durability || (::fsync(fd)==0 && sync_parent(path))) &&
      read_all(fd,second) && bytes==second;
  const bool retained=read && ::fstat(fd,&after)==0 &&
      after.st_size==before.st_size && same_file(fd,path);
  ::close(fd);
  if (!retained) return std::nullopt;
  const auto payload=decode(bytes);
  if (!payload) return std::nullopt;
  return ReadResult{*payload,{path_hash(path),
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),size,
      crc(bytes.data(),bytes.size())}};
}
} // namespace

std::optional<std::array<std::uint64_t,5>>
CrossingHoldHandoffV1::capture_file_cut(
    const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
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
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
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

bool CrossingHoldHandoffV1::verify_migration(const CrossingMigrationHandoffV1& migration) {
  if (!valid_migration(migration)) return false;
  const execution_flow::LegacyPairQuarantineReaderV1 inventory(migration.inventory_path);
  return inventory.healthy() &&
      verify_file_prefix(migration.inventory_path,migration.inventory_cut) &&
      capture_file_cut(migration.record_path)==migration.record_cut &&
      inventory.still_valid();
}

bool CrossingHoldHandoffV1::matches_request(
    const CrossingHoldHandoffPayloadV1& retained,
    const CrossingHoldHandoffPayloadV1& request) {
  if (!retained.migration || !request.migration) return retained==request;
  auto current=request;
  current.migration->inventory_cut=retained.migration->inventory_cut;
  return current==retained && verify_migration(*retained.migration);
}

std::filesystem::path crossing_hold_handoff_path_v1(
    const std::filesystem::path& gro1_path,std::uint64_t plan_id) {
  return std::filesystem::path(gro1_path.string()+".crossing-"+
                               std::to_string(plan_id)+".chh1");
}

std::optional<CrossingHoldHandoffWitnessV1>
CrossingHoldHandoffV1::publish(const std::filesystem::path& path,
    const CrossingHoldHandoffPayloadV1& payload) {
  if (!valid(payload) || (payload.migration && !verify_migration(*payload.migration)))
    return std::nullopt;
  const auto recover=[&]() -> std::optional<CrossingHoldHandoffWitnessV1> {
    const auto existing=read_file(path,true);
    return existing && matches_request(existing->first,payload)
        ? std::optional{existing->second} : std::nullopt;
  };
  struct stat named{};
  if (::lstat(path.c_str(),&named)==0) return recover();
  if (errno!=ENOENT) return std::nullopt;
  const auto bytes=encode(payload);
  static std::atomic<std::uint64_t> sequence{};
  std::filesystem::path staged;
  int fd=-1;
  for (unsigned attempt=0;attempt<8;++attempt) {
    staged=path.string()+".pending-"+std::to_string(::getpid())+"-"+
        std::to_string(sequence.fetch_add(1,std::memory_order_relaxed));
    fd=::open(staged.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd>=0 || errno!=EEXIST) break;
  }
  if (fd<0) return std::nullopt;
  Bytes confirmed(bytes.size());
  const bool written=write_all(fd,bytes) && ::fsync(fd)==0 &&
      (!payload.migration || verify_migration(*payload.migration)) &&
      read_all(fd,confirmed) && confirmed==bytes && same_file(fd,staged);
  const bool linked=written && ::link(staged.c_str(),path.c_str())==0;
  const bool existed=written && !linked && errno==EEXIST;
  const bool named_staged_file=linked && same_file(fd,path);
  if (same_file(fd,staged)) (void)::unlink(staged.c_str());
  ::close(fd);
  if (existed) return recover();
  if (!named_staged_file || !sync_parent(path)) return std::nullopt;
  const auto current=read_file(path);
  return current && matches_request(current->first,payload)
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
