#include <gtrader/positions/durable_position_checkpoint_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace gtrader::positions {
namespace {
constexpr std::size_t kHeader=76, kSource=97, kTrailer=8, kMaxSources=1024;
constexpr std::uint32_t kMarker=0x434f4d54;
using Bytes=std::vector<std::uint8_t>;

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
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t result=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return ~result;
}
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
bool valid(const PositionSnapshotTokenV2& token) {
  if (!token.manifest_generation || !token.manifest_device ||
      !token.manifest_inode || !token.oms_device || !token.oms_inode ||
      token.sources.empty() || token.sources.size()>kMaxSources) return false;
  for (std::size_t i=0;i<token.sources.size();++i) {
    const auto& source=token.sources[i];
    if (!source.stream.tenant_id || !source.stream.producer_id ||
        !source.stream.partition_key || !source.stream.epoch ||
        !source.device || !source.inode ||
        source.classified_sequence>source.durable_sequence ||
        (source.reconciled &&
         source.classified_sequence!=source.durable_sequence &&
         (source.classified_sequence==
              std::numeric_limits<std::uint64_t>::max() ||
          source.classified_sequence+1!=source.durable_sequence)) ||
        (!source.reconciled &&
         source.classified_sequence!=source.durable_sequence) ||
        (i && !(key(token.sources[i-1].stream)<key(source.stream))) ||
        (source.reconciled && (!source.correction_id ||
                               !source.correction_device ||
                               !source.correction_inode)) ||
        (!source.reconciled && (source.correction_id ||
                                source.correction_device ||
                                source.correction_inode))) return false;
  }
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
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
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::write(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::read(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
Bytes encode(const PositionConsumerCheckpointV1& checkpoint) {
  const auto& token=checkpoint.token;
  Bytes bytes{'G','P','C','1'};
  put(bytes,kHeader+kSource*token.sources.size()+kTrailer,4);
  put(bytes,1,2); put(bytes,token.sources.size(),2);
  put(bytes,checkpoint.consumer_id,8);
  put(bytes,checkpoint.projection_version,8);
  put(bytes,token.manifest_generation,8);
  put(bytes,token.manifest_device,8);
  put(bytes,token.manifest_inode,8);
  put(bytes,token.oms_device,8);
  put(bytes,token.oms_inode,8);
  put(bytes,token.oms_size,8);
  for (const auto& source : token.sources) {
    put(bytes,source.stream.tenant_id,8);
    put(bytes,source.stream.producer_id,8);
    put(bytes,source.stream.partition_key,8);
    put(bytes,source.stream.epoch,8);
    put(bytes,source.device,8); put(bytes,source.inode,8);
    put(bytes,source.durable_sequence,8);
    put(bytes,source.classified_sequence,8);
    put(bytes,source.fact_count,8);
    put(bytes,source.correction_id,8);
    put(bytes,source.correction_device,8);
    put(bytes,source.correction_inode,8);
    put(bytes,source.reconciled ? 1 : 0,1);
  }
  put(bytes,crc(bytes.data(),bytes.size()),4); put(bytes,kMarker,4);
  return bytes;
}
std::optional<PositionConsumerCheckpointV1> decode(const Bytes& bytes) {
  if (bytes.size()<kHeader+kTrailer || bytes[0]!='G' || bytes[1]!='P' ||
      bytes[2]!='C' || bytes[3]!='1' || get(bytes,4,4)!=bytes.size() ||
      get(bytes,8,2)!=1 || get(bytes,bytes.size()-4,4)!=kMarker ||
      get(bytes,bytes.size()-8,4)!=crc(bytes.data(),bytes.size()-8))
    return std::nullopt;
  const auto count=get(bytes,10,2);
  if (!count || count>kMaxSources ||
      bytes.size()!=kHeader+kSource*count+kTrailer) return std::nullopt;
  PositionConsumerCheckpointV1 result;
  result.consumer_id=get(bytes,12,8);
  result.projection_version=get(bytes,20,8);
  auto& token=result.token;
  token.manifest_generation=get(bytes,28,8);
  token.manifest_device=get(bytes,36,8);
  token.manifest_inode=get(bytes,44,8);
  token.oms_device=get(bytes,52,8);
  token.oms_inode=get(bytes,60,8);
  token.oms_size=get(bytes,68,8);
  for (std::size_t i=0;i<count;++i) {
    const auto at=kHeader+i*kSource;
    PositionSnapshotSourceV2 source;
    source.stream={get(bytes,at,8),get(bytes,at+8,8),
                   get(bytes,at+16,8),get(bytes,at+24,8)};
    source.device=get(bytes,at+32,8);
    source.inode=get(bytes,at+40,8);
    source.durable_sequence=get(bytes,at+48,8);
    source.classified_sequence=get(bytes,at+56,8);
    source.fact_count=get(bytes,at+64,8);
    source.correction_id=get(bytes,at+72,8);
    source.correction_device=get(bytes,at+80,8);
    source.correction_inode=get(bytes,at+88,8);
    if (bytes[at+96]>1) return std::nullopt;
    source.reconciled=bytes[at+96]==1;
    token.sources.push_back(source);
  }
  if (!result.consumer_id || !result.projection_version || !valid(token))
    return std::nullopt;
  return result;
}
bool follows(const PositionConsumerCheckpointV1& old,
             const PositionConsumerCheckpointV1& next) {
  if (old.consumer_id!=next.consumer_id ||
      old.projection_version!=next.projection_version ||
      old.token.manifest_generation!=next.token.manifest_generation ||
      old.token.manifest_device!=next.token.manifest_device ||
      old.token.manifest_inode!=next.token.manifest_inode ||
      old.token.oms_device!=next.token.oms_device ||
      old.token.oms_inode!=next.token.oms_inode ||
      old.token.oms_size>next.token.oms_size ||
      old.token.sources.size()!=next.token.sources.size()) return false;
  for (std::size_t i=0;i<old.token.sources.size();++i) {
    const auto& a=old.token.sources[i];
    const auto& b=next.token.sources[i];
    if (key(a.stream)!=key(b.stream) || a.device!=b.device ||
        a.inode!=b.inode || a.durable_sequence>b.durable_sequence ||
        a.classified_sequence>b.classified_sequence ||
        a.fact_count>b.fact_count ||
        (a.reconciled && (!b.reconciled ||
                          a.correction_id!=b.correction_id ||
                          a.correction_device!=b.correction_device ||
                          a.correction_inode!=b.correction_inode)))
      return false;
  }
  return true;
}
} // namespace

DurablePositionCheckpointV1::DurablePositionCheckpointV1(
    std::filesystem::path path,std::uint64_t consumer_id,
    PositionCheckpointOpenModeV1 mode)
    : path_(std::move(path)),consumer_id_(consumer_id) {
  if (!consumer_id_ || !path_.is_absolute() ||
      path_.lexically_normal()!=path_) {
    status_=PositionCheckpointStatusV1::Mismatch;
    return;
  }
  bool created=false;
  if (mode==PositionCheckpointOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
        O_CLOEXEC,S_IRUSR|S_IWUSR);
    created=descriptor_>=0;
    if (descriptor_<0 && errno!=EEXIST) return;
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? PositionCheckpointStatusV1::Missing
                          : PositionCheckpointStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? PositionCheckpointStatusV1::WriterBusy
                           : PositionCheckpointStatusV1::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || (created && !sync_parent(path_))) {
    fail(PositionCheckpointStatusV1::IoError);
    return;
  }
  recover(created);
}

DurablePositionCheckpointV1::~DurablePositionCheckpointV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurablePositionCheckpointV1::fail(
    PositionCheckpointStatusV1 status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
bool DurablePositionCheckpointV1::path_identity_matches() const noexcept {
  return healthy_ && descriptor_>=0 && same_file(descriptor_,path_);
}
void DurablePositionCheckpointV1::recover(bool created) {
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0 ||
      info.st_size>static_cast<off_t>((kHeader+kSource*kMaxSources+kTrailer)*1024)) {
    fail(PositionCheckpointStatusV1::IoError); return;
  }
  if (info.st_size==0 && !created) {
    fail(PositionCheckpointStatusV1::Corrupt); return;
  }
  Bytes all(static_cast<std::size_t>(info.st_size));
  if (::lseek(descriptor_,0,SEEK_SET)<0 || !read_all(descriptor_,all) ||
      !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV1::IoError); return;
  }
  std::size_t at{};
  while (at<all.size()) {
    if (all.size()-at<8) break;
    const auto length=get(all,at+4,4);
    if (length<kHeader+kTrailer ||
        length>kHeader+kSource*kMaxSources+kTrailer) {
      fail(PositionCheckpointStatusV1::Corrupt); return;
    }
    if (length>all.size()-at) break;
    Bytes frame(all.begin()+static_cast<std::ptrdiff_t>(at),
                all.begin()+static_cast<std::ptrdiff_t>(at+length));
    auto next=decode(frame);
    if (!next || next->consumer_id!=consumer_id_ ||
        (current_ && !follows(*current_,*next))) {
      fail(PositionCheckpointStatusV1::Corrupt); return;
    }
    current_=std::move(next);
    at+=static_cast<std::size_t>(length);
  }
  if (at<all.size()) {
    if (!current_ || ::ftruncate(descriptor_,static_cast<off_t>(at))!=0 ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
      fail(PositionCheckpointStatusV1::Corrupt); return;
    }
  }
  if (::lseek(descriptor_,0,SEEK_END)<0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV1::IoError); return;
  }
  healthy_=true; status_=PositionCheckpointStatusV1::Ready;
}
bool DurablePositionCheckpointV1::record_after_projection_persisted(
    std::uint64_t projection_version,const PositionSnapshotTokenV2& token) {
  if (!healthy_) return false;
  if (!same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV1::IoError);
    return false;
  }
  if (!projection_version || !valid(token)) return false;
  const PositionConsumerCheckpointV1 next{consumer_id_,projection_version,token};
  if (current_ && !follows(*current_,next)) return false;
  const auto bytes=encode(next);
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV1::IoError);
    return false;
  }
  current_=next;
  return true;
}

} // namespace gtrader::positions
