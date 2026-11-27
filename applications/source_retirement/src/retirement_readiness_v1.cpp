#include <gtrader/source_retirement/retirement_readiness_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::source_retirement {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;

void put(Bytes& out,std::uint64_t value,int width=8) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
void put_cut(Bytes& out,const Cut& cut) {
  for (const auto part:cut) put(out,part);
}
std::uint32_t crc_update(std::uint32_t running,const std::uint8_t* data,
                         std::size_t size) {
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return running;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
std::optional<Cut> file_cut(const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  if (::fstat(fd,&before)!=0 || before.st_size<0 ||
      !same_file(fd,path)) { ::close(fd); return std::nullopt; }
  std::array<std::uint8_t,8192> buffer{};
  std::uint32_t running=0xffffffffU;
  const auto size=static_cast<std::uint64_t>(before.st_size);
  bool ok=true;
  for (std::uint64_t at=0;ok && at<size;) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),size-at));
    std::size_t done{};
    while (done<count) {
      const auto n=::pread(fd,buffer.data()+done,count-done,
                           static_cast<off_t>(at+done));
      if (n<0 && errno==EINTR) continue;
      if (n<=0) { ok=false; break; }
      done+=static_cast<std::size_t>(n);
    }
    if (ok) running=crc_update(running,buffer.data(),count);
    at+=count;
  }
  ok=ok && ::fstat(fd,&after)==0 && before.st_size==after.st_size &&
#ifdef __APPLE__
      before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
      before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
      before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
      before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec &&
#else
      before.st_mtim.tv_sec==after.st_mtim.tv_sec &&
      before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
      before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
      before.st_ctim.tv_nsec==after.st_ctim.tv_nsec &&
