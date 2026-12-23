#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/simulated_receiver_lease_v1.hpp>
#include <gtrader/runtime/simulated_receiver_prefix_file_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gtrader::runtime {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kMaximumFile=16U*1024U*1024U;
constexpr std::size_t kMaximumFrame=4096;
constexpr std::uint32_t kCommit=0x434f4d54U;
constexpr std::size_t kHeader=16,kTrailer=8;

struct File {
  int fd{-1};
  ~File() { if (fd>=0) ::close(fd); }
  File(const File&)=delete;
  File& operator=(const File&)=delete;
  File()=default;
};
struct State {
  std::uint64_t term{},owner{};
  std::uint64_t writer_term{},writer_id{};
  std::map<std::uint64_t,std::string> effects;
  std::vector<std::pair<std::uint64_t,std::string>> effect_order;
  std::size_t length{};
  std::uint64_t device{},inode{};
  std::optional<SimulatedFenceSourceBindingV1> binding;
};

void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t& at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i) value=(value<<8)|bytes[at++];
  return value;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t length) {
  std::uint32_t value=0xffffffffU;
  for (std::size_t i=0;i<length;++i) {
    value^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return ~value;
}
Bytes frame(std::uint8_t kind,const Bytes& payload,std::uint16_t version=1) {
  Bytes out{'G','F','E','1'};
  put(out,kHeader+payload.size()+kTrailer,4);
  put(out,version,2); put(out,kind,1); put(out,0,1);
  put(out,crc(out.data(),out.size()),4);
  out.insert(out.end(),payload.begin(),payload.end());
  put(out,crc(out.data(),out.size()),4);
  put(out,kCommit,4);
  return out;
}
Bytes genesis(SimulatedFenceScopeV1 scope,std::uint64_t device,
              std::uint64_t inode) {
  Bytes payload;
  put(payload,scope.tenant_id,8);
  put(payload,scope.producer_id,8);
  put(payload,scope.partition_key,8);
  put(payload,device,8); put(payload,inode,8);
  return frame(1,payload);
}
Bytes grant_frame(std::uint64_t term,std::uint64_t owner) {
  Bytes payload;
  put(payload,term,8); put(payload,owner,8);
  return frame(2,payload);
}
Bytes effect_frame(std::uint64_t term,std::uint64_t owner,
                   std::uint64_t operation_id,std::string_view value) {
  Bytes payload;
  put(payload,term,8); put(payload,owner,8);
  put(payload,operation_id,8); put(payload,value.size(),2);
  payload.insert(payload.end(),value.begin(),value.end());
  return frame(3,payload);
}
Bytes writer_grant_frame(std::uint64_t term,std::uint64_t writer_id) {
  Bytes payload;
  put(payload,term,8); put(payload,writer_id,8);
  return frame(5,payload,2);
}
Bytes dual_effect_frame(std::uint64_t receiver_term,
                        std::uint64_t receiver_id,
                        std::uint64_t writer_term,
                        std::uint64_t writer_id,
                        std::uint64_t operation_id,
                        std::string_view value) {
  Bytes payload;
  put(payload,receiver_term,8); put(payload,receiver_id,8);
  put(payload,writer_term,8); put(payload,writer_id,8);
  put(payload,operation_id,8); put(payload,value.size(),2);
  payload.insert(payload.end(),value.begin(),value.end());
  return frame(6,payload,2);
}
Bytes binding_frame(const SimulatedFenceSourceBindingV1& source) {
  Bytes payload;
  put(payload,source.scope.tenant_id,8);
  put(payload,source.scope.producer_id,8);
  put(payload,source.scope.partition_key,8);
  put(payload,source.tenant_id,8);
  put(payload,source.producer_id,8);
  put(payload,source.partition_key,8);
  put(payload,source.source_epoch,8);
  const auto path=source.wal_path.string();
  put(payload,path.size(),2);
  payload.insert(payload.end(),path.begin(),path.end());
  put(payload,source.wal_device,8);
  put(payload,source.wal_inode,8);
  put(payload,source.first_producer_sequence,8);
  return frame(4,payload);
}
bool valid_source(const SimulatedFenceSourceBindingV1& source,
                  SimulatedFenceScopeV1 scope) {
  const auto path=source.wal_path.string();
  return source.scope==scope && source.tenant_id && source.producer_id &&
      source.partition_key && source.source_epoch &&
      source.wal_device && source.wal_inode &&
      source.first_producer_sequence && source.wal_path.is_absolute() &&
      source.wal_path.lexically_normal()==source.wal_path &&
      !path.empty() && path.size()<=kMaximumFrame-128 &&
      path.find('\0')==std::string::npos;
}
bool same_file(int fd,const std::filesystem::path& path,
               std::uint64_t expected_device=0,
               std::uint64_t expected_inode=0) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_nlink==1 && opened.st_dev==named.st_dev &&
      opened.st_ino==named.st_ino &&
      (!expected_device ||
       (static_cast<std::uint64_t>(opened.st_dev)==expected_device &&
        static_cast<std::uint64_t>(opened.st_ino)==expected_inode));
}
bool source_file_matches(const SimulatedFenceSourceBindingV1& source) {
  // O_NOFOLLOW protects only the final component. Reject a linked parent too.
  for (auto parent=source.wal_path.parent_path(); !parent.empty();
       parent=parent.parent_path()) {
    struct stat info{};
    if (::lstat(parent.c_str(),&info)!=0 || !S_ISDIR(info.st_mode))
      return false;
    if (parent==parent.root_path()) break;
  }
  File file;
  file.fd=::open(source.wal_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  return file.fd>=0 &&
      same_file(file.fd,source.wal_path,source.wal_device,source.wal_inode);
}
bool sync_parent(const std::filesystem::path& path,
                 const std::function<int(int)>& sync={}) {
  File parent;
  parent.fd=::open(path.parent_path().c_str(),
                   O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  return parent.fd>=0 && (sync ? sync(parent.fd) : ::fsync(parent.fd))==0;
}
bool lock(File& file) {
  while (::flock(file.fd,LOCK_EX)!=0) {
    if (errno!=EINTR) return false;
  }
  return true;
}
bool write_all(int fd,const Bytes& bytes,std::size_t offset,
               const std::function<ssize_t(int,const void*,std::size_t,
                                            off_t)>& write) {
  std::size_t done{};
  while (done<bytes.size()) {
    const auto count=write ? write(fd,bytes.data()+done,bytes.size()-done,
                                   static_cast<off_t>(offset+done)) :
        ::pwrite(fd,bytes.data()+done,bytes.size()-done,
                 static_cast<off_t>(offset+done));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
bool read_all(int fd,Bytes& bytes) {
  struct stat info{};
  if (::fstat(fd,&info)!=0 || info.st_size<=0 ||
      static_cast<std::uint64_t>(info.st_size)>kMaximumFile) return false;
  bytes.resize(static_cast<std::size_t>(info.st_size));
  std::size_t done{};
  while (done<bytes.size()) {
    const auto count=::pread(fd,bytes.data()+done,bytes.size()-done,
                             static_cast<off_t>(done));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    done+=static_cast<std::size_t>(count);
  }
  return true;
}
bool apply(const Bytes& bytes,std::size_t start,std::size_t length,
           SimulatedFenceScopeV1 scope,State& state,bool first) {
  if (length<kHeader+kTrailer ||
      bytes[start]!='G' || bytes[start+1]!='F' ||
      bytes[start+2]!='E' || bytes[start+3]!='1') return false;
  std::size_t at=start+4;
  if (get(bytes,at,4)!=length) return false;
  const auto version=get(bytes,at,2);
  const auto kind=get(bytes,at,1);
  if ((version!=1 || kind<1 || kind>4) &&
      (version!=2 || (kind!=5 && kind!=6))) return false;
  if (get(bytes,at,1)!=0) return false;
  if (get(bytes,at,4)!=crc(bytes.data()+start,kHeader-4)) return false;
  const auto end=start+length-kTrailer;
  if (crc(bytes.data()+start,length-kTrailer)!=
      [&] { auto p=end; return get(bytes,p,4); }() ||
      [&] { auto p=end+4; return get(bytes,p,4); }()!=kCommit)
    return false;
  if (first) {
    if (kind!=1 || end-at!=40 ||
        get(bytes,at,8)!=scope.tenant_id ||
        get(bytes,at,8)!=scope.producer_id ||
        get(bytes,at,8)!=scope.partition_key) return false;
    state.device=get(bytes,at,8); state.inode=get(bytes,at,8);
    return state.device && state.inode && at==end;
  }
  if (kind==4) {
    if (state.term || state.writer_term || state.binding || end-at<82)
      return false;
    SimulatedFenceSourceBindingV1 source;
    source.scope={get(bytes,at,8),get(bytes,at,8),get(bytes,at,8)};
    source.tenant_id=get(bytes,at,8);
    source.producer_id=get(bytes,at,8);
    source.partition_key=get(bytes,at,8);
    source.source_epoch=get(bytes,at,8);
    const auto path_size=get(bytes,at,2);
    if (!path_size || path_size>kMaximumFrame-128 || at+path_size+24!=end)
      return false;
    source.wal_path=std::filesystem::path(std::string(
        reinterpret_cast<const char*>(bytes.data()+at),
        static_cast<std::size_t>(path_size)));
    at+=static_cast<std::size_t>(path_size);
    source.wal_device=get(bytes,at,8);
    source.wal_inode=get(bytes,at,8);
    source.first_producer_sequence=get(bytes,at,8);
    if (!valid_source(source,scope) || at!=end) return false;
    state.binding=std::move(source);
    return true;
  }
  if (kind==2) {
    if (end-at!=16 || state.term==std::numeric_limits<std::uint64_t>::max())
      return false;
    const auto term=get(bytes,at,8),owner=get(bytes,at,8);
    if (term!=state.term+1 || !owner) return false;
    state.term=term; state.owner=owner;
    return at==end;
  }
  if (kind==3) {
    if (end-at<26) return false;
    const auto term=get(bytes,at,8),owner=get(bytes,at,8);
    const auto operation=get(bytes,at,8);
    const auto size=get(bytes,at,2);
    if (!state.term || state.writer_term || term!=state.term ||
        owner!=state.owner || !operation ||
        size<1 || size>1024 || at+size!=end ||
        state.effects.count(operation)) return false;
    auto value=std::string(
        reinterpret_cast<const char*>(bytes.data()+at),
        static_cast<std::size_t>(size));
    state.effects.emplace(operation,value);
    state.effect_order.emplace_back(operation,std::move(value));
    return true;
  }
  if (kind==5) {
    if (end-at!=16 || state.binding ||
        state.writer_term==std::numeric_limits<std::uint64_t>::max())
      return false;
    const auto term=get(bytes,at,8),writer_id=get(bytes,at,8);
    if (term!=state.writer_term+1 || !writer_id) return false;
    state.writer_term=term; state.writer_id=writer_id;
    return at==end;
  }
  if (kind==6) {
    if (end-at<42) return false;
    const auto receiver_term=get(bytes,at,8);
    const auto receiver_id=get(bytes,at,8);
    const auto writer_term=get(bytes,at,8);
    const auto writer_id=get(bytes,at,8);
    const auto operation=get(bytes,at,8);
    const auto size=get(bytes,at,2);
    if (!state.term || !state.writer_term ||
        receiver_term!=state.term || receiver_id!=state.owner ||
        writer_term!=state.writer_term || writer_id!=state.writer_id ||
        !operation || size<1 || size>1024 || at+size!=end ||
        state.effects.count(operation)) return false;
    auto value=std::string(
        reinterpret_cast<const char*>(bytes.data()+at),
        static_cast<std::size_t>(size));
    state.effects.emplace(operation,value);
    state.effect_order.emplace_back(operation,std::move(value));
    return true;
  }
  return false;
}
bool load(File& file,const std::filesystem::path& path,
          SimulatedFenceScopeV1 scope,std::uint64_t expected_device,
          std::uint64_t expected_inode,const std::function<int(int)>& sync,
          State& state,bool confirm_recovered_state,bool strict_tail) {
  if (!same_file(file.fd,path,expected_device,expected_inode)) return false;
  Bytes bytes;
  if (!read_all(file.fd,bytes)) return false;
  std::size_t at{};
  bool first=true;
  while (at<bytes.size()) {
    const auto remaining=bytes.size()-at;
    if (remaining<kHeader) break;
    if (bytes[at]!='G' || bytes[at+1]!='F' ||
        bytes[at+2]!='E' || bytes[at+3]!='1') return false;
    auto checksum_at=at+kHeader-4;
    if (get(bytes,checksum_at,4)!=crc(bytes.data()+at,kHeader-4))
      return false;
    auto length_at=at+4;
    const auto length=get(bytes,length_at,4);
    if (length<kHeader+kTrailer || length>kMaximumFrame) return false;
    if (length>remaining) break;
    if (!apply(bytes,at,static_cast<std::size_t>(length),scope,state,first))
      return false;
    first=false;
    at+=static_cast<std::size_t>(length);
  }
  if (first || (expected_device && state.device!=expected_device) ||
      (expected_inode && state.inode!=expected_inode) ||
      !same_file(file.fd,path,state.device,state.inode)) return false;
  const bool repair_tail=at<bytes.size();
  if (repair_tail && strict_tail) return false;
  if (repair_tail && ::ftruncate(file.fd,static_cast<off_t>(at))!=0) return false;
  if ((repair_tail || confirm_recovered_state) &&
      ((sync ? sync(file.fd) : ::fsync(file.fd))!=0 ||
       (confirm_recovered_state && !sync_parent(path,sync)) ||
       !same_file(file.fd,path,state.device,state.inode))) return false;
  state.length=at;
  return true;
}
bool append(File& file,const std::filesystem::path& path,
            const Bytes& bytes,std::size_t at,std::uint64_t device,
            std::uint64_t inode,const std::function<int(int)>& sync,
            const std::function<ssize_t(int,const void*,std::size_t,
                                         off_t)>& write) {
  struct stat before{};
  return bytes.size()<=kMaximumFile-at &&
      same_file(file.fd,path,device,inode) &&
      ::fstat(file.fd,&before)==0 &&
      before.st_size==static_cast<off_t>(at) &&
      write_all(file.fd,bytes,at,write) &&
      (sync ? sync(file.fd) : ::fsync(file.fd))==0 &&
      same_file(file.fd,path,device,inode);
}
bool opened(File& file,const std::filesystem::path& path) {
  file.fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  return file.fd>=0 && lock(file);
}

// Dedicated GFE1 v3 journal. Older readers reject its first frame. Lease
// recovery never repairs a short tail or creates a missing authority.
using Anchor=SimulatedLeaseAnchorV1;
using Path=std::filesystem::path;
bool lease_input(const Path& path,std::string_view binding) {
  constexpr auto room=kMaximumFrame-kHeader-kTrailer-18; // device, inode, path length
  return !HotPathIoScopeV1::active() && !binding.empty() && binding.size()<=room &&
      path.native().size()<=room-binding.size() && path.native().find('\0')==std::string::npos &&
      path.is_absolute() && path.has_filename() && path.lexically_normal()==path;
}
Bytes lease_header(const Path& path,Anchor id,std::string_view binding) {
  Bytes payload;
  put(payload,id.device,8); put(payload,id.inode,8);
  put(payload,path.native().size(),2);
  payload.insert(payload.end(),path.native().begin(),path.native().end());
  payload.insert(payload.end(),binding.begin(),binding.end());
  return frame(7,payload,3);
}
Bytes lease_grant(const Bytes& log,std::size_t offset,std::uint64_t term,
                  std::uint64_t owner,std::uint64_t quote) {
  Bytes payload;
  put(payload,term,8); put(payload,owner,8); put(payload,quote,8);
  auto previous=offset-kTrailer;
  put(payload,get(log,previous,4),4); // preceding frame's CRC, including the binding
  return frame(8,payload,3);
}
bool lease_matches(const Bytes& log,const Bytes& header,std::uint64_t expected,
                   std::uint64_t quote) {
  constexpr auto width=kHeader+28+kTrailer;
  if (log.size()<header.size() || !std::equal(header.begin(),header.end(),log.begin()) ||
      (log.size()-header.size())%width || (log.size()-header.size())/width!=expected)
    return false;
  std::uint64_t term=0,last=0;
  for (auto at=header.size();at<log.size();at+=width) {
    auto cursor=at+kHeader+8;
    const auto owner=get(log,cursor,8),current=get(log,cursor,8);
    // Re-encode to check every byte, including the sequence and both CRCs.
    const auto grant=lease_grant(log,at,++term,owner,current);
    if (!owner || current<last || !std::equal(grant.begin(),grant.end(),log.begin()+at))
      return false;
    last=current;
  }
  return quote>=last;
}
bool lease_commit(File& file,const Path& path,Anchor id,Bytes& log,const Bytes& record,
                  const std::function<int(int)>& hook={}) {
  const auto sync=[&](int fd) { return hook && hook(fd)!=0 ? -1 : ::fsync(fd); };
  if (!append(file,path,record,log.size(),id.device,id.inode,sync,{}) ||
      !sync_parent(path,sync)) return false;
  log.insert(log.end(),record.begin(),record.end());
  Bytes actual;
  return read_all(file.fd,actual) && actual==log &&
         same_file(file.fd,path,id.device,id.inode);
}
} // namespace

std::optional<Anchor> SimulatedReceiverLeaseV1::provision(
    const Path& path,std::string_view binding) noexcept try {
  if (!lease_input(path,binding)) return {};
  File file;
  file.fd=::open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  struct stat st{};
  if (file.fd<0 || ::flock(file.fd,LOCK_EX|LOCK_NB)!=0 || ::fstat(file.fd,&st)!=0 ||
      !st.st_dev || !st.st_ino) return {};
  const Anchor id{static_cast<std::uint64_t>(st.st_dev),static_cast<std::uint64_t>(st.st_ino)};
  Bytes empty;
  if (!lease_commit(file,path,id,empty,lease_header(path,id,binding))) return {};
  return id;
} catch (...) { return {}; }

bool SimulatedReceiverLeaseV1::acquire(const Path& path,Anchor id,std::string_view binding,
    std::uint64_t expected,std::uint64_t owner,std::uint64_t quote,
    std::function<int(int)> hook) noexcept try {
  if (descriptor_>=0 || !id.device || !id.inode || !owner || expected==UINT64_MAX ||
      !lease_input(path,binding)) return false;
  File file;
  file.fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  Bytes log;
  if (file.fd<0 || ::flock(file.fd,LOCK_EX|LOCK_NB)!=0 ||
      !same_file(file.fd,path,id.device,id.inode) || !read_all(file.fd,log) ||
      !lease_matches(log,lease_header(path,id,binding),expected,quote) ||
      !lease_commit(file,path,id,log,lease_grant(log,log.size(),expected+1,owner,quote),hook))
    return false;
  descriptor_=std::exchange(file.fd,-1);
  return true;
} catch (...) { return false; }

void SimulatedReceiverLeaseV1::release() noexcept {
  // Never explicitly unlock the open file description shared across fork.
  if (descriptor_>=0) ::close(std::exchange(descriptor_,-1));
}

SimulatedReceiverLeaseV1::~SimulatedReceiverLeaseV1() { release(); }

SimulatedEpochFenceV1::SimulatedEpochFenceV1(
    std::filesystem::path path,SimulatedFenceScopeV1 scope,
    SimulatedFenceOpenV1 mode,std::function<int(int)> sync_hook,
    std::function<ssize_t(int,const void*,std::size_t,off_t)> write_hook)
    :path_(std::move(path)),scope_(scope),sync_(std::move(sync_hook)),
     write_(std::move(write_hook)),owner_pid_(::getpid()),
     confirm_recovered_state_(mode==SimulatedFenceOpenV1::RecoverExistingDurably ||
                              mode==SimulatedFenceOpenV1::RecoverExistingStrict),
     strict_tail_(mode==SimulatedFenceOpenV1::CreateNewStrict ||
                  mode==SimulatedFenceOpenV1::RecoverExistingStrict) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_ ||
      !scope_.tenant_id || !scope_.producer_id || !scope_.partition_key)
    return;
  File file;
  if (mode==SimulatedFenceOpenV1::CreateNew || mode==SimulatedFenceOpenV1::CreateNewStrict) {
    file.fd=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
                   O_CLOEXEC,S_IRUSR|S_IWUSR);
    if (file.fd<0 || !lock(file)) return;
    struct stat info{};
    if (::fstat(file.fd,&info)!=0 || !same_file(file.fd,path_)) return;
    device_=static_cast<std::uint64_t>(info.st_dev);
    inode_=static_cast<std::uint64_t>(info.st_ino);
    const auto bytes=genesis(scope_,device_,inode_);
    if (!write_all(file.fd,bytes,0,write_) ||
        (sync_ ? sync_(file.fd) : ::fsync(file.fd))!=0 ||
        !sync_parent(path_) || !same_file(file.fd,path_,device_,inode_))
      return;
  } else {
    if (!opened(file,path_)) return;
    State state;
    if (!load(file,path_,scope_,0,0,sync_,state,false,strict_tail_)) return;
    device_=state.device; inode_=state.inode;
  }
  healthy_=true;
}

