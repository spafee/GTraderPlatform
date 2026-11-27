#include <gtrader/source_retirement/retirement_history_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::source_retirement {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;
struct BoundFile { std::filesystem::path path; Cut cut{}; };
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
class Reader {
  const Bytes& bytes_;
  std::size_t at_{};
public:
  explicit Reader(const Bytes& bytes):bytes_(bytes) {}
  [[nodiscard]] std::optional<std::uint64_t> integer(std::size_t count) {
    if (count>8 || count>bytes_.size()-at_) return std::nullopt;
    std::uint64_t value{};
    for (std::size_t i=0;i<count;++i) value=(value<<8)|bytes_[at_++];
    return value;
  }
  [[nodiscard]] std::optional<execution::IngressStreamV1> stream() {
    const auto tenant=integer(8),producer=integer(8),partition=integer(8),
               epoch=integer(8);
    if (!tenant || !producer || !partition || !epoch ||
        !*tenant || !*producer || !*partition || !*epoch) return std::nullopt;
    return execution::IngressStreamV1{*tenant,*producer,*partition,*epoch};
  }
  [[nodiscard]] std::optional<BoundFile> file() {
    const auto length=integer(2);
    if (!length || !*length || *length>4096 ||
        *length>bytes_.size()-at_) return std::nullopt;
    const std::string name(bytes_.begin()+static_cast<std::ptrdiff_t>(at_),
        bytes_.begin()+static_cast<std::ptrdiff_t>(at_+*length));
    at_+=static_cast<std::size_t>(*length);
    BoundFile result;
    result.path=name;
    if (!result.path.is_absolute() ||
        result.path.lexically_normal()!=result.path) return std::nullopt;
    for (auto& value:result.cut) {
      const auto parsed=integer(8);
      if (!parsed) return std::nullopt;
      value=*parsed;
    }
    if (!result.cut[0] || !result.cut[1] ||
        result.cut[3]>UINT32_MAX) return std::nullopt;
    return result;
  }
  [[nodiscard]] bool finished() const noexcept { return at_==bytes_.size(); }
};
std::uint32_t update_crc(std::uint32_t running,const std::uint8_t* data,
                         std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return running;
}
bool same_file(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat named{};
  return ::fstat(fd,&info)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(info.st_mode) && S_ISREG(named.st_mode) &&
      info.st_dev==named.st_dev && info.st_ino==named.st_ino;
}
bool stable(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
      a.st_size==b.st_size &&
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
bool matches_prefix(const BoundFile& bound,bool exact) {
  const int fd=::open(bound.path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  if (!same_file(fd,bound.path,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=bound.cut[0] ||
      static_cast<std::uint64_t>(before.st_ino)!=bound.cut[1] ||
      static_cast<std::uint64_t>(before.st_size)<bound.cut[2] ||
      (exact && static_cast<std::uint64_t>(before.st_size)!=bound.cut[2])) {
    ::close(fd); return false;
  }
  std::array<std::uint8_t,8192> buffer{};
  std::uint32_t running=0xffffffffU;
  bool ok=true;
  for (std::uint64_t at=0;ok && at<bound.cut[2];) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),bound.cut[2]-at));
    std::size_t done{};
    while (done<count) {
      const auto n=::pread(fd,buffer.data()+done,count-done,
                           static_cast<off_t>(at+done));
      if (n<0 && errno==EINTR) continue;
      if (n<=0) { ok=false; break; }
      done+=static_cast<std::size_t>(n);
    }
    if (ok) running=update_crc(running,buffer.data(),count);
    at+=count;
  }
  ok=ok && ::fsync(fd)==0 && same_file(fd,bound.path,after) &&
      stable(before,after) && sync_parent(bound.path) &&
      static_cast<std::uint32_t>(bound.cut[3])==~running;
  ::close(fd);
  return ok;
}
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return key(a)==key(b);
}
bool validate(const Bytes& evidence,const RetirementHistoryInputsV1& inputs) {
  if (!inputs.predecessor.validates_registered_prefix(inputs.registry) ||
      !inputs.registry.healthy() ||
      inputs.current_sources.size()!=inputs.registry.sources().size() ||
      inputs.current_sources.size()>1024 ||
      !inputs.producer.closed_and_matches(inputs.terminal) ||
      !same_stream(inputs.retiring_source.stream(),inputs.terminal.stream()))
    return false;
  for (std::size_t i=0;i<inputs.current_sources.size();++i) {
    const auto* source=inputs.current_sources[i];
    const auto& registered=inputs.registry.sources()[i];
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        !same_stream(source->stream(),registered.stream) ||
        source->path()!=registered.path ||
        !source->validated_wal_cut()) return false;
    const auto identity=source->file_identity();
    if (!identity || identity->device!=registered.device ||
        identity->inode!=registered.inode) return false;
  }
  if (evidence.size()<5 || evidence[0]!='G' || evidence[1]!='T' ||
      evidence[2]!='R' || evidence[3]!='E' || evidence[4]!='1')
    return false;
  Reader reader(evidence);
  const auto magic=reader.integer(5);
  const auto generation=reader.integer(8);
  const auto manifest=reader.file();
  const auto registry=reader.file();
  const auto count=reader.integer(2);
  if (!magic || !generation || *generation!=inputs.predecessor.generation() ||
      !manifest || !registry || !count || !*count || *count>256 ||
      *count>inputs.registry.sources().size() ||
      manifest->path!=inputs.predecessor.path() ||
      registry->path!=inputs.registry.path() ||
      !matches_prefix(*manifest,true) || !matches_prefix(*registry,false))
    return false;
  const auto manifest_id=inputs.predecessor.file_identity();
  if (manifest->cut[0]!=manifest_id.first ||
      manifest->cut[1]!=manifest_id.second) return false;
  execution_flow::SourceRegistryCutV1 registry_cut;
  registry_cut.device=registry->cut[0];
  registry_cut.inode=registry->cut[1];
  registry_cut.byte_size=registry->cut[2];
  registry_cut.prefix_crc32=static_cast<std::uint32_t>(registry->cut[3]);
  bool found_retiring=false;
  std::set<decltype(key(inputs.retiring_source.stream()))> seen_sources;
  for (std::size_t i=0;i<*count;++i) {
    const auto stream=reader.stream();
    const auto wal=reader.file();
    const auto durable=reader.integer(8),classified=reader.integer(8);
    if (!stream || !wal || !durable || !classified ||
        *durable!=*classified ||
        !seen_sources.insert(key(*stream)).second)
      return false;
    const auto& registered=inputs.registry.sources()[i];
    if (!same_stream(*stream,registered.stream) ||
        wal->path!=registered.path ||
        wal->cut[0]!=registered.device ||
        wal->cut[1]!=registered.inode)
      return false;
    registry_cut.sources.push_back(registered);
    const auto* source=inputs.current_sources[i];
    const bool retiring=source==&inputs.retiring_source;
    if (!matches_prefix(*wal,retiring) ||
        source->last_durable_sequence()<*durable ||
        source->last_classified_sequence()<*classified)
      return false;
    if (retiring) {
      if (found_retiring || *durable!=inputs.terminal.terminal_sequence() ||
          source->last_durable_sequence()!=*durable ||
          source->last_classified_sequence()!=*classified)
        return false;
      found_retiring=true;
    }
  }
  if (!found_retiring || !inputs.registry.verify_cut(registry_cut,
          execution_flow::SourceCutMatchMode::Prefix)) return false;
  const auto candidate=reader.file(),producer=reader.file();
  const auto oms=reader.file(),risk=reader.file();
  const auto risk_checkpoint=reader.file(),position_checkpoint=reader.file();
  if (!candidate || !producer || !oms || !risk ||
      !risk_checkpoint || !position_checkpoint ||
      candidate->path!=inputs.terminal.path() ||
      producer->path!=inputs.producer.path() ||
      std::pair{candidate->cut[0],candidate->cut[1]}!=
          inputs.terminal.file_identity() ||
      !matches_prefix(*candidate,true) || !matches_prefix(*producer,true) ||
      !matches_prefix(*oms,false) || !matches_prefix(*risk,false) ||
      !matches_prefix(*risk_checkpoint,false) ||
      !matches_prefix(*position_checkpoint,false)) return false;
  const auto risk_count=reader.integer(2);
  if (!risk_count || *risk_count>4096) return false;
  std::map<std::filesystem::path,Cut> correction_files;
  for (std::size_t i=0;i<*risk_count;++i) {
    const auto logical=reader.file(),recovery=reader.file();
    if (!logical || !recovery || !matches_prefix(*logical,false) ||
        !matches_prefix(*recovery,false) ||
        !correction_files.emplace(logical->path,logical->cut).second ||
        !correction_files.emplace(recovery->path,recovery->cut).second)
      return false;
  }
  const auto position_count=reader.integer(2);
  if (!position_count || *position_count!=*risk_count) return false;
  std::set<decltype(key(inputs.retiring_source.stream()))> correction_streams;
  for (std::size_t i=0;i<*position_count;++i) {
    const auto stream=reader.stream();
    const auto logical=reader.file(),recovery=reader.file();
    if (!stream || !logical || !recovery ||
        !correction_streams.insert(key(*stream)).second ||
        correction_files.find(logical->path)==correction_files.end() ||
        correction_files.find(recovery->path)==correction_files.end() ||
        correction_files.at(logical->path)!=logical->cut ||
        correction_files.at(recovery->path)!=recovery->cut)
      return false;
  }
  return reader.finished() &&
      inputs.registry.verify_cut(registry_cut,
          execution_flow::SourceCutMatchMode::Prefix) &&
      inputs.predecessor.validates_registered_prefix(inputs.registry) &&
      inputs.producer.closed_and_matches(inputs.terminal);
}
} // namespace

bool validates_retirement_history_v1(
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& inputs) {
  const auto bound=DurableRetirementTransitionV1::recover_bound(
      transition.path(),transition.bound_cut());
  if (!bound || bound->evidence()!=transition.evidence() ||
      !validate(bound->evidence(),inputs)) return false;
  const auto after=DurableRetirementTransitionV1::recover_bound(
      transition.path(),transition.bound_cut());
  return after && after->evidence()==bound->evidence() &&
      validate(after->evidence(),inputs);
}

} // namespace gtrader::source_retirement
