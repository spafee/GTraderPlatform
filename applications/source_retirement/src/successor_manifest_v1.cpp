#include <gtrader/source_retirement/successor_manifest_v1.hpp>
#include <gtrader/source_retirement/current_retirement_view_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <tuple>
#include <utility>
#include <unistd.h>

namespace gtrader::source_retirement {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMax=2*1024*1024;
auto key(const execution::IngressStreamV1& s) {
  return std::tuple{s.tenant_id,s.producer_id,s.partition_key,s.epoch};
}
bool same(const execution::IngressStreamV1& a,
          const execution::IngressStreamV1& b) { return key(a)==key(b); }
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.lexically_normal()==path &&
      !path.empty() && path.native().size()<=4096;
}
void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& in,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i) value=(value<<8)|in[at+static_cast<std::size_t>(i)];
  return value;
}
std::uint32_t crc(const Bytes& bytes,std::size_t count) {
  std::uint32_t running=0xffffffffU;
  for (std::size_t i=0;i<count;++i) {
    running^=bytes[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return ~running;
}
bool same_file(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat named{};
  return ::fstat(fd,&info)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(info.st_mode) && S_ISREG(named.st_mode) &&
      info.st_dev==named.st_dev && info.st_ino==named.st_ino;
}
bool stable(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino && a.st_size==b.st_size &&
#ifdef __APPLE__
      a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
      a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),
                      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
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
bool read_at(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool matches_file_prefix(const std::filesystem::path& path,const Cut& cut) {
  if (!valid_path(path) || !cut[0] || !cut[1] || cut[3]>UINT32_MAX)
    return false;
  const int fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  std::uint32_t running=0xffffffffU;
  bool ok=same_file(fd,path,before) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_dev)==cut[0] &&
      static_cast<std::uint64_t>(before.st_ino)==cut[1] &&
      static_cast<std::uint64_t>(before.st_size)>=cut[2];
  std::array<std::uint8_t,8192> buffer{};
  for (std::uint64_t at=0;ok && at<cut[2];) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),cut[2]-at));
    std::size_t done{};
    while (done<count) {
      const auto n=::pread(fd,buffer.data()+done,count-done,
                           static_cast<off_t>(at+done));
      if (n<0 && errno==EINTR) continue;
      if (n<=0) { ok=false; break; }
      done+=static_cast<std::size_t>(n);
    }
    if (ok) for (std::size_t i=0;i<count;++i) {
      running^=buffer[i];
      for (int bit=0;bit<8;++bit)
        running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
    }
    at+=count;
  }
  ok=ok && ::fsync(fd)==0 && sync_parent(path) &&
      same_file(fd,path,after) && stable(before,after) &&
      static_cast<std::uint32_t>(cut[3])==~running;
  ::close(fd);
  return ok;
}
std::optional<std::pair<Bytes,Cut>> read_durable(
    const std::filesystem::path& path) {
  if (!valid_path(path)) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  if (!same_file(fd,path,before) || before.st_size<0 ||
      before.st_size>static_cast<off_t>(kMax)) {
    ::close(fd); return std::nullopt;
  }
  Bytes bytes(static_cast<std::size_t>(before.st_size));
  Bytes checked(bytes.size());
  const bool ok=read_at(fd,bytes) && same_file(fd,path,after) &&
      stable(before,after) && ::fsync(fd)==0 && sync_parent(path) &&
      read_at(fd,checked) && checked==bytes &&
      same_file(fd,path,after) && stable(before,after);
  ::close(fd);
  if (!ok) return std::nullopt;
  const Cut cut{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      crc(bytes,bytes.size())};
  return std::pair{std::move(bytes),cut};
}
bool put_path(Bytes& out,const std::filesystem::path& path) {
  if (!valid_path(path)) return false;
  const auto name=path.native();
  put(out,name.size(),2);
  out.insert(out.end(),name.begin(),name.end());
  return true;
}
void put_cut(Bytes& out,const Cut& cut) {
  for (auto value:cut) put(out,value,8);
}
struct Reader {
  const Bytes& bytes;
  std::size_t at{};
  std::optional<std::uint64_t> integer(std::size_t width) {
    if (width>8 || width>bytes.size()-at) return std::nullopt;
    const auto value=get(bytes,at,static_cast<int>(width));
    at+=width;
    return value;
  }
  std::optional<std::filesystem::path> path() {
    const auto size=integer(2);
    if (!size || !*size || *size>4096 || *size>bytes.size()-at)
      return std::nullopt;
    const std::string name(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+*size));
    at+=static_cast<std::size_t>(*size);
    const std::filesystem::path path(name);
    if (!valid_path(path) || name.find('\0')!=std::string::npos)
      return std::nullopt;
    return path;
  }
  std::optional<Cut> cut() {
    Cut result{};
    for (auto& value:result) {
      const auto parsed=integer(8);
      if (!parsed) return std::nullopt;
      value=*parsed;
    }
    if (!result[0] || !result[1]) return std::nullopt;
    return result;
  }
  std::optional<execution::IngressStreamV1> stream() {
    const auto tenant=integer(8),producer=integer(8),partition=integer(8),
               epoch=integer(8);
    if (!tenant || !producer || !partition || !epoch ||
        !*tenant || !*producer || !*partition || !*epoch)
      return std::nullopt;
    return execution::IngressStreamV1{*tenant,*producer,*partition,*epoch};
  }
};
bool same_inputs(const RetirementHistoryInputsV1& history,
                 const RetirementReadinessInputsV1& current) {
  return &history.predecessor==&current.manifest &&
      &history.registry==&current.registry &&
      &history.retiring_source==&current.retiring_source &&
      &history.terminal==&current.terminal &&
      &history.producer==&current.producer &&
      history.current_sources==current.sources;
}
bool complete(const RetirementHistoryInputsV1& history,
              const RetirementReadinessInputsV1& current) {
  return same_inputs(history,current) &&
      RetirementReadinessV1::capture(current).has_value();
}
} // namespace