bool SimulatedEpochFenceV1::healthy() const noexcept {
  return owner_pid_==::getpid() && healthy_.load();
}

bool SimulatedEpochFenceV1::bind_source(
    const SimulatedFenceSourceBindingV1& source) {
  if (owner_pid_!=::getpid()) return false;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy() || !valid_source(source,scope_) ||
      !source_file_matches(source)) return false;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return false;
  }
  if (state.binding) return *state.binding==source &&
                            source_file_matches(source);
  if (state.term || state.writer_term || !state.effects.empty()) return false;
  if (!append(file,path_,binding_frame(source),state.length,
              device_,inode_,sync_,write_)) {
    healthy_=false; return false;
  }
  return source_file_matches(source);
}

std::optional<SimulatedFenceTokenV1>
SimulatedEpochFenceV1::grant(std::uint64_t owner_id) {
  const auto result=grant_impl(owner_id,std::nullopt);
  if (const auto* token=std::get_if<SimulatedFenceTokenV1>(&result)) return *token;
  return std::nullopt;
}

SimulatedFenceGrantResultV1 SimulatedEpochFenceV1::compare_and_grant(
    std::uint64_t expected_term,std::uint64_t owner_id) {
  return grant_impl(owner_id,expected_term);
}

SimulatedFenceGrantResultV1 SimulatedEpochFenceV1::compare_and_grant_with_prefix(
    std::uint64_t expected_term,std::uint64_t owner_id,
    const std::filesystem::path& candidate_prefix_path) {
  return grant_impl(owner_id,expected_term,&candidate_prefix_path);
}