#endif
      same_file(fd,path);
  ::close(fd);
  if (!ok) return std::nullopt;
  return Cut{static_cast<std::uint64_t>(before.st_dev),
             static_cast<std::uint64_t>(before.st_ino),size,~running};
}
bool put_file(Bytes& out,const std::filesystem::path& path,
              std::optional<Cut> expected={}) {
  const auto name=path.string();
  if (name.size()>4096 || name.empty()) return false;
  const auto cut=file_cut(path);
  if (!cut || (expected && *cut!=*expected)) return false;
  put(out,name.size(),2);
  out.insert(out.end(),name.begin(),name.end());
  put_cut(out,*cut);
  return true;
}
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
void put_stream(Bytes& out,const execution::IngressStreamV1& stream) {
  put(out,stream.tenant_id); put(out,stream.producer_id);
  put(out,stream.partition_key); put(out,stream.epoch);
}
std::optional<Bytes> snapshot(const RetirementReadinessInputsV1& inputs) {
  const auto& manifest=inputs.manifest;
  const auto& registry=inputs.registry;
  const auto& retiring=inputs.retiring_source;
  std::vector<positions::OpenedCorrectionSourceV2> opened_corrections;
  std::set<decltype(key(retiring.stream()))> correction_streams;
  for (const auto& [journal,recovery]:inputs.risk_corrections) {
    if (!journal || !recovery) return std::nullopt;
    const auto& source=recovery->binding().correction_source;
    const execution::IngressStreamV1 stream{source.tenant_id,
        source.producer_id,source.partition_key,source.epoch};
    const auto found=std::find_if(inputs.position_corrections.begin(),
        inputs.position_corrections.end(),[&](const auto& location) {
          return key(location.stream)==key(stream) &&
              location.correction_path==journal->path() &&
              location.checkpoint_path==recovery->path();
        });
    if (found==inputs.position_corrections.end() ||
        !correction_streams.insert(key(stream)).second) return std::nullopt;
    opened_corrections.push_back({stream,journal,recovery});
  }
  if (opened_corrections.size()!=inputs.position_corrections.size())
    return std::nullopt;
  if (!manifest.matches(registry) || !registry.healthy() ||
      !inputs.oms.healthy() || !inputs.risk.healthy() ||
      inputs.sources.empty() || inputs.sources.size()>256 ||
      inputs.sources.size()!=registry.sources().size() ||
      inputs.risk_corrections.size()>4096 ||
      inputs.position_corrections.size()>4096 ||
      key(inputs.terminal.stream())!=key(retiring.stream()) ||
      !inputs.producer.closed_and_matches(inputs.terminal) ||
      retiring.last_durable_sequence()!=inputs.terminal.terminal_sequence() ||
      retiring.last_classified_sequence()!=
          inputs.terminal.terminal_sequence() || retiring.gap_state() ||
      !inputs.risk_checkpoint.verify(manifest,registry,inputs.risk,
          inputs.oms,inputs.sources,inputs.risk_corrections) ||
      !inputs.position_checkpoint.verify(manifest,registry,inputs.oms,
          inputs.position_corrections,inputs.sources,opened_corrections))
    return std::nullopt;
  const auto registry_cut=registry.capture_cut();
  const auto risk_cut=inputs.risk_checkpoint.validated_checkpoint_file_cut();
  const auto position_cut=
      inputs.position_checkpoint.validated_checkpoint_file_cut();
  const auto oms_position=inputs.oms.journal_position();
  const auto risk_position=inputs.risk.journal_position();
  if (!registry_cut || !risk_cut || !position_cut ||
      !oms_position || !risk_position ||
      registry_cut->sources.size()!=inputs.sources.size() ||
      !registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact)) return std::nullopt;
  Bytes out{'G','T','R','E','1'};
  put(out,manifest.generation());
  const auto manifest_id=manifest.file_identity();
  const auto manifest_file=file_cut(manifest.path());
  if (!manifest_file || (*manifest_file)[0]!=manifest_id.first ||
      (*manifest_file)[1]!=manifest_id.second ||
      !put_file(out,manifest.path(),manifest_file)) return std::nullopt;
  if (!put_file(out,registry.path(),Cut{registry_cut->device,
      registry_cut->inode,registry_cut->byte_size,
      registry_cut->prefix_crc32})) return std::nullopt;
  put(out,registry_cut->sources.size(),2);
  bool found_retiring=false;
  for (std::size_t i=0;i<inputs.sources.size();++i) {
    const auto* source=inputs.sources[i];
    const auto& registered=registry_cut->sources[i];
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->path()!=registered.path ||
        key(source->stream())!=key(registered.stream) ||
        source->gap_state() ||
        source->last_durable_sequence()!=
            source->last_classified_sequence()) return std::nullopt;
    const auto identity=source->file_identity();
    const auto observed=source->validated_wal_cut();
    if (!identity || !observed || identity->device!=registered.device ||
        identity->inode!=registered.inode) return std::nullopt;
    const auto bound=Cut{identity->device,identity->inode,
        observed->first,observed->second};
    put_stream(out,registered.stream);
    if (!put_file(out,registered.path,bound)) return std::nullopt;
    put(out,source->last_durable_sequence());
    put(out,source->last_classified_sequence());
    if (source==&retiring) found_retiring=true;
  }
  if (!found_retiring ||
      !put_file(out,inputs.terminal.path()) ||
      !put_file(out,inputs.producer.path()) ||
      !put_file(out,inputs.oms.path()) ||
      !put_file(out,inputs.risk.path()) ||
      !put_file(out,inputs.risk_checkpoint.path(),risk_cut) ||
      !put_file(out,inputs.position_checkpoint.path(),position_cut))
    return std::nullopt;
  const auto oms_cut=file_cut(inputs.oms.path());
  const auto ledger_cut=file_cut(inputs.risk.path());
  if (!oms_cut || !ledger_cut ||
      std::array{(*oms_cut)[0],(*oms_cut)[1],(*oms_cut)[2]}!=*oms_position ||
      std::array{(*ledger_cut)[0],(*ledger_cut)[1],(*ledger_cut)[2]}!=
          *risk_position) return std::nullopt;
  put(out,inputs.risk_corrections.size(),2);
  for (const auto& [journal,recovery]:inputs.risk_corrections) {
    if (!journal || !recovery || !put_file(out,journal->path()) ||
        !put_file(out,recovery->path())) return std::nullopt;
  }
  put(out,inputs.position_corrections.size(),2);
  for (const auto& location:inputs.position_corrections) {
    put_stream(out,location.stream);
    if (!put_file(out,location.correction_path) ||
        !put_file(out,location.checkpoint_path)) return std::nullopt;
  }
  if (!registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !inputs.producer.closed_and_matches(inputs.terminal) ||
      !inputs.risk_checkpoint.verify(manifest,registry,inputs.risk,
          inputs.oms,inputs.sources,inputs.risk_corrections) ||
      !inputs.position_checkpoint.verify(manifest,registry,inputs.oms,
          inputs.position_corrections,inputs.sources,opened_corrections))
    return std::nullopt;
  return out;
}
} // namespace

std::optional<RetirementReadinessV1> RetirementReadinessV1::capture(
    const RetirementReadinessInputsV1& inputs) {
  const auto before=snapshot(inputs);
  if (!before) return std::nullopt;
  const auto after=snapshot(inputs);
  if (!after || *after!=*before) return std::nullopt;
  RetirementReadinessV1 result;
  result.evidence_=*before;
  return result;
}

bool RetirementReadinessV1::matches_exact(
    const RetirementReadinessInputsV1& inputs) const {
  const auto current=snapshot(inputs);
  return current && *current==evidence_ && snapshot(inputs)==current;
}

} // namespace gtrader::source_retirement