std::optional<DurableSuccessorManifestV1>
DurableSuccessorManifestV1::publish(
    const std::filesystem::path& path,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    std::function<int(int)> before_sync) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!valid_path(path) ||
      history.predecessor.generation()==UINT64_MAX ||
      !validates_retirement_history_v1(transition,history) ||
      !same_inputs(history,current)) return std::nullopt;
  const auto readiness=RetirementReadinessV1::capture(current);
  if (!readiness) return std::nullopt;
  const auto predecessor=read_durable(history.predecessor.path());
  const auto registry=read_durable(history.registry.path());
  const auto oms_file=read_durable(current.oms.path());
  const auto risk_file=read_durable(current.risk.path());
  if (!predecessor || !registry || !oms_file || !risk_file ||
      predecessor->first.size()<4 ||
      predecessor->first[0]!='G' || predecessor->first[1]!='T' ||
      predecessor->first[2]!='M' || predecessor->first[3]!='3' ||
      std::pair{predecessor->second[0],predecessor->second[1]}!=
          history.predecessor.file_identity()) return std::nullopt;
  DurableSuccessorManifestV1 next;
  next.path_=path;
  next.generation_=history.predecessor.generation()+1;
  next.predecessor_path_=history.predecessor.path();
  next.predecessor_=predecessor->second;
  next.transition_path_=transition.path();
  next.transition_=transition.bound_cut();
  next.registry_path_=history.registry.path();
  next.registry_=registry->second;
  next.oms_path_=current.oms.path(); next.oms_=oms_file->second;
  next.risk_path_=current.risk.path(); next.risk_=risk_file->second;
  for (std::size_t i=0;i<history.registry.sources().size();++i) {
    const auto& source=history.registry.sources()[i];
    const auto* journal=current.sources[i];
    const bool retired=same(source.stream,history.retiring_source.stream());
    next.entries_.push_back({source.stream,source.path,source.device,
        source.inode,retired ? history.terminal.terminal_sequence() : 0,
        journal->last_durable_sequence(),retired});
  }
  std::sort(next.entries_.begin(),next.entries_.end(),[](const auto& a,
                                                         const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  if (next.entries_.size()<2 || next.entries_.size()>256) return std::nullopt;
  Bytes bytes{'G','T','M','4'};
  put(bytes,0,4); put(bytes,4,2); put(bytes,next.generation_,8);
  if (!put_path(bytes,next.predecessor_path_)) return std::nullopt;
  put_cut(bytes,next.predecessor_);
  if (!put_path(bytes,next.transition_path_)) return std::nullopt;
  put_cut(bytes,next.transition_);
  if (!put_path(bytes,next.registry_path_)) return std::nullopt;
  put_cut(bytes,next.registry_);
  if (!put_path(bytes,next.oms_path_)) return std::nullopt;
  put_cut(bytes,next.oms_);
  if (!put_path(bytes,next.risk_path_)) return std::nullopt;
  put_cut(bytes,next.risk_);
  put(bytes,next.entries_.size(),2);
  for (const auto& entry:next.entries_) {
    put(bytes,entry.stream.tenant_id,8);
    put(bytes,entry.stream.producer_id,8);
    put(bytes,entry.stream.partition_key,8);
    put(bytes,entry.stream.epoch,8);
    if (!put_path(bytes,entry.path)) return std::nullopt;
    put(bytes,entry.device,8); put(bytes,entry.inode,8);
    put(bytes,entry.retired ? 2 : 1,1);
    put(bytes,entry.terminal,8);
    put(bytes,entry.last_sequence,8);
  }
  if (bytes.size()+8>kMax) return std::nullopt;
  const auto length=bytes.size()+8;
  for (int i=0;i<4;++i)
    bytes[4+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(length>>((3-i)*8));
  put(bytes,crc(bytes,bytes.size()),4);
  put(bytes,kMarker,4);
  const int fd=::open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
                      O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (fd<0) return std::nullopt;
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  Bytes checked_prepared(prepared.size());
  struct stat prepared_info{},prepared_after{};
  const bool ready=write_all(fd,prepared) &&
      (!before_sync || before_sync(fd)==0) && ::fsync(fd)==0 &&
      same_file(fd,path,prepared_info) &&
      prepared_info.st_size==static_cast<off_t>(prepared.size()) &&
      read_at(fd,checked_prepared) && checked_prepared==prepared &&
      sync_parent(path) && same_file(fd,path,prepared_after) &&
      stable(prepared_info,prepared_after) &&
      readiness->matches_exact(current);
  if (!ready) { ::close(fd); return std::nullopt; }
  struct stat created{},after{};
  Bytes checked(bytes.size());
  const bool sealed=write_all(fd,marker) && ::fsync(fd)==0 &&
      same_file(fd,path,created) &&
      created.st_size==static_cast<off_t>(bytes.size()) &&
      read_at(fd,checked) && checked==bytes && sync_parent(path) &&
      same_file(fd,path,after) && stable(created,after);
  const Cut created_cut{
      static_cast<std::uint64_t>(created.st_dev),
      static_cast<std::uint64_t>(created.st_ino),bytes.size(),
      crc(bytes,bytes.size())};
  ::close(fd);
  if (!sealed || !validates_retirement_history_v1(transition,history))
    return std::nullopt;
  auto recovered=recover(path,transition,history);
  if (!recovered || recovered->self_!=created_cut)
    return std::nullopt;
  return recovered;
}

std::optional<DurableSuccessorManifestV1>
DurableSuccessorManifestV1::recover_checked(
    const std::filesystem::path& path,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    bool historical_prefix) {
  const auto frame=read_durable(path);
  if (!frame || frame->first.size()<26) return std::nullopt;
  const auto& bytes=frame->first;
  if (bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='M' || bytes[3]!='4' ||
      get(bytes,4,4)!=bytes.size() || get(bytes,8,2)!=4 ||
      get(bytes,bytes.size()-4,4)!=kMarker ||
      get(bytes,bytes.size()-8,4)!=crc(bytes,bytes.size()-8))
    return std::nullopt;
  Reader reader{bytes,10};
  DurableSuccessorManifestV1 result;
  result.path_=path;
  result.self_=frame->second;
  const auto generation=reader.integer(8);
  const auto predecessor_path=reader.path();
  const auto predecessor=reader.cut();
  const auto transition_path=reader.path();
  const auto transition_cut=reader.cut();
  const auto registry_path=reader.path();
  const auto registry_cut=reader.cut();
  const auto oms_path=reader.path();
  const auto oms_cut=reader.cut();
  const auto risk_path=reader.path();
  const auto risk_cut=reader.cut();
  const auto count=reader.integer(2);
  if (!generation || !predecessor_path || !predecessor ||
      !transition_path || !transition_cut || !registry_path ||
      !registry_cut || !oms_path || !oms_cut || !risk_path || !risk_cut ||
      !count || *count<2 || *count>256 ||
      history.predecessor.generation()==UINT64_MAX ||
      *generation!=history.predecessor.generation()+1 ||
      *predecessor_path!=history.predecessor.path() ||
      *transition_path!=transition.path() ||
      *transition_cut!=transition.bound_cut() ||
      *registry_path!=history.registry.path()) return std::nullopt;
  result.generation_=*generation;
  result.predecessor_path_=*predecessor_path;
  result.predecessor_=*predecessor;
  result.transition_path_=*transition_path;
  result.transition_=*transition_cut;
  result.registry_path_=*registry_path;
  result.registry_=*registry_cut;
  result.oms_path_=*oms_path; result.oms_=*oms_cut;
  result.risk_path_=*risk_path; result.risk_=*risk_cut;
  bool found_retired=false;
  for (std::size_t i=0;i<*count;++i) {
    const auto stream=reader.stream();
    const auto source_path=reader.path();
    const auto device=reader.integer(8),inode=reader.integer(8);
    const auto status=reader.integer(1),terminal=reader.integer(8);
    const auto last_sequence=reader.integer(8);
    if (!stream || !source_path || !device || !inode || !status ||
        !terminal || !last_sequence || !*device || !*inode ||
        (*status!=1 && *status!=2) ||
        (*status==1 && *terminal) ||
        (i && !(key(result.entries_.back().stream)<key(*stream))))
      return std::nullopt;
    const bool retired=*status==2;
    if (retired) {
      if (found_retired || !same(*stream,history.retiring_source.stream()) ||
          *terminal!=history.terminal.terminal_sequence() ||
          *last_sequence!=*terminal)
        return std::nullopt;
      found_retired=true;
    }
    result.entries_.push_back({*stream,*source_path,*device,*inode,
                               *terminal,*last_sequence,retired});
  }
  if (!found_retired || reader.at!=bytes.size()-8 ||
      (historical_prefix
          ? result.entries_.size()>history.registry.sources().size()
          : result.entries_.size()!=history.registry.sources().size()) ||
      !validates_retirement_history_v1(transition,history))
    return std::nullopt;
  const auto predecessor_file=read_durable(result.predecessor_path_);
  const auto registry_file=read_durable(result.registry_path_);
  if (!predecessor_file || (!historical_prefix && !registry_file) ||
      predecessor_file->first.size()<4 ||
      predecessor_file->first[0]!='G' ||
      predecessor_file->first[1]!='T' ||
      predecessor_file->first[2]!='M' ||
      predecessor_file->first[3]!='3' ||
      predecessor_file->second!=result.predecessor_ ||
      (!historical_prefix && registry_file->second!=result.registry_))
    return std::nullopt;
  auto registered=history.registry.sources();
  if (historical_prefix) registered.resize(result.entries_.size());
  std::sort(registered.begin(),registered.end(),[](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  for (std::size_t i=0;i<registered.size();++i) {
    const auto& saved=result.entries_[i];
    const auto& current=registered[i];
    if (!same(saved.stream,current.stream) || saved.path!=current.path ||
        saved.device!=current.device || saved.inode!=current.inode ||
        saved.retired!=same(current.stream,history.retiring_source.stream()))
      return std::nullopt;
    const auto journal=std::find_if(history.current_sources.begin(),
        history.current_sources.end(),[&](const auto* source) {
          return source && same(source->stream(),saved.stream);
        });
    if (journal==history.current_sources.end() ||
        (*journal)->last_durable_sequence()<saved.last_sequence ||
        (*journal)->last_classified_sequence()<saved.last_sequence)
      return std::nullopt;
  }
  const auto confirmed=read_durable(path);
  if (!confirmed || confirmed->second!=result.self_ ||
      confirmed->first!=bytes ||
      !validates_retirement_history_v1(transition,history))
    return std::nullopt;
  if (historical_prefix &&
      !result.validates_historical_prefix(transition,history))
    return std::nullopt;
  return result;
}

std::optional<DurableSuccessorManifestV1>
DurableSuccessorManifestV1::recover(
    const std::filesystem::path& path,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history) {
  return recover_checked(path,transition,history,false);
}

std::optional<DurableSuccessorManifestV1>
DurableSuccessorManifestV1::recover_historical_prefix(
    const std::filesystem::path& path,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const std::array<std::uint64_t,4>& expected_cut) {
  auto recovered=recover_checked(path,transition,history,true);
  if (!recovered || recovered->self_!=expected_cut)
    return std::nullopt;
  return recovered;
}

bool DurableSuccessorManifestV1::validates_historical_prefix(
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history) const {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (transition.path()!=transition_path_ ||
      transition.bound_cut()!=transition_ ||
      history.predecessor.path()!=predecessor_path_ ||
      history.registry.path()!=registry_path_ ||
      !validates_retirement_history_v1(transition,history)) return false;
  const auto self=read_durable(path_);
  const auto predecessor=read_durable(predecessor_path_);
  if (!self || self->second!=self_ || !predecessor ||
      predecessor->second!=predecessor_ ||
      entries_.empty() ||
      history.registry.sources().size()<entries_.size() ||
      history.current_sources.size()!=history.registry.sources().size() ||
      !matches_file_prefix(oms_path_,oms_) ||
      !matches_file_prefix(risk_path_,risk_)) return false;
  execution_flow::SourceRegistryCutV1 registry_cut;
  registry_cut.device=registry_[0];
  registry_cut.inode=registry_[1];
  registry_cut.byte_size=registry_[2];
  registry_cut.prefix_crc32=static_cast<std::uint32_t>(registry_[3]);
  registry_cut.sources.assign(history.registry.sources().begin(),
      history.registry.sources().begin()+
          static_cast<std::ptrdiff_t>(entries_.size()));
  if (registry_[3]>UINT32_MAX || !history.registry.verify_cut(
          registry_cut,execution_flow::SourceCutMatchMode::Prefix))
    return false;
  for (const auto& entry:entries_) {
    const auto registered=std::find_if(registry_cut.sources.begin(),
        registry_cut.sources.end(),[&](const auto& source) {
          return same(source.stream,entry.stream);
        });
    const auto journal=std::find_if(history.current_sources.begin(),
        history.current_sources.end(),[&](const auto* source) {
          return source && same(source->stream(),entry.stream);
        });
    if (registered==registry_cut.sources.end() ||
        journal==history.current_sources.end() ||
        entry.path!=registered->path || entry.device!=registered->device ||
        entry.inode!=registered->inode ||
        (*journal)->last_durable_sequence()<entry.last_sequence ||
        (*journal)->last_classified_sequence()<entry.last_sequence ||
        (entry.retired &&
         ((*journal)->last_durable_sequence()!=entry.terminal ||
          (*journal)->last_classified_sequence()!=entry.terminal)))
      return false;
  }
  const auto confirmed=read_durable(path_);
  return confirmed && confirmed->second==self_ &&
      confirmed->first==self->first &&
      history.registry.verify_cut(registry_cut,
          execution_flow::SourceCutMatchMode::Prefix) &&
      validates_retirement_history_v1(transition,history);
}

RetirementSourceStateV1 DurableSuccessorManifestV1::state(
    const execution::IngressStreamV1& stream,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current) const {
  return inspect(stream,history,current).state;
}

RetirementSourceObservationV1 DurableSuccessorManifestV1::inspect(
    const execution::IngressStreamV1& stream,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current) const {
  const auto report=[&](RetirementSourceStateV1 state,
                        RetirementSourceReasonV1 reason,
                        const std::filesystem::path& artifact,
                        const execution::IngressStreamV1& source) {
    return RetirementSourceObservationV1{state,source,reason,artifact};
  };
  const auto bound=DurableRetirementTransitionV1::recover_bound(
      transition_path_,transition_);
  if (!bound) return report(RetirementSourceStateV1::Unavailable,
      RetirementSourceReasonV1::HistoricalEvidenceInvalid,transition_path_,
      stream);
  const auto on_disk=recover(path_,*bound,history);
  if (!on_disk || on_disk->self_!=self_)
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::HistoricalEvidenceInvalid,path_,stream);
  const auto found=std::find_if(entries_.begin(),entries_.end(),
      [&](const auto& entry) { return same(entry.stream,stream); });
  if (found==entries_.end()) return report(
      RetirementSourceStateV1::Unavailable,
      RetirementSourceReasonV1::SourceNotRegistered,path_,stream);
  if (!same_inputs(history,current)) return report(
      RetirementSourceStateV1::Unavailable,
      RetirementSourceReasonV1::CurrentInputsInvalid,path_,stream);
  if (!current.oms.healthy()) return report(
      RetirementSourceStateV1::Unavailable,
      RetirementSourceReasonV1::CurrentJournalInvalid,current.oms.path(),
      stream);
  if (!current.risk.healthy()) return report(
      RetirementSourceStateV1::Unavailable,
      RetirementSourceReasonV1::CurrentJournalInvalid,current.risk.path(),
      stream);
  if (!current.risk_checkpoint.healthy() ||
      !current.risk_checkpoint.validated_checkpoint_file_cut())
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::RiskCheckpointInvalid,
        current.risk_checkpoint.path(),stream);
  if (!current.position_checkpoint.healthy() ||
      !current.position_checkpoint.validated_checkpoint_file_cut())
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::PositionCheckpointInvalid,
        current.position_checkpoint.path(),stream);
  for (const auto* source:current.sources)
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        !source->validated_wal_cut() || source->gap_state())
      return report(RetirementSourceStateV1::Unavailable,
          RetirementSourceReasonV1::SourceJournalInvalid,
          source ? source->path() : path_,
          source ? source->stream() : stream);
  if (complete(history,current))
    return report(found->retired ? RetirementSourceStateV1::RetiredHistory
                                 : RetirementSourceStateV1::Active,
                  RetirementSourceReasonV1::None,{},stream);
  const auto oms_file=read_durable(current.oms.path());
  if (current.oms.path()!=oms_path_ || !oms_file ||
      oms_file->second!=oms_)
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::CurrentJournalInvalid,current.oms.path(),
        stream);
  const auto risk_file=read_durable(current.risk.path());
  if (current.risk.path()!=risk_path_ || !risk_file ||
      risk_file->second!=risk_)
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::CurrentJournalInvalid,current.risk.path(),
        stream);
  if (!current.risk_corrections.empty() ||
      !current.position_corrections.empty())
    return report(RetirementSourceStateV1::Unavailable,
        RetirementSourceReasonV1::CurrentInputsInvalid,path_,stream);
  bool advanced=false;
  for (const auto* source:current.sources) {
    const auto saved=std::find_if(entries_.begin(),entries_.end(),
        [&](const auto& entry) { return same(entry.stream,source->stream()); });
    if (saved==entries_.end() ||
        source->last_durable_sequence()<saved->last_sequence ||
        source->last_classified_sequence()<saved->last_sequence)
      return report(RetirementSourceStateV1::Unavailable,
          RetirementSourceReasonV1::SourceJournalInvalid,source->path(),
          source->stream());
    if (source->last_durable_sequence()>saved->last_sequence)
      advanced=true;
  }
  return advanced
      ? report(RetirementSourceStateV1::RetirementPending,
          RetirementSourceReasonV1::ConsumerBehind,{},stream)
      : report(RetirementSourceStateV1::Unavailable,
          RetirementSourceReasonV1::CurrentInputsInvalid,path_,stream);
}

