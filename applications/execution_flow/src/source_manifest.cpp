#include <gtrader/execution_flow/source_manifest.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {
constexpr std::size_t kHeader2=22, kHeader3=50, kEntry=48,
                      kTrailer=8, kMax=1024;
constexpr std::uint32_t kMarker=0x434f4d54;
using Predecessor=std::array<std::uint64_t,4>;
auto key(const execution::IngressStreamV1& s) {
  return std::tuple{s.tenant_id,s.producer_id,s.partition_key,s.epoch};
}
void put(std::vector<std::uint8_t>& b,std::uint64_t v,int bytes) {
  for (int i=bytes-1;i>=0;--i) b.push_back(static_cast<std::uint8_t>(v>>(i*8)));
}
std::uint64_t get(const std::vector<std::uint8_t>& b,std::size_t at,int bytes) {
  std::uint64_t v{};
  for (int i=0;i<bytes;++i) v=(v<<8)|b[at+static_cast<std::size_t>(i)];
  return v;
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
bool ordered(const std::vector<execution::IngressStreamV1>& streams) {
  if (streams.empty() || streams.size()>kMax) return false;
  for (std::size_t i=0;i<streams.size();++i) {
    const auto& s=streams[i];
    if (!s.tenant_id || !s.producer_id || !s.partition_key || !s.epoch ||
        (i && !(key(streams[i-1])<key(s)))) return false;
  }
  return true;
}
bool same_file(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat named{};
  return ::fstat(fd,&info)==0 && ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(info.st_mode) && S_ISREG(named.st_mode) &&
         info.st_dev==named.st_dev && info.st_ino==named.st_ino;
}
bool registered_paths_match(
    const std::vector<RegisteredIngressSourceV1>& sources) {
  for (const auto& source : sources) {
    struct stat info{};
    if (::lstat(source.path.c_str(),&info)!=0 ||
        !S_ISREG(info.st_mode) ||
        static_cast<std::uint64_t>(info.st_dev)!=source.device ||
        static_cast<std::uint64_t>(info.st_ino)!=source.inode)
      return false;
  }
  return true;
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
bool write_all(int fd,const std::vector<std::uint8_t>& b) {
  std::size_t at{};
  while (at<b.size()) {
    const auto n=::write(fd,b.data()+at,b.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_all(int fd,std::vector<std::uint8_t>& b) {
  std::size_t at{};
  while (at<b.size()) {
    const auto n=::read(fd,b.data()+at,b.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
std::vector<std::uint8_t> encode(
    std::uint64_t generation,
    const std::vector<execution::IngressStreamV1>& streams,
    const std::vector<std::pair<std::uint64_t,std::uint64_t>>& identities,
    const std::optional<Predecessor>& predecessor) {
  std::vector<std::uint8_t> b{'G','T','M',
      static_cast<std::uint8_t>(predecessor ? '3' : '2')};
  put(b,(predecessor ? kHeader3 : kHeader2)+
        kEntry*streams.size()+kTrailer,4);
  put(b,predecessor ? 3 : 2,2);
  put(b,generation,8); put(b,streams.size(),4);
  if (predecessor) {
    put(b,(*predecessor)[0],8); put(b,(*predecessor)[1],8);
    put(b,(*predecessor)[2],8); put(b,(*predecessor)[3],4);
  }
  for (std::size_t i=0;i<streams.size();++i) {
    const auto& s=streams[i];
    put(b,s.tenant_id,8); put(b,s.producer_id,8);
    put(b,s.partition_key,8); put(b,s.epoch,8);
    put(b,identities[i].first,8); put(b,identities[i].second,8);
  }
  put(b,crc(b.data(),b.size()),4); put(b,kMarker,4);
  return b;
}
bool decode(const std::vector<std::uint8_t>& b,std::uint64_t& generation,
            std::vector<execution::IngressStreamV1>& streams,
            std::vector<std::pair<std::uint64_t,std::uint64_t>>& identities,
            std::optional<Predecessor>& predecessor) {
  if (b.size()<kHeader2+kTrailer || b[0]!='G' || b[1]!='T' ||
      b[2]!='M' || (b[3]!='2' && b[3]!='3') ||
      get(b,4,4)!=b.size() ||
      get(b,8,2)!=(b[3]=='3' ? 3U : 2U) ||
      get(b,b.size()-4,4)!=kMarker ||
      get(b,b.size()-8,4)!=crc(b.data(),b.size()-8)) return false;
  const bool linked=b[3]=='3';
  const auto header=linked ? kHeader3 : kHeader2;
  generation=get(b,10,8);
  const auto count=get(b,18,4);
  if (!generation || !count || count>kMax ||
      b.size()!=header+kEntry*count+kTrailer) return false;
  if (linked) {
    predecessor=Predecessor{get(b,22,8),get(b,30,8),
                            get(b,38,8),get(b,46,4)};
    if (generation<2 || (*predecessor)[0]!=generation-1 ||
        !(*predecessor)[1] || !(*predecessor)[2]) return false;
  }
  for (std::size_t i=0;i<count;++i) {
    const auto at=header+i*kEntry;
    streams.push_back({get(b,at,8),get(b,at+8,8),
                       get(b,at+16,8),get(b,at+24,8)});
    identities.emplace_back(get(b,at+32,8),get(b,at+40,8));
  }
  if (!ordered(streams)) return false;
  return std::all_of(identities.begin(),identities.end(),[](const auto& id) {
    return id.first && id.second;
  });
}
} // namespace

std::optional<DurableSourceManifestV1>
DurableSourceManifestV1::publish_generation(
    const std::filesystem::path& path,std::uint64_t generation,
    const DurableIngressSourceRegistry& registry,
    const std::vector<execution::IngressStreamV1>& required,
    std::optional<std::array<std::uint64_t,4>> predecessor) {
  if (!generation || !registry.path_identity_matches() ||
      !path.is_absolute() || path.lexically_normal()!=path) return std::nullopt;
  const auto registry_cut=registry.capture_cut();
  if (!registry_cut) return std::nullopt;
  auto registered=registry_cut->sources;
  std::sort(registered.begin(),registered.end(),[](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  std::vector<execution::IngressStreamV1> streams;
  std::vector<std::pair<std::uint64_t,std::uint64_t>> identities;
  for (const auto& source : registered) {
    streams.push_back(source.stream);
    identities.emplace_back(source.device,source.inode);
  }
  auto expected=required;
  std::sort(expected.begin(),expected.end(),[](const auto& a,const auto& b) {
    return key(a)<key(b);
  });
  if (!ordered(streams) || !ordered(expected) ||
      streams.size()!=expected.size()) return std::nullopt;
  for (std::size_t i=0;i<streams.size();++i)
    if (key(streams[i])!=key(expected[i])) return std::nullopt;
  if (!registered_paths_match(registered) ||
      !registry.path_identity_matches()) return std::nullopt;
  const auto bytes=encode(generation,streams,identities,predecessor);
  const int fd=::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|
                     O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (fd<0) return std::nullopt;
  struct stat info{};
  const bool ok=write_all(fd,bytes) && ::fsync(fd)==0 &&
                same_file(fd,path,info) && sync_parent(path) &&
                registry.path_identity_matches() &&
                registered_paths_match(registered) &&
                registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact);
  ::close(fd);
  if (!ok) return std::nullopt;
  DurableSourceManifestV1 result;
  result.path_=path;
  result.device_=static_cast<std::uint64_t>(info.st_dev);
  result.inode_=static_cast<std::uint64_t>(info.st_ino);
  result.generation_=generation;
  result.checksum_=static_cast<std::uint32_t>(
      get(bytes,bytes.size()-8,4));
  result.frame_size_=bytes.size();
  result.frame_crc_=crc(bytes.data(),bytes.size());
  result.predecessor_frame_=std::move(predecessor);
  result.required_=std::move(streams);
  result.file_identities_=std::move(identities);
  result.healthy_=true;
  return result;
}

std::optional<DurableSourceManifestV1> DurableSourceManifestV1::publish(
    const std::filesystem::path& path,std::uint64_t generation,
    const DurableIngressSourceRegistry& registry,
    const std::vector<execution::IngressStreamV1>& required) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (generation!=1) return std::nullopt;
  return publish_generation(path,generation,registry,required,std::nullopt);
}

std::optional<DurableSourceManifestV1> DurableSourceManifestV1::recover(
    const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat info{};
  if (!same_file(fd,path,info) || info.st_size<0 ||
      info.st_size>static_cast<off_t>(kHeader3+kEntry*kMax+kTrailer)) {
    ::close(fd); return std::nullopt;
  }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(info.st_size));
  const bool ok=read_all(fd,bytes) && same_file(fd,path,info) &&
                static_cast<std::size_t>(info.st_size)==bytes.size();
  ::close(fd);
  DurableSourceManifestV1 result;
  if (!ok || !decode(bytes,result.generation_,result.required_,
                     result.file_identities_,result.predecessor_frame_))
    return std::nullopt;
  result.path_=path;
  result.device_=static_cast<std::uint64_t>(info.st_dev);
  result.inode_=static_cast<std::uint64_t>(info.st_ino);
  result.checksum_=static_cast<std::uint32_t>(
      get(bytes,bytes.size()-8,4));
  result.frame_size_=bytes.size();
  result.frame_crc_=crc(bytes.data(),bytes.size());
  result.healthy_=true;
  return result;
}

bool DurableSourceManifestV1::matches_registered_subset(
    const DurableIngressSourceRegistry& registry,
    bool require_exact_membership) const {
  if (!healthy_ ||
      (generation_>1 && (!predecessor_frame_ || lineage_.empty())) ||
      (generation_==1 && predecessor_frame_)) return false;
  if (generation_>1) {
    const auto& prior=lineage_.back();
    if (*predecessor_frame_!=Predecessor{prior.generation,prior.device,
                                        prior.inode,prior.checksum})
      return false;
  }
  for (const auto& prior : lineage_) {
    const auto file=recover(prior.path);
    if (!file || file->device_!=prior.device ||
        file->inode_!=prior.inode ||
        file->generation_!=prior.generation ||
        file->checksum_!=prior.checksum) return false;
  }
  const auto current=recover(path_);
  if (!current || current->fingerprint()!=fingerprint() ||
      current->generation_!=generation_ ||
      current->checksum_!=checksum_ ||
      current->predecessor_frame_!=predecessor_frame_ ||
      current->required_.size()!=required_.size() ||
      current->file_identities_!=file_identities_) return false;
  for (std::size_t i=0;i<required_.size();++i)
    if (key(current->required_[i])!=key(required_[i])) return false;
  const auto registered=registry.validated_registrations();
  if (!registered ||
      (require_exact_membership && required_.size()!=registered->size()) ||
      !registered_paths_match(*registered)) return false;
  for (std::size_t i=0;i<required_.size();++i) {
    const auto found=std::find_if(registered->begin(),
        registered->end(),[&](const auto& source) {
          return key(source.stream)==key(required_[i]);
        });
    if (found==registered->end() ||
        std::pair{found->device,found->inode}!=file_identities_[i])
      return false;
  }
  return registry.path_identity_matches();
}

bool DurableSourceManifestV1::permits_addition(
    std::uint64_t next_generation,
    const DurableIngressSourceRegistry& registry) const {
  if (generation_==UINT64_MAX || next_generation!=generation_+1 ||
      registry.sources().size()<=required_.size() ||
      !matches_registered_subset(registry)) return false;
  using Scope=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  std::map<Scope,std::uint64_t> latest_epoch;
  const auto scope=[](const auto& stream) {
    return Scope{stream.tenant_id,stream.producer_id,stream.partition_key};
  };
  for (const auto& old : required_)
    latest_epoch[scope(old)]=std::max(latest_epoch[scope(old)],old.epoch);
  for (const auto& source : registry.sources()) {
    const auto prior=std::find_if(required_.begin(),required_.end(),
        [&](const auto& stream) { return key(stream)==key(source.stream); });
    if (prior!=required_.end()) continue;
    auto& latest=latest_epoch[scope(source.stream)];
    if (source.stream.epoch<=latest) return false;
    latest=source.stream.epoch;
  }
  return true;
}

std::optional<DurableSourceManifestV1>
DurableSourceManifestV1::publish_next(
    const std::filesystem::path& path,std::uint64_t generation,
    const DurableIngressSourceRegistry& registry,
    const std::vector<execution::IngressStreamV1>& required,
    const DurableSourceManifestV1& predecessor) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!predecessor.permits_addition(generation,registry) ||
      path==predecessor.path_) return std::nullopt;
  const Predecessor bound{predecessor.generation_,predecessor.device_,
                          predecessor.inode_,predecessor.checksum_};
  auto next=publish_generation(path,generation,registry,required,bound);
  if (!next) return std::nullopt;
  next->lineage_=predecessor.lineage_;
  next->lineage_.push_back({predecessor.path_,predecessor.device_,
                            predecessor.inode_,predecessor.generation_,
                            predecessor.checksum_});
  if (!next->matches(registry)) return std::nullopt;
  return next;
}

std::optional<DurableSourceManifestV1>
DurableSourceManifestV1::recover_next(
    const std::filesystem::path& path,
    const DurableSourceManifestV1& predecessor,
    const DurableIngressSourceRegistry& registry) {
  auto next=recover(path);
  if (!next || !predecessor.permits_addition(next->generation_,registry) ||
      path==predecessor.path_) return std::nullopt;
  const Predecessor bound{predecessor.generation_,predecessor.device_,
                          predecessor.inode_,predecessor.checksum_};
  if (next->predecessor_frame_!=bound) return std::nullopt;
  next->lineage_=predecessor.lineage_;
  next->lineage_.push_back({predecessor.path_,predecessor.device_,
                            predecessor.inode_,predecessor.generation_,
                            predecessor.checksum_});
  if (!next->matches(registry)) return std::nullopt;
  return next;
}

std::optional<DurableSourceManifestV1>
DurableSourceManifestV1::recover_next_prefix(
    const std::filesystem::path& path,
    const DurableSourceManifestV1& predecessor,
    const DurableIngressSourceRegistry& registry) {
  auto next=recover(path);
  if (!next || path==predecessor.path_ ||
      predecessor.generation_==UINT64_MAX ||
      next->generation_!=predecessor.generation_+1 ||
      next->required_.size()<=predecessor.required_.size() ||
      next->required_.size()>registry.sources().size() ||
      !predecessor.validates_registered_prefix(registry))
    return std::nullopt;
  const Predecessor bound{predecessor.generation_,predecessor.device_,
                          predecessor.inode_,predecessor.checksum_};
  if (next->predecessor_frame_!=bound) return std::nullopt;
  auto registered=std::vector<RegisteredIngressSourceV1>(
      registry.sources().begin(),registry.sources().begin()+
          static_cast<std::ptrdiff_t>(next->required_.size()));
  std::sort(registered.begin(),registered.end(),[](const auto& a,
                                                     const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  for (std::size_t i=0;i<next->required_.size();++i) {
    if (key(next->required_[i])!=key(registered[i].stream) ||
        next->file_identities_[i]!=
            std::pair{registered[i].device,registered[i].inode})
      return std::nullopt;
  }
  for (std::size_t i=0;i<predecessor.required_.size();++i) {
    const auto prior=std::find_if(next->required_.begin(),
        next->required_.end(),[&](const auto& stream) {
          return key(stream)==key(predecessor.required_[i]);
        });
    if (prior==next->required_.end() ||
        next->file_identities_[static_cast<std::size_t>(
            prior-next->required_.begin())]!=predecessor.file_identities_[i])
      return std::nullopt;
  }
  next->lineage_=predecessor.lineage_;
  next->lineage_.push_back({predecessor.path_,predecessor.device_,
                            predecessor.inode_,predecessor.generation_,
                            predecessor.checksum_});
  if (!next->validates_registered_prefix(registry)) return std::nullopt;
  return next;
}

bool DurableSourceManifestV1::matches(
    const DurableIngressSourceRegistry& registry) const {
  return matches_registered_subset(registry,true);
}

bool DurableSourceManifestV1::contains_ancestor(
    const DurableSourceManifestV1& ancestor) const {
  if (!healthy_ || !ancestor.healthy_ ||
      generation_<=ancestor.generation_) return false;
  return std::any_of(lineage_.begin(),lineage_.end(),
      [&](const LineageFile& prior) {
        return prior.path==ancestor.path_ &&
            prior.device==ancestor.device_ &&
            prior.inode==ancestor.inode_ &&
            prior.generation==ancestor.generation_ &&
            prior.checksum==ancestor.checksum_;
      });
}

std::optional<ManifestSourceSubscriptionV1> open_manifest_sources(
    const DurableSourceManifestV1& manifest,
    const DurableIngressSourceRegistry& registry,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  if (!manifest.matches(registry)) return std::nullopt;
  auto sources=open_registered_sources(registry,
      std::move(reconciliation_verifier),std::move(recovery_admission));
  if (!sources || sources->size()!=manifest.required().size() ||
      !manifest.matches(registry)) return std::nullopt;
  return ManifestSourceSubscriptionV1{manifest.generation(),
      manifest.file_identity(),std::move(*sources)};
}

} // namespace gtrader::execution_flow