SimulatedWriterGrantResultV1 SimulatedEpochFenceV1::compare_and_grant_writer(
    std::uint64_t expected_term,std::uint64_t writer_id) {
  using Failure=SimulatedFenceGrantFailureV1;
  if (owner_pid_!=::getpid()) return Failure::Unavailable;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy() || !writer_id) return Failure::Unavailable;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,
            confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return Failure::Unavailable;
  }
  if (state.binding) return Failure::Unavailable;
  if (expected_term!=state.writer_term) return Failure::TermMismatch;
  if (state.writer_term==std::numeric_limits<std::uint64_t>::max()) {
    healthy_=false; return Failure::Unavailable;
  }
  const auto term=state.writer_term+1;
  if (!append(file,path_,writer_grant_frame(term,writer_id),state.length,
              device_,inode_,sync_,write_)) {
    healthy_=false; return Failure::Unavailable;
  }
  return SimulatedWriterFenceTokenV1{scope_,term,writer_id};
}

SimulatedFenceGrantResultV1 SimulatedEpochFenceV1::grant_impl(
    std::uint64_t owner_id,std::optional<std::uint64_t> expected_term,
    const std::filesystem::path* candidate_prefix_path) {
  using Failure=SimulatedFenceGrantFailureV1;
  if (owner_pid_!=::getpid()) return Failure::Unavailable;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy() || !owner_id) return Failure::Unavailable;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return Failure::Unavailable;
  }
  if (expected_term && *expected_term!=state.term) return Failure::TermMismatch;
  if (candidate_prefix_path) {
    const auto prefix=SimulatedReceiverPrefixFileV1::read(
        *candidate_prefix_path);
    if (!prefix || prefix->scope!=scope_ || prefix->term!=state.term ||
        prefix->effects!=state.effect_order) return Failure::TermMismatch;
  }
  if (state.term==std::numeric_limits<std::uint64_t>::max()) {
    healthy_=false; return Failure::Unavailable;
  }
  const auto term=state.term+1;
  if (!append(file,path_,grant_frame(term,owner_id),state.length,
              device_,inode_,sync_,write_)) {
    healthy_=false; return Failure::Unavailable;
  }
  return SimulatedFenceTokenV1{scope_,term,owner_id};
}