std::optional<positions::PositionDeltaProjectionV2>
DurableSuccessorManifestV1::rebuild_position(
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    const std::vector<positions::OpenedCorrectionSourceV2>&
        opened_corrections) const {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (current.sources.size()!=entries_.size()) return std::nullopt;
  for (const auto& entry:entries_) {
    const auto observation=inspect(entry.stream,history,current);
    if (observation.state!=(entry.retired
            ? RetirementSourceStateV1::RetiredHistory
            : RetirementSourceStateV1::Active))
      return std::nullopt;
  }
  return positions::PositionDeltaProjectionV2::rebuild_opened(
      current.manifest,current.registry,current.oms,
      current.position_corrections,current.sources,opened_corrections);
}

std::optional<RetirementCombinedReadV1>
DurableSuccessorManifestV1::read_combined(
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    risk::QuantityRiskScopeV1 scope,
    const std::vector<positions::OpenedCorrectionSourceV2>&
        opened_corrections) const {
  runtime::RetirementPublicationFenceV1 publication_guard;
  auto position=rebuild_position(history,current,opened_corrections);
  const auto reserved=current.risk.reserved_lots(scope);
  const auto risk_cut=current.risk.journal_position();
  const auto risk_checkpoint_cut=
      current.risk_checkpoint.validated_checkpoint_file_cut();
  const auto position_checkpoint_cut=
      current.position_checkpoint.validated_checkpoint_file_cut();
  if (!position || !position->snapshot_token() || !reserved || !risk_cut ||
      !risk_checkpoint_cut || !position_checkpoint_cut)
    return std::nullopt;
  return RetirementCombinedReadV1{std::move(*position),scope,*reserved,self_,
      *risk_cut,*risk_checkpoint_cut,*position_checkpoint_cut};
}

