#include <gtrader/positions/durable_position_checkpoint_v2.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::positions {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;
constexpr std::array<std::uint8_t,4> kMagic{'G','P','C','2'};
constexpr std::array<std::uint8_t,4> kBaselineMagic{'G','P','C','3'};
constexpr std::array<std::uint8_t,4> kCumulativeMagic{'G','P','C','4'};
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMaxFrame=2*1024*1024;

void put(Bytes& out,std::uint64_t value,int width=8) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& in,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i) value=(value<<8)|in[at+i];
  return value;
}
std::uint32_t crc_update(std::uint32_t crc,const std::uint8_t* data,
                         std::size_t count) {
  for (std::size_t i=0;i<count;++i) {
    crc^=data[i];
    for (int bit=0;bit<8;++bit)
      crc=(crc>>1)^(0xedb88320U&(0U-(crc&1U)));
  }
  return crc;
}
std::uint32_t crc(const Bytes& bytes,std::size_t count) {
  return ~crc_update(0xffffffffU,bytes.data(),count);
}
bool read_exact(int fd,std::uint64_t offset,std::uint8_t* out,
                std::size_t size) {
  std::size_t done{};
  while (done<size) {
    const auto n=::pread(fd,out+done,size-done,
                          static_cast<off_t>(offset+done));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    done+=static_cast<std::size_t>(n);
  }
  return true;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t done{};
  while (done<bytes.size()) {
    const auto n=::write(fd,bytes.data()+done,bytes.size()-done);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    done+=static_cast<std::size_t>(n);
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
  const int dir=::open(path.parent_path().c_str(),
      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (dir<0) return false;
  const bool ok=::fsync(dir)==0;
  ::close(dir);
  return ok;
}
std::optional<Cut> file_cut(const std::filesystem::path& path,
                            std::optional<std::uint64_t> prefix_size={}) {
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return std::nullopt;
  struct stat before{};
  if (::fstat(fd,&before)!=0 || !S_ISREG(before.st_mode) ||
      before.st_size<0 || !same_file(fd,path)) {
    ::close(fd); return std::nullopt;
  }
  if (prefix_size && *prefix_size>static_cast<std::uint64_t>(before.st_size)) {
    ::close(fd); return std::nullopt;
  }
  Cut cut{static_cast<std::uint64_t>(before.st_dev),
          static_cast<std::uint64_t>(before.st_ino),
          prefix_size.value_or(static_cast<std::uint64_t>(before.st_size)),0};
  std::array<std::uint8_t,8192> block{};
  std::uint32_t running=0xffffffffU;
  for (std::uint64_t at=0;at<cut[2];) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),cut[2]-at));
    if (!read_exact(fd,at,block.data(),count)) {
      ::close(fd); return std::nullopt;
    }
    running=crc_update(running,block.data(),count);
    at+=count;
  }
  struct stat after{};
  const bool stable=::fstat(fd,&after)==0 &&
      before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
      before.st_size==after.st_size &&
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
  if (!stable) return std::nullopt;
  cut[3]=~running;
  return cut;
}
bool put_path_cut(Bytes& out,const std::filesystem::path& path,
                  const Cut& cut) {
  const auto value=path.string();
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      value.empty() || value.size()>4096) return false;
  put(out,value.size(),2);
  out.insert(out.end(),value.begin(),value.end());
  for (const auto field:cut) put(out,field);
  return true;
}
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
using StreamKey=decltype(key(execution::IngressStreamV1{}));
struct SourceState {
  StreamKey stream;
  std::uint64_t device{},inode{},durable{},classified{},fact_count{};
  std::uint64_t correction_id{},correction_device{},correction_inode{};
  bool reconciled{};
};
using BoundFile=PositionCheckpointBoundFileV2;
struct Evidence {
  std::uint16_t version{2};
  std::uint64_t generation{};
  std::size_t lots_offset{},lot_count{};
  std::vector<SourceState> sources;
  std::vector<BoundFile> files;
};
bool read_path_cut(const Bytes& payload,std::size_t& at,BoundFile& result) {
  if (at>payload.size() || payload.size()-at<2) return false;
  const auto length=get(payload,at,2);
  at+=2;
  if (!length || length>4096 || payload.size()-at<length+32)
    return false;
  result.path=std::string(payload.begin()+static_cast<std::ptrdiff_t>(at),
                          payload.begin()+static_cast<std::ptrdiff_t>(at+length));
  at+=static_cast<std::size_t>(length);
  for (auto& value:result.cut) {
    value=get(payload,at,8);
    at+=8;
  }
  return result.path.is_absolute() &&
         result.path.lexically_normal()==result.path &&
         result.cut[0] && result.cut[1];
}
std::optional<Evidence> decode_evidence(const Bytes& payload,
                                        std::uint16_t version=2) {
  if (version!=2 && version!=3 && version!=4) return std::nullopt;
  if (payload.size()<66 || !get(payload,0,8) || !get(payload,8,8))
    return std::nullopt;
  Evidence result;
  result.version=version;
  result.generation=get(payload,16,8);
  if (!result.generation) return std::nullopt;
  const auto source_count=get(payload,64,2);
  if (source_count>1024 || (version==2 && !source_count))
    return std::nullopt;
  std::size_t at=66;
  for (std::size_t i=0;i<source_count;++i) {
    if (payload.size()-at<97) return std::nullopt;
    const execution::IngressStreamV1 stream{
        get(payload,at,8),get(payload,at+8,8),
        get(payload,at+16,8),get(payload,at+24,8)};
    SourceState source{key(stream)};
    source.device=get(payload,at+32,8);
    source.inode=get(payload,at+40,8);
    source.durable=get(payload,at+48,8);
    source.classified=get(payload,at+56,8);
    source.fact_count=get(payload,at+64,8);
    source.correction_id=get(payload,at+72,8);
    source.correction_device=get(payload,at+80,8);
    source.correction_inode=get(payload,at+88,8);
    if (payload[at+96]>1 || !source.device || !source.inode ||
        source.classified>source.durable ||
        (i && !(result.sources.back().stream<source.stream)))
      return std::nullopt;
    source.reconciled=payload[at+96]==1;
    result.sources.push_back(source);
    at+=97;
  }
  if (payload.size()-at<2) return std::nullopt;
  const auto lot_count=get(payload,at,2);
  at+=2;
  if (lot_count>(payload.size()-at)/32) return std::nullopt;
  result.lots_offset=at;
  result.lot_count=static_cast<std::size_t>(lot_count);
  at+=static_cast<std::size_t>(lot_count)*32;
  std::set<std::filesystem::path> paths;
  for (std::size_t i=0;i<3+source_count;++i) {
    BoundFile file;
    if (!read_path_cut(payload,at,file) || !paths.insert(file.path).second)
      return std::nullopt;
    result.files.push_back(std::move(file));
  }
  if (payload.size()-at<2) return std::nullopt;
  const auto correction_count=get(payload,at,2);
  at+=2;
  if (correction_count>1024) return std::nullopt;
  for (std::size_t i=0;i<2*correction_count;++i) {
    BoundFile file;
    if (!read_path_cut(payload,at,file) || !paths.insert(file.path).second)
      return std::nullopt;
    result.files.push_back(std::move(file));
  }
  if (version>=3) {
    if (correction_count!=0) return std::nullopt;
    for (std::size_t i=0;i<(version==4 ? 4U : 3U);++i) {
      BoundFile file;
      if (!read_path_cut(payload,at,file) ||
          !paths.insert(file.path).second) return std::nullopt;
      result.files.push_back(std::move(file));
    }
  }
  if (at!=payload.size()) return std::nullopt;
  return result;
}
bool follows(const Evidence& old,const Evidence& next) {
  if (old.version!=next.version ||
      old.generation>next.generation ||
      old.sources.size()>next.sources.size() ||
      old.files.size()<3 || next.files.size()<3 ||
      old.files[1].path!=next.files[1].path ||
      old.files[2].path!=next.files[2].path ||
      old.files[1].cut[0]!=next.files[1].cut[0] ||
      old.files[1].cut[1]!=next.files[1].cut[1] ||
      old.files[2].cut[0]!=next.files[2].cut[0] ||
      old.files[2].cut[1]!=next.files[2].cut[1]) return false;
  if (old.version>=3) {
    const auto extras=old.version==4 ? 4U : 3U;
    if (old.files.size()<3+extras || next.files.size()<3+extras)
      return false;
    for (std::size_t i=0;i<extras;++i) {
      const auto& a=old.files[old.files.size()-extras+i];
      const auto& b=next.files[next.files.size()-extras+i];
      if (i+1<extras) {
        // A new sealed archive/baseline may cover a reconciled correction.
        // The prior frame remains bound to its original immutable paths.
        if (a.path==b.path && a.cut!=b.cut) return false;
      } else if (a.path!=b.path || a.cut[0]!=b.cut[0] ||
                 a.cut[1]!=b.cut[1] || a.cut[2]>b.cut[2])
        return false;
    }
  }
  for (const auto& source:old.sources) {
    const auto found=std::find_if(next.sources.begin(),next.sources.end(),
        [&](const auto& value) { return value.stream==source.stream; });
    if (found==next.sources.end() || found->device!=source.device ||
        found->inode!=source.inode || found->durable<source.durable ||
        found->classified<source.classified ||
        found->fact_count<source.fact_count ||
        (source.reconciled &&
         (!found->reconciled || found->correction_id!=source.correction_id ||
          found->correction_device!=source.correction_device ||
          found->correction_inode!=source.correction_inode))) return false;
  }
  return true;
}
bool evidence_prefixes_match(const Evidence& evidence) {
  for (const auto& file:evidence.files)
    if (file_cut(file.path,file.cut[2])!=file.cut) return false;
  return true;
}
bool history_valid(const std::vector<Bytes>& history,
                   std::uint16_t version) {
  std::optional<Evidence> prior;
  for (const auto& payload:history) {
    const auto current=decode_evidence(payload,version);
    if (!current || (prior && !follows(*prior,*current)) ||
        !evidence_prefixes_match(*current)) return false;
    prior=current;
  }
  return true;
}
bool tail_has_marker(int fd,std::uint64_t offset,std::uint64_t size) {
  if (size<4) return false;
  Bytes block(8192+3);
  std::size_t carry{};
  for (std::uint64_t at=0;at<size;) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(8192,size-at));
    if (!read_exact(fd,offset+at,block.data()+carry,count)) return true;
    const auto available=carry+count;
    for (std::size_t i=0;i+4<=available;++i)
      if (get(block,i,4)==kMarker) return true;
    carry=std::min<std::size_t>(3,available);
    std::copy(block.begin()+static_cast<std::ptrdiff_t>(available-carry),
              block.begin()+static_cast<std::ptrdiff_t>(available),
              block.begin());
    at+=count;
  }
  return false;
}
std::optional<Bytes> snapshot(std::uint64_t consumer_id,
    std::uint64_t projection_version,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& corrections,
    const std::vector<const execution::ExecutionIngressJournal*>& opened_sources,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections,
    const execution::IngressReconciliationVerifierV1& verify_reconciliation,
    const std::function<bool(const execution::TradeReportV1&)>&
        recovery_admission) {
  if (!consumer_id || !projection_version || !manifest.matches(registry) ||
      !oms.healthy() || corrections.size()>1024 ||
      (!opened_corrections.empty() && opened_sources.empty()))
    return std::nullopt;
  const auto projected=opened_sources.empty() ? PositionDeltaProjectionV2::rebuild(
      manifest,registry,oms,corrections,verify_reconciliation,
      recovery_admission) :
      PositionDeltaProjectionV2::rebuild_opened(
          manifest,registry,oms,corrections,opened_sources,
          opened_corrections);
  if (!projected) return std::nullopt;
  const auto held_token=projected->snapshot_token();
  if (!held_token) return std::nullopt;
  const auto& token=*held_token;
  const auto lots=projected->lots_snapshot();
  if (!lots || token.sources.empty() || token.sources.size()>1024 ||
      lots->size()>65535) return std::nullopt;
  Bytes out;
  put(out,consumer_id); put(out,projection_version);
  put(out,token.manifest_generation);
  for (const auto field:{token.manifest_device,token.manifest_inode,
                         token.oms_device,token.oms_inode,token.oms_size})
    put(out,field);
  put(out,token.sources.size(),2);
  for (const auto& source:token.sources) {
    for (const auto field:{source.stream.tenant_id,source.stream.producer_id,
                           source.stream.partition_key,source.stream.epoch,
                           source.device,source.inode,source.durable_sequence,
                           source.classified_sequence,source.fact_count,
                           source.correction_id,source.correction_device,
                           source.correction_inode}) put(out,field);
    put(out,source.reconciled ? 1 : 0,1);
  }
  put(out,lots->size(),2);
  for (const auto& [position,lots_value]:*lots) {
    put(out,std::get<0>(position)); put(out,std::get<1>(position));
    put(out,std::get<2>(position));
    put(out,static_cast<std::uint64_t>(lots_value));
  }
  std::map<decltype(key(token.sources.front().stream)),
           const execution_flow::RegisteredIngressSourceV1*> sources;
  for (const auto& source:registry.sources())
    if (!sources.emplace(key(source.stream),&source).second)
      return std::nullopt;
  const auto manifest_cut=file_cut(manifest.path());
  const auto registry_cut=file_cut(registry.path());
  const auto oms_cut=file_cut(oms.path());
  if (!manifest_cut || !registry_cut || !oms_cut ||
      *manifest_cut!=manifest.fingerprint() ||
      (*manifest_cut)[0]!=token.manifest_device ||
      (*manifest_cut)[1]!=token.manifest_inode ||
      registry_cut!=token.observed_registry_cut || oms_cut!=token.observed_oms_cut ||
      !put_path_cut(out,manifest.path(),*manifest_cut) ||
      !put_path_cut(out,registry.path(),*registry_cut) ||
      !put_path_cut(out,oms.path(),*oms_cut)) return std::nullopt;
  for (const auto& source:token.sources) {
    const auto found=sources.find(key(source.stream));
    if (found==sources.end()) return std::nullopt;
    const auto cut=file_cut(found->second->path);
    if (!cut || !source.observed_wal_cut ||
        (*cut)[0]!=source.device || (*cut)[1]!=source.inode ||
        (*cut)[2]!=source.observed_wal_cut->first ||
        (*cut)[3]!=source.observed_wal_cut->second ||
        !put_path_cut(out,found->second->path,*cut)) return std::nullopt;
  }
  auto sorted=corrections;
  std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  put(out,sorted.size(),2);
  for (std::size_t i=0;i<sorted.size();++i) {
    if (i && key(sorted[i-1].stream)==key(sorted[i].stream))
      return std::nullopt;
    const auto found=std::find_if(token.sources.begin(),token.sources.end(),
        [&](const auto& source) {
          return key(source.stream)==key(sorted[i].stream);
        });
    if (found==token.sources.end() || !found->reconciled)
      return std::nullopt;
    const auto correction_cut=file_cut(sorted[i].correction_path);
    const auto checkpoint_cut=file_cut(sorted[i].checkpoint_path);
    if (!correction_cut || !checkpoint_cut ||
        found->observed_correction_cut!=correction_cut ||
        found->observed_recovery_cut!=checkpoint_cut ||
        !put_path_cut(out,sorted[i].correction_path,*correction_cut) ||
        !put_path_cut(out,sorted[i].checkpoint_path,*checkpoint_cut))
      return std::nullopt;
  }
  if (out.size()>kMaxFrame-20 || !manifest.matches(registry) ||
      oms.validated_journal_cut()!=token.observed_oms_cut)
    return std::nullopt;
  return out;
}
std::optional<Bytes> baseline_snapshot(std::uint64_t consumer_id,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active) {
  if (!consumer_id || active.size()>1024 ||
      reference.archive_path!=archive.path() ||
      reference.archive_cut!=archive.bound_cut()) return std::nullopt;
  const auto projected=PositionDeltaProjectionV2::rebuild_from_baseline(
      manifest,registry,oms,archive,reference,proof,active);
  if (!projected) return std::nullopt;
  const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
      reference.baseline_path,reference.baseline_cut,proof,archive,registry,
      manifest,execution_flow::RetiredWalAccessV1::MetadataOnly);
  const auto manifest_cut=file_cut(manifest.path());
  const auto registry_cut=file_cut(registry.path());
  const auto oms_cut=file_cut(oms.path());
  if (!format || !manifest_cut || !registry_cut || !oms_cut ||
      format->payload().position_checkpoint.path.empty() ||
      file_cut(reference.archive_path,reference.archive_cut[2])!=
          reference.archive_cut ||
      file_cut(reference.baseline_path,reference.baseline_cut[2])!=
          reference.baseline_cut ||
      file_cut(format->payload().position_checkpoint.path,
               format->payload().position_checkpoint.cut[2])!=
          format->payload().position_checkpoint.cut)
    return std::nullopt;
  const auto lots=projected->lots_snapshot();
  if (!lots || lots->size()>65535) return std::nullopt;
  Bytes out;
  put(out,consumer_id); put(out,2); put(out,manifest.generation());
  for (const auto field:{(*manifest_cut)[0],(*manifest_cut)[1],
                         (*oms_cut)[0],(*oms_cut)[1],(*oms_cut)[2]})
    put(out,field);
  std::vector<const execution::ExecutionIngressJournal*> sorted=active;
  std::sort(sorted.begin(),sorted.end(),[](const auto* a,const auto* b) {
    return key(a->stream())<key(b->stream());
  });
  put(out,sorted.size(),2);
  for (std::size_t i=0;i<sorted.size();++i) {
    const auto* source=sorted[i];
    if (!source || (i && key(sorted[i-1]->stream())==key(source->stream())))
      return std::nullopt;
    const auto identity=source->file_identity();
    if (!identity) return std::nullopt;
    const auto stream=source->stream();
    for (const auto field:{stream.tenant_id,stream.producer_id,
        stream.partition_key,stream.epoch,identity->device,identity->inode,
        source->last_durable_sequence(),source->last_classified_sequence(),
        static_cast<std::uint64_t>(source->ledger().snapshot().size()),
        std::uint64_t{0},std::uint64_t{0},std::uint64_t{0}})
      put(out,field);
    put(out,0,1);
  }
  put(out,lots->size(),2);
  for (const auto& [position,value]:*lots) {
    put(out,std::get<0>(position));put(out,std::get<1>(position));
    put(out,std::get<2>(position));
    put(out,static_cast<std::uint64_t>(value));
  }
  if (!put_path_cut(out,manifest.path(),*manifest_cut) ||
      !put_path_cut(out,registry.path(),*registry_cut) ||
      !put_path_cut(out,oms.path(),*oms_cut)) return std::nullopt;
  for (const auto* source:sorted) {
    const auto cut=file_cut(source->path());
    if (!cut || !put_path_cut(out,source->path(),*cut))
      return std::nullopt;
  }
  put(out,0,2);
  if (!put_path_cut(out,reference.archive_path,reference.archive_cut) ||
      !put_path_cut(out,reference.baseline_path,reference.baseline_cut) ||
      !put_path_cut(out,format->payload().position_checkpoint.path,
                    format->payload().position_checkpoint.cut) ||
      out.size()>kMaxFrame-20 || !manifest.matches(registry) ||
      oms.journal_position()!=
          std::optional<std::array<std::uint64_t,3>>({(*oms_cut)[0],
                                                       (*oms_cut)[1],
                                                       (*oms_cut)[2]}))
    return std::nullopt;
  return out;
}
std::optional<Bytes> cumulative_snapshot(std::uint64_t consumer_id,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& active) {
  if (!consumer_id || active.size()>1024) return std::nullopt;
  const auto projected=PositionDeltaProjectionV2::
      rebuild_from_cumulative_baseline(manifest,registry,oms,reference,active);
  const auto verified=execution_flow::CumulativeBaselineFormatV2::recover(
      reference,registry,manifest,active);
  const auto baseline=execution_flow::MaterializedBaselineFormatV1::
      inspect_frame(reference.baseline.path,reference.baseline.cut);
  const auto manifest_cut=file_cut(manifest.path());
  const auto registry_cut=file_cut(registry.path());
  const auto oms_cut=file_cut(oms.path());
  if (!projected || !verified || !baseline || !manifest_cut ||
      !registry_cut || !oms_cut ||
      baseline->payload.position_checkpoint.path.empty() ||
      file_cut(reference.archive.path,reference.archive.cut[2])!=
          reference.archive.cut ||
      file_cut(reference.baseline.path,reference.baseline.cut[2])!=
          reference.baseline.cut ||
      file_cut(reference.cumulative.path,reference.cumulative.cut[2])!=
          reference.cumulative.cut ||
      file_cut(baseline->payload.position_checkpoint.path,
               baseline->payload.position_checkpoint.cut[2])!=
          baseline->payload.position_checkpoint.cut)
    return std::nullopt;
  const auto lots=projected->lots_snapshot();
  if (!lots || lots->size()>65535) return std::nullopt;
  Bytes out;
  put(out,consumer_id); put(out,2); put(out,manifest.generation());
  for (const auto field:{(*manifest_cut)[0],(*manifest_cut)[1],
                         (*oms_cut)[0],(*oms_cut)[1],(*oms_cut)[2]})
    put(out,field);
  std::vector<const execution::ExecutionIngressJournal*> sorted=active;
  std::sort(sorted.begin(),sorted.end(),[](const auto* a,const auto* b) {
    return key(a->stream())<key(b->stream());
  });
  put(out,sorted.size(),2);
  for (std::size_t i=0;i<sorted.size();++i) {
    const auto* source=sorted[i];
    if (!source || (i && key(sorted[i-1]->stream())==key(source->stream())))
      return std::nullopt;
    const auto identity=source->file_identity();
    if (!identity) return std::nullopt;
    const auto stream=source->stream();
    for (const auto field:{stream.tenant_id,stream.producer_id,
        stream.partition_key,stream.epoch,identity->device,identity->inode,
        source->last_durable_sequence(),source->last_classified_sequence(),
        static_cast<std::uint64_t>(source->ledger().snapshot().size()),
        std::uint64_t{0},std::uint64_t{0},std::uint64_t{0}})
      put(out,field);
    put(out,0,1);
  }
  put(out,lots->size(),2);
  for (const auto& [position,value]:*lots) {
    put(out,std::get<0>(position));put(out,std::get<1>(position));
    put(out,std::get<2>(position));
    put(out,static_cast<std::uint64_t>(value));
  }
  if (!put_path_cut(out,manifest.path(),*manifest_cut) ||
      !put_path_cut(out,registry.path(),*registry_cut) ||
      !put_path_cut(out,oms.path(),*oms_cut)) return std::nullopt;
  for (const auto* source:sorted) {
    const auto cut=file_cut(source->path());
    if (!cut || !put_path_cut(out,source->path(),*cut))
      return std::nullopt;
  }
  put(out,0,2);
  if (!put_path_cut(out,reference.archive.path,reference.archive.cut) ||
      !put_path_cut(out,reference.baseline.path,reference.baseline.cut) ||
      !put_path_cut(out,reference.cumulative.path,reference.cumulative.cut) ||
      !put_path_cut(out,baseline->payload.position_checkpoint.path,
                    baseline->payload.position_checkpoint.cut) ||
      out.size()>kMaxFrame-20 || !manifest.matches(registry) ||
      oms.journal_position()!=
          std::optional<std::array<std::uint64_t,3>>({(*oms_cut)[0],
                                                       (*oms_cut)[1],
                                                       (*oms_cut)[2]}))
    return std::nullopt;
  return out;
}
Bytes frame(const Bytes& payload,std::uint16_t version=2) {
  const auto& magic=version==4 ? kCumulativeMagic :
                    version==3 ? kBaselineMagic : kMagic;
  Bytes out(magic.begin(),magic.end());
  put(out,payload.size()+20,4); put(out,version,2); put(out,0,2);
  out.insert(out.end(),payload.begin(),payload.end());
  put(out,crc(out,out.size()),4); put(out,kMarker,4);
  return out;
}
} // namespace