SimulatedFenceSubmitV1 SimulatedEpochFenceV1::submit(
    const SimulatedFenceTokenV1& token,std::uint64_t operation_id,
    std::string_view payload) {
  if (owner_pid_!=::getpid()) return SimulatedFenceSubmitV1::Unavailable;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy()) return SimulatedFenceSubmitV1::Unavailable;
  if (!operation_id || payload.empty() || payload.size()>1024)
    return SimulatedFenceSubmitV1::Unavailable;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  if (token.scope!=scope_ || token.term!=state.term ||
      token.owner_id!=state.owner ||
      !state.term) return SimulatedFenceSubmitV1::Fenced;
  if (state.writer_term) return SimulatedFenceSubmitV1::Fenced;
  const auto prior=state.effects.find(operation_id);
  if (prior!=state.effects.end())
    return prior->second==payload ? SimulatedFenceSubmitV1::Replay
                                  : SimulatedFenceSubmitV1::Conflict;
  if (!append(file,path_,effect_frame(state.term,state.owner,operation_id,
                                      payload),state.length,device_,inode_,
              sync_,write_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  return SimulatedFenceSubmitV1::Applied;
}

SimulatedFenceSubmitV1 SimulatedEpochFenceV1::submit_dual(
    const SimulatedFenceTokenV1& receiver,
    const SimulatedWriterFenceTokenV1& writer,
    std::uint64_t operation_id,std::string_view payload) {
  if (owner_pid_!=::getpid()) return SimulatedFenceSubmitV1::Unavailable;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy() || !operation_id || payload.empty() || payload.size()>1024)
    return SimulatedFenceSubmitV1::Unavailable;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,
            confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  if (state.binding) return SimulatedFenceSubmitV1::Unavailable;
  if (receiver.scope!=scope_ || receiver.term!=state.term ||
      receiver.owner_id!=state.owner || !state.term ||
      writer.scope!=scope_ || writer.term!=state.writer_term ||
      writer.writer_id!=state.writer_id || !state.writer_term)
    return SimulatedFenceSubmitV1::Fenced;
  const auto prior=state.effects.find(operation_id);
  if (prior!=state.effects.end())
    return prior->second==payload ? SimulatedFenceSubmitV1::Replay
                                  : SimulatedFenceSubmitV1::Conflict;
  if (!append(file,path_,dual_effect_frame(state.term,state.owner,
              state.writer_term,state.writer_id,operation_id,payload),
              state.length,device_,inode_,sync_,write_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  return SimulatedFenceSubmitV1::Applied;
}

SimulatedFenceSubmitV1 SimulatedEpochFenceV1::submit_durable(
    const SimulatedFenceSourceBindingV1& expected_source,
    const SimulatedFenceTokenV1& token,std::uint64_t operation_id,
    std::string_view payload,const std::function<bool()>& durable_effect,
    const std::function<void()>& after_effect_hook) {
  if (owner_pid_!=::getpid()) return SimulatedFenceSubmitV1::Unavailable;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy() || !operation_id || payload.empty() || payload.size()>1024 ||
      !durable_effect) return SimulatedFenceSubmitV1::Unavailable;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  if (!state.binding || *state.binding!=expected_source ||
      !source_file_matches(*state.binding))
    return SimulatedFenceSubmitV1::Unavailable;
  if (token.scope!=scope_ || token.term!=state.term ||
      token.owner_id!=state.owner || !state.term)
    return SimulatedFenceSubmitV1::Fenced;
  if (state.writer_term) return SimulatedFenceSubmitV1::Fenced;
  const auto prior=state.effects.find(operation_id);
  if (prior!=state.effects.end())
    return prior->second==payload ? SimulatedFenceSubmitV1::Replay
                                  : SimulatedFenceSubmitV1::Conflict;
  try {
    if (!durable_effect()) return SimulatedFenceSubmitV1::Unavailable;
    if (after_effect_hook) after_effect_hook();
  } catch (...) {
    return SimulatedFenceSubmitV1::Unavailable;
  }
  if (!source_file_matches(*state.binding))
    return SimulatedFenceSubmitV1::Unavailable;
  if (!append(file,path_,effect_frame(state.term,state.owner,operation_id,
                                      payload),state.length,device_,inode_,
              sync_,write_)) {
    healthy_=false; return SimulatedFenceSubmitV1::Unavailable;
  }
  return SimulatedFenceSubmitV1::Applied;
}

std::optional<SimulatedFenceSnapshotV1> SimulatedEpochFenceV1::snapshot() {
  if (owner_pid_!=::getpid()) return std::nullopt;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy()) return std::nullopt;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return std::nullopt;
  }
  return SimulatedFenceSnapshotV1{state.term,state.owner,
                                  state.effects.size()};
}

std::optional<SimulatedFenceExactSnapshotV1>
SimulatedEpochFenceV1::exact_snapshot() {
  if (owner_pid_!=::getpid()) return std::nullopt;
  const std::lock_guard lock(operation_mutex_);
  if (!healthy()) return std::nullopt;
  File file;
  State state;
  if (!opened(file,path_) ||
      !load(file,path_,scope_,device_,inode_,sync_,state,
            confirm_recovered_state_,strict_tail_)) {
    healthy_=false; return std::nullopt;
  }
  return SimulatedFenceExactSnapshotV1{scope_,state.term,state.owner,
                                       state.writer_term,state.writer_id,
                                       std::move(state.effect_order)};
}

} // namespace gtrader::runtime