std::optional<DurableCurrentLineageAnchorV1>
DurableCurrentLineageAnchorV1::publish(
    const std::filesystem::path& path,
    const DurableSuccessorManifestV1& retired,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    std::function<int(int,bool)> before_sync) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!valid_path(path) || path==retired.path() ||
      path==current.manifest.path() ||
      CurrentRetirementViewV1::inspect(retired,transition,history,current,
          history.retiring_source.stream()).state!=
              RetirementSourceStateV1::RetiredHistory)
    return std::nullopt;
  const auto readiness=RetirementReadinessV1::capture(current);
  const auto historical=read_durable(retired.path());
  const auto manifest=read_durable(current.manifest.path());
  if (!readiness || !historical || !manifest ||
      historical->second!=retired.bound_cut() ||
      manifest->second[0]!=current.manifest.file_identity().first ||
      manifest->second[1]!=current.manifest.file_identity().second)
    return std::nullopt;
  Bytes bytes{'G','T','M','5'};
  put(bytes,0,4); put(bytes,5,2);
  if (!put_path(bytes,retired.path())) return std::nullopt;
  put_cut(bytes,retired.bound_cut());
  if (!put_path(bytes,current.manifest.path())) return std::nullopt;
  put_cut(bytes,manifest->second);
  if (bytes.size()+8>kMax) return std::nullopt;
  const auto length=bytes.size()+8;
  for (int i=0;i<4;++i)
    bytes[4+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(length>>((3-i)*8));
  put(bytes,crc(bytes,bytes.size()),4);
  put(bytes,kMarker,4);
  const int fd=::open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
                      O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (fd<0) return std::nullopt;
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  struct stat before{},after{};
  Bytes checked(bytes.size());
  const bool ready=write_all(fd,prepared) &&
      (!before_sync || before_sync(fd,false)==0) && ::fsync(fd)==0 &&
      sync_parent(path) && readiness->matches_exact(current) &&
      retired.validates_historical_prefix(transition,history) &&
      read_durable(current.manifest.path())==manifest;
  if (!ready) { ::close(fd); return std::nullopt; }
  const bool sealed=write_all(fd,marker) &&
      (!before_sync || before_sync(fd,true)==0) && ::fsync(fd)==0 &&
      same_file(fd,path,before) &&
      before.st_size==static_cast<off_t>(bytes.size()) &&
      read_at(fd,checked) && checked==bytes && sync_parent(path) &&
      same_file(fd,path,after) && stable(before,after);
  const Cut expected{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      crc(bytes,bytes.size())};
  ::close(fd);
  if (!sealed || !readiness->matches_exact(current))
    return std::nullopt;
  return recover(path,transition,history,current,expected);
}