void DurablePositionCheckpointV2::fail(
    PositionCheckpointStatusV2 status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
DurablePositionCheckpointV2::DurablePositionCheckpointV2(
    std::filesystem::path path,std::uint64_t consumer_id,
    PositionCheckpointOpenModeV2 mode,std::function<int(int)> before_sync,
    execution::IngressReconciliationVerifierV1 verify_reconciliation,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission)
    :path_(std::move(path)),consumer_id_(consumer_id),
     before_sync_(std::move(before_sync)),
     verify_reconciliation_(std::move(verify_reconciliation)),
     recovery_admission_(std::move(recovery_admission)) {
  if (!consumer_id_ || !path_.is_absolute() ||
      path_.lexically_normal()!=path_) return;
  bool created=false;
  if (mode==PositionCheckpointOpenModeV2::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
        O_CLOEXEC,S_IRUSR|S_IWUSR);
    created=descriptor_>=0;
    if (descriptor_<0 && errno!=EEXIST) return;
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? PositionCheckpointStatusV2::Missing :
                            PositionCheckpointStatusV2::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? PositionCheckpointStatusV2::WriterBusy :
                                PositionCheckpointStatusV2::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || (created && !sync_parent(path_))) {
    fail(PositionCheckpointStatusV2::IoError); return;
  }
  recover(created);
}
DurablePositionCheckpointV2::~DurablePositionCheckpointV2() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurablePositionCheckpointV2::recover(bool created) {
  struct stat info{};
  if (!same_file(descriptor_,path_) || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0 || info.st_size>static_cast<off_t>(kMaxFrame*1024)) {
    fail(PositionCheckpointStatusV2::IoError); return;
  }
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (!created && size==0) {
    fail(PositionCheckpointStatusV2::Corrupt); return;
  }
  std::uint64_t at{};
  while (at<size) {
    if (size-at<12) {
      if (tail_has_marker(descriptor_,at,size-at)) {
        fail(PositionCheckpointStatusV2::Corrupt); return;
      }
      break;
    }
    Bytes header(12);
    if (!read_exact(descriptor_,at,header.data(),header.size()) ||
        (!std::equal(kMagic.begin(),kMagic.end(),header.begin()) &&
         !std::equal(kBaselineMagic.begin(),kBaselineMagic.end(),
                     header.begin()) &&
         !std::equal(kCumulativeMagic.begin(),kCumulativeMagic.end(),
                     header.begin()))) {
      fail(PositionCheckpointStatusV2::Corrupt); return;
    }
    const auto length=get(header,4,4);
    const auto version=static_cast<std::uint16_t>(get(header,8,2));
    const auto expected_magic=version==4 ? kCumulativeMagic :
                              version==3 ? kBaselineMagic : kMagic;
    if (length<36 || length>kMaxFrame ||
        (version!=2 && version!=3 && version!=4) ||
        !std::equal(expected_magic.begin(),expected_magic.end(),
                    header.begin()) ||
        (current_payload_ && version!=current_version_) ||
        get(header,10,2)!=0) {
      fail(PositionCheckpointStatusV2::Corrupt); return;
    }
    if (length>size-at) {
      if (tail_has_marker(descriptor_,at,size-at)) {
        fail(PositionCheckpointStatusV2::Corrupt); return;
      }
      break;
    }
    Bytes bytes(length);
    if (!read_exact(descriptor_,at,bytes.data(),bytes.size()) ||
        get(bytes,length-4,4)!=kMarker ||
        get(bytes,length-8,4)!=crc(bytes,length-8)) {
      fail(PositionCheckpointStatusV2::Corrupt); return;
    }
    Bytes payload(bytes.begin()+12,bytes.end()-8);
    if (payload.size()<16 || get(payload,0,8)!=consumer_id_ ||
        !get(payload,8,8) ||
        (current_payload_ && get(*current_payload_,8,8)!=get(payload,8,8)) ||
        !decode_evidence(payload,version)) {
      fail(PositionCheckpointStatusV2::Corrupt); return;
    }
    if (current_payload_) {
      const auto prior=decode_evidence(*current_payload_,version);
      const auto next=decode_evidence(payload,version);
      if (!prior || !next || !follows(*prior,*next)) {
        fail(PositionCheckpointStatusV2::Corrupt); return;
      }
    }
    history_.push_back(payload);
    current_payload_=std::move(payload);
    current_version_=version;
    at+=length;
  }
  if (at<size) {
    if (!current_payload_ ||
        ::ftruncate(descriptor_,static_cast<off_t>(at))!=0 ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
      fail(PositionCheckpointStatusV2::Corrupt); return;
    }
  }
  if (::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV2::IoError); return;
  }
  current_file_cut_=file_cut(path_);
  if (!current_file_cut_) {
    fail(PositionCheckpointStatusV2::IoError); return;
  }
  healthy_=true; status_=PositionCheckpointStatusV2::Ready;
}
bool DurablePositionCheckpointV2::capture(
    std::uint64_t projection_version,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& corrections,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || !projection_version ||
      (current_payload_ && current_version_!=2) ||
      !same_file(descriptor_,path_) ||
      !current_file_cut_ || file_cut(path_)!=current_file_cut_ ||
      (current_payload_ &&
       get(*current_payload_,8,8)!=projection_version) ||
      !history_valid(history_,2)) return false;
  const auto before=snapshot(consumer_id_,projection_version,manifest,
                             registry,oms,corrections,sources,
                             opened_corrections,verify_reconciliation_,
                             recovery_admission_);
  if (!before) return false;
  const auto next_evidence=decode_evidence(*before);
  const auto previous_evidence=current_payload_ ?
      decode_evidence(*current_payload_) : std::optional<Evidence>{};
  if (!next_evidence ||
      (current_payload_ &&
       (!previous_evidence || !follows(*previous_evidence,*next_evidence))))
    return false;
  if (current_payload_==before) {
    const auto after=snapshot(consumer_id_,projection_version,manifest,
                              registry,oms,corrections,sources,
                              opened_corrections,verify_reconciliation_,
                              recovery_admission_);
    return after && *after==*before && file_cut(path_)==current_file_cut_ &&
        history_valid(history_,2);
  }
  const auto bytes=frame(*before);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  const auto offset=(*current_file_cut_)[2];
  const auto expected_crc=~crc_update(
      ~static_cast<std::uint32_t>((*current_file_cut_)[3]),
      bytes.data(),bytes.size());
  if (bytes.size()>kMaxFrame ||
      ::lseek(descriptor_,0,SEEK_END)!=static_cast<off_t>(offset) ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  Bytes written(bytes.size());
  if (!read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto after=snapshot(consumer_id_,projection_version,manifest,
                            registry,oms,corrections,sources,
                            opened_corrections,verify_reconciliation_,
                            recovery_admission_);
  if (!after || *after!=*before || !history_valid(history_,2) ||
      !evidence_prefixes_match(*next_evidence)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto next_cut=file_cut(path_);
  if (!next_cut || (*next_cut)[0]!=(*current_file_cut_)[0] ||
      (*next_cut)[1]!=(*current_file_cut_)[1] ||
      (*next_cut)[2]!=offset+bytes.size() ||
      (*next_cut)[3]!=expected_crc ||
      !read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  current_payload_=*before;
  current_version_=2;
  history_.push_back(*before);
  current_file_cut_=*next_cut;
  if (!history_valid(history_,2) || file_cut(path_)!=current_file_cut_) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  return true;
}
bool DurablePositionCheckpointV2::verify(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& corrections,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections) const {
  if (!healthy_ || !current_payload_ || current_version_!=2 ||
      !current_file_cut_ ||
      !same_file(descriptor_,path_) || file_cut(path_)!=current_file_cut_ ||
      !history_valid(history_,2))
    return false;
  const auto current=snapshot(consumer_id_,get(*current_payload_,8,8),
                              manifest,registry,oms,corrections,sources,
                              opened_corrections,verify_reconciliation_,
                              recovery_admission_);
  return current && *current==*current_payload_ &&
      file_cut(path_)==current_file_cut_ && history_valid(history_,2);
}
std::optional<std::int64_t> PositionCheckpointSnapshotV2::position_lots(
    std::uint64_t tenant,std::uint64_t account,std::uint64_t instrument) const {
  const auto key=std::tuple{tenant,account,instrument};
  const auto found=std::lower_bound(lots.begin(),lots.end(),key,
      [](const auto& row,const auto& scope) { return row.first<scope; });
  return found!=lots.end() && found->first==key ?
      std::optional{found->second} : std::nullopt;
}

std::optional<PositionCheckpointSnapshotV2>
DurablePositionCheckpointV2::read_verified_snapshot(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& corrections,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections) const {
  if (owner_pid_!=::getpid() || runtime::HotPathIoScopeV1::active())
    return std::nullopt;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!verify(manifest,registry,oms,corrections,sources,opened_corrections))
    return std::nullopt;
  const auto& payload=*current_payload_;
  const auto evidence=decode_evidence(payload);
  if (!evidence) return std::nullopt;
  PositionCheckpointSnapshotV2 result;
  result.checkpoint={path_,*current_file_cut_};
  result.manifest=evidence->files[0];
  result.registry=evidence->files[1];
  result.oms=evidence->files[2];
  result.token={evidence->generation,result.manifest.cut[0],result.manifest.cut[1],
                result.oms.cut[0],result.oms.cut[1],result.oms.cut[2],{}};
  result.token.observed_oms_cut=result.oms.cut;
  result.token.observed_registry_cut=result.registry.cut;
  auto correction_index=3+evidence->sources.size();
  for (std::size_t i=0;i<evidence->sources.size();++i) {
    const auto& source=evidence->sources[i];
    const auto [tenant,producer,partition,epoch]=source.stream;
    PositionSnapshotSourceV2 token_source{{tenant,producer,partition,epoch},
        source.device,source.inode,source.durable,source.classified,
        source.fact_count,source.correction_id,source.correction_device,
        source.correction_inode,source.reconciled};
    PositionCheckpointSourceEvidenceV2 source_evidence{evidence->files[3+i],{},{}};
    const auto& wal=source_evidence.ingress.cut;
    token_source.observed_wal_cut=std::pair{wal[2],static_cast<std::uint32_t>(wal[3])};
    if (source.reconciled) {
      if (evidence->files.size()-correction_index<2) return std::nullopt;
      source_evidence.correction=evidence->files[correction_index++];
      source_evidence.recovery=evidence->files[correction_index++];
      token_source.observed_correction_cut=source_evidence.correction->cut;
      token_source.observed_recovery_cut=source_evidence.recovery->cut;
    }
    result.token.sources.push_back(std::move(token_source));
    result.sources.push_back(std::move(source_evidence));
  }
  if (correction_index!=evidence->files.size()) return std::nullopt;
  result.lots.reserve(evidence->lot_count);
  for (std::size_t i=0;i<evidence->lot_count;++i) {
    const auto at=evidence->lots_offset+i*32;
    const auto key=std::tuple{get(payload,at,8),get(payload,at+8,8),get(payload,at+16,8)};
    result.lots.emplace_back(key,std::bit_cast<std::int64_t>(get(payload,at+24,8)));
  }
  // Keep the new publication bound to the exact bytes just verified, even
  // if an external writer can change a path outside the publication fence.
  for (const auto& file:evidence->files)
    if (file_cut(file.path)!=file.cut) return std::nullopt;
  if (file_cut(path_)!=current_file_cut_) return std::nullopt;
  return result;
}

bool DurablePositionCheckpointV2::capture_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || (current_payload_ && current_version_!=3) ||
      !same_file(descriptor_,path_) || !current_file_cut_ ||
      file_cut(path_)!=current_file_cut_ || !history_valid(history_,3))
    return false;
  const auto before=baseline_snapshot(consumer_id_,manifest,registry,oms,
                                       archive,reference,proof,active);
  if (!before) return false;
  const auto next=decode_evidence(*before,3);
  const auto prior=current_payload_ ? decode_evidence(*current_payload_,3) :
                                      std::optional<Evidence>{};
  if (!next || (prior && !follows(*prior,*next))) return false;
  if (current_payload_==before) {
    const auto after=baseline_snapshot(consumer_id_,manifest,registry,oms,
                                       archive,reference,proof,active);
    return after && *after==*before && history_valid(history_,3) &&
        file_cut(path_)==current_file_cut_;
  }
  const auto bytes=frame(*before,3);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  const auto offset=(*current_file_cut_)[2];
  const auto expected_crc=~crc_update(
      ~static_cast<std::uint32_t>((*current_file_cut_)[3]),
      bytes.data(),bytes.size());
  if (bytes.size()>kMaxFrame ||
      ::lseek(descriptor_,0,SEEK_END)!=static_cast<off_t>(offset) ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  Bytes written(bytes.size());
  if (!read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto after=baseline_snapshot(consumer_id_,manifest,registry,oms,
                                      archive,reference,proof,active);
  if (!after || *after!=*before || !history_valid(history_,3) ||
      !evidence_prefixes_match(*next)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto next_cut=file_cut(path_);
  if (!next_cut || (*next_cut)[0]!=(*current_file_cut_)[0] ||
      (*next_cut)[1]!=(*current_file_cut_)[1] ||
      (*next_cut)[2]!=offset+bytes.size() ||
      (*next_cut)[3]!=expected_crc ||
      !read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  current_payload_=*before;
  current_version_=3;
  history_.push_back(*before);
  current_file_cut_=*next_cut;
  if (!history_valid(history_,3) || file_cut(path_)!=current_file_cut_) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  return true;
}
bool DurablePositionCheckpointV2::verify_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active) const {
  if (!healthy_ || !current_payload_ || current_version_!=3 ||
      !current_file_cut_ || !same_file(descriptor_,path_) ||
      file_cut(path_)!=current_file_cut_ || !history_valid(history_,3))
    return false;
  const auto current=baseline_snapshot(consumer_id_,manifest,registry,oms,
                                       archive,reference,proof,active);
  return current && *current==*current_payload_ &&
      file_cut(path_)==current_file_cut_ && history_valid(history_,3);
}

bool DurablePositionCheckpointV2::capture_cumulative_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& active) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || (current_payload_ && current_version_!=4) ||
      !same_file(descriptor_,path_) || !current_file_cut_ ||
      file_cut(path_)!=current_file_cut_ || !history_valid(history_,4))
    return false;
  const auto before=cumulative_snapshot(consumer_id_,manifest,registry,oms,
                                        reference,active);
  if (!before) return false;
  const auto next=decode_evidence(*before,4);
  const auto prior=current_payload_ ? decode_evidence(*current_payload_,4) :
                                      std::optional<Evidence>{};
  if (!next || (prior && !follows(*prior,*next))) return false;
  if (current_payload_==before) {
    const auto after=cumulative_snapshot(consumer_id_,manifest,registry,oms,
                                         reference,active);
    return after && *after==*before && history_valid(history_,4) &&
        file_cut(path_)==current_file_cut_;
  }
  const auto bytes=frame(*before,4);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  const auto offset=(*current_file_cut_)[2];
  const auto expected_crc=~crc_update(
      ~static_cast<std::uint32_t>((*current_file_cut_)[3]),
      bytes.data(),bytes.size());
  if (bytes.size()>kMaxFrame ||
      ::lseek(descriptor_,0,SEEK_END)!=static_cast<off_t>(offset) ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  Bytes written(bytes.size());
  if (!read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto after=cumulative_snapshot(consumer_id_,manifest,registry,oms,
                                       reference,active);
  if (!after || *after!=*before || !history_valid(history_,4) ||
      !evidence_prefixes_match(*next)) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  const auto next_cut=file_cut(path_);
  if (!next_cut || (*next_cut)[0]!=(*current_file_cut_)[0] ||
      (*next_cut)[1]!=(*current_file_cut_)[1] ||
      (*next_cut)[2]!=offset+bytes.size() ||
      (*next_cut)[3]!=expected_crc ||
      !read_exact(descriptor_,offset,written.data(),written.size()) ||
      written!=bytes) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  current_payload_=*before;
  current_version_=4;
  history_.push_back(*before);
  current_file_cut_=*next_cut;
  if (!history_valid(history_,4) || file_cut(path_)!=current_file_cut_) {
    fail(PositionCheckpointStatusV2::IoError); return false;
  }
  return true;
}

bool DurablePositionCheckpointV2::verify_cumulative_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& active) const {
  if (!healthy_ || !current_payload_ || current_version_!=4 ||
      !current_file_cut_ || !same_file(descriptor_,path_) ||
      file_cut(path_)!=current_file_cut_ || !history_valid(history_,4))
    return false;
  const auto current=cumulative_snapshot(consumer_id_,manifest,registry,oms,
                                          reference,active);
  return current && *current==*current_payload_ &&
      file_cut(path_)==current_file_cut_ && history_valid(history_,4);
}

std::optional<std::array<std::uint64_t,4>>
DurablePositionCheckpointV2::validated_checkpoint_file_cut() const {
  if (!healthy_ || !current_payload_ || !current_file_cut_ ||
      !same_file(descriptor_,path_) || file_cut(path_)!=current_file_cut_ ||
      !history_valid(history_,current_version_)) return std::nullopt;
  return current_file_cut_;
}

} // namespace gtrader::positions