std::optional<DurableCurrentLineageAnchorV1>
DurableCurrentLineageAnchorV1::recover(
    const std::filesystem::path& path,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    std::optional<std::array<std::uint64_t,4>> expected_self_cut) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto frame=read_durable(path);
  if (!frame || (expected_self_cut && frame->second!=*expected_self_cut) ||
      frame->first.size()<28) return std::nullopt;
  const auto& bytes=frame->first;
  if (bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='M' || bytes[3]!='5' ||
      get(bytes,4,4)!=bytes.size() || get(bytes,8,2)!=5 ||
      get(bytes,bytes.size()-4,4)!=kMarker ||
      get(bytes,bytes.size()-8,4)!=crc(bytes,bytes.size()-8))
    return std::nullopt;
  Reader reader{bytes,10};
  const auto retired_path=reader.path();
  const auto retired_cut=reader.cut();
  const auto manifest_path=reader.path();
  const auto manifest_cut=reader.cut();
  if (!retired_path || !retired_cut || !manifest_path || !manifest_cut ||
      reader.at!=bytes.size()-8 ||
      *manifest_path!=current.manifest.path() ||
      !current.manifest.contains_ancestor(history.predecessor) ||
      !current.manifest.matches(current.registry)) return std::nullopt;
  const auto manifest=read_durable(*manifest_path);
  const auto historical=DurableSuccessorManifestV1::
      recover_historical_prefix(*retired_path,transition,history,*retired_cut);
  if (!manifest || manifest->second!=*manifest_cut || !historical)
    return std::nullopt;
  const auto confirmed=read_durable(path);
  if (!confirmed || confirmed->second!=frame->second ||
      confirmed->first!=bytes) return std::nullopt;
  DurableCurrentLineageAnchorV1 result;
  result.path_=path; result.self_=frame->second;
  result.retired_path_=*retired_path; result.retired_=*retired_cut;
  result.manifest_path_=*manifest_path; result.manifest_=*manifest_cut;
  return result;
}

std::optional<DurableCurrentLineageAnchorV1>
DurableCurrentLineageAnchorV1::recover_baseline(
    const std::filesystem::path& path,
    const execution_flow::RetiredLineageProofV1& proof,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& current_manifest,
    std::optional<std::array<std::uint64_t,4>> expected_self_cut) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto live=execution_flow::RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,current_manifest,proof.current_cut(),{},
      execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!live || path!=proof.current_path() ||
      live->history_cut()!=proof.history_cut() ||
      live->transition_cut()!=proof.transition_cut())
    return std::nullopt;
  const auto frame=read_durable(path);
  if (!frame || frame->second!=proof.current_cut() ||
      (expected_self_cut && frame->second!=*expected_self_cut) ||
      frame->first.size()<28) return std::nullopt;
  const auto& bytes=frame->first;
  if (bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='M' || bytes[3]!='5' ||
      get(bytes,4,4)!=bytes.size() || get(bytes,8,2)!=5 ||
      get(bytes,bytes.size()-4,4)!=kMarker ||
      get(bytes,bytes.size()-8,4)!=crc(bytes,bytes.size()-8))
    return std::nullopt;
  Reader reader{bytes,10};
  const auto retired_path=reader.path();
  const auto retired_cut=reader.cut();
  const auto manifest_path=reader.path();
  const auto manifest_cut=reader.cut();
  if (!retired_path || !retired_cut || !manifest_path || !manifest_cut ||
      reader.at!=bytes.size()-8 ||
      *retired_path!=live->history_path() ||
      *retired_cut!=live->history_cut()) return std::nullopt;
  const auto manifest=read_durable(*manifest_path);
  const auto confirmed=read_durable(path);
  if (!manifest || manifest->second!=*manifest_cut ||
      !confirmed || confirmed->second!=frame->second ||
      confirmed->first!=bytes) return std::nullopt;
  DurableCurrentLineageAnchorV1 result;
  result.path_=path; result.self_=frame->second;
  result.retired_path_=*retired_path; result.retired_=*retired_cut;
  result.manifest_path_=*manifest_path; result.manifest_=*manifest_cut;
  return result;
}

std::optional<CurrentRetirementReadV1>
DurableCurrentLineageAnchorV1::read_combined(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const risk::DurableRiskConsumerCheckpointV1& risk_checkpoint,
    const positions::DurablePositionCheckpointV2& position_checkpoint,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active,
    const risk::RiskCorrectionCheckpointInputsV1& risk_corrections,
    risk::QuantityRiskScopeV1 scope) const {
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto before=recover_baseline(path_,proof,archive,registry,manifest,
                                      self_);
  if (!before || before->retired_!=retired_ ||
      before->manifest_!=manifest_) return std::nullopt;
  auto result=CurrentRetirementViewV1::read_combined(
      manifest,registry,oms,risk,risk_checkpoint,position_checkpoint,archive,
      reference,proof,active,risk_corrections,scope);
  const auto after=recover_baseline(path_,proof,archive,registry,manifest,
                                     self_);
  if (!result || !after || after->retired_!=retired_ ||
      after->manifest_!=manifest_) return std::nullopt;
  return result;
}

std::optional<CurrentRetirementReadV1>
DurableCurrentLineageAnchorV1::read_combined(
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    risk::QuantityRiskScopeV1 scope,
    const std::vector<positions::OpenedCorrectionSourceV2>&
        opened_corrections) const {
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto anchored=recover(path_,transition,history,current,self_);
  if (!anchored || anchored->retired_!=retired_ ||
      anchored->manifest_!=manifest_) return std::nullopt;
  const auto retired=DurableSuccessorManifestV1::
      recover_historical_prefix(retired_path_,transition,history,retired_);
  if (!retired) return std::nullopt;
  auto result=CurrentRetirementViewV1::read_combined(
      *retired,transition,history,current,scope,opened_corrections);
  const auto after=recover(path_,transition,history,current,self_);
  if (!result || !after || after->retired_!=retired_ ||
      after->manifest_!=manifest_) return std::nullopt;
  return result;
}

} // namespace gtrader::source_retirement
