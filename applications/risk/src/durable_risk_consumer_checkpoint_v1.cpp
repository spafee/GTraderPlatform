#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::risk {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::array<std::uint8_t,4> kMagic{'G','R','C','P'};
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
      crc=(crc>>1)^(0xedb88320U & (0U-(crc&1U)));
  }
  return crc;
}
std::uint32_t crc(const Bytes& bytes,std::size_t count) {
  return ~crc_update(0xffffffffU,bytes.data(),count);
}
bool read_all(int fd,std::uint64_t offset,std::uint8_t* out,std::size_t size) {
  std::size_t done=0;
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
  std::size_t done=0;
  while (done<bytes.size()) {
    const auto n=::write(fd,bytes.data()+done,bytes.size()-done);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    done+=static_cast<std::size_t>(n);
  }
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat open{},named{};
  return ::fstat(fd,&open)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(named.st_mode) && open.st_dev==named.st_dev &&
      open.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const int dir=::open(path.parent_path().c_str(),
      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (dir<0) return false;
  const bool ok=::fsync(dir)==0;
  ::close(dir);
  return ok;
}
using Cut=std::array<std::uint64_t,4>;
std::optional<Cut> file_cut(const std::filesystem::path& path,
                            std::optional<std::array<std::uint64_t,3>> expected={}) {
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return std::nullopt;
  struct stat before{};
  if (::fstat(fd,&before)!=0 || !S_ISREG(before.st_mode) ||
      before.st_size<0 || !same_file(fd,path)) {
    ::close(fd); return std::nullopt;
  }
  const Cut cut{static_cast<std::uint64_t>(before.st_dev),
                static_cast<std::uint64_t>(before.st_ino),
                static_cast<std::uint64_t>(before.st_size),0};
  if (expected && ((*expected)[0]!=cut[0] || (*expected)[1]!=cut[1] ||
                   (*expected)[2]!=cut[2])) {
    ::close(fd); return std::nullopt;
  }
  std::array<std::uint8_t,8192> block{};
  std::uint32_t running=0xffffffffU;
  for (std::uint64_t at=0;at<cut[2];) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),cut[2]-at));
    if (!read_all(fd,at,block.data(),count)) {
      ::close(fd); return std::nullopt;
    }
    running=crc_update(running,block.data(),count);
    at+=count;
  }
  struct stat after{};
  const bool stable=::fstat(fd,&after)==0 &&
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
  auto result=cut;
  result[3]=~running;
  return result;
}
void put_cut(Bytes& out,const Cut& cut) {
  for (const auto value:cut) put(out,value);
}
bool put_path(Bytes& out,const std::filesystem::path& path) {
  const auto value=path.string();
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      value.size()>4096) return false;
  put(out,value.size(),2);
  out.insert(out.end(),value.begin(),value.end());
  return true;
}
std::optional<Bytes> snapshot(std::uint64_t consumer_id,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) {
  if (!consumer_id || !manifest.healthy() || !manifest.matches(registry) ||
      !risk.matches_source_generation(manifest,registry) ||
      !risk.healthy() || !oms.healthy() ||
      sources.size()!=registry.sources().size() ||
      sources.size()!=manifest.required().size() || sources.size()>256 ||
      corrections.size()>4096 || !risk.oms_consistent(oms)) return std::nullopt;
  const auto fills=risk.discover_unreconciled(oms,sources);
  const auto cancels=risk.discover_unreconciled_cancels(oms,sources);
  const auto applied=risk.applied_corrections_snapshot();
  if (!fills || !fills->empty() || !cancels || !cancels->empty() ||
      !applied || applied->size()!=corrections.size()) return std::nullopt;
  const auto risk_position=risk.journal_position();
  const auto oms_position=oms.journal_position();
  if (!risk_position || !oms_position) return std::nullopt;
  const auto manifest_id=manifest.file_identity();
  const auto manifest_cut=file_cut(manifest.path());
  const auto registry_cut=file_cut(registry.path());
  const auto risk_cut=file_cut(risk.path(),risk_position);
  const auto oms_cut=file_cut(oms.path(),oms_position);
  if (!manifest_cut || !registry_cut ||
      (*manifest_cut)[0]!=manifest_id.first ||
      (*manifest_cut)[1]!=manifest_id.second || !risk_cut || !oms_cut)
    return std::nullopt;
  Bytes out;
  put(out,consumer_id); put(out,1); put(out,manifest.generation());
  if (!put_path(out,manifest.path())) return std::nullopt;
  put_cut(out,*manifest_cut);
  if (!put_path(out,registry.path())) return std::nullopt;
  put_cut(out,*registry_cut);
  if (!put_path(out,risk.path())) return std::nullopt;
  put_cut(out,*risk_cut);
  if (!put_path(out,oms.path())) return std::nullopt;
  put_cut(out,*oms_cut);
  put(out,sources.size(),2);
  for (std::size_t i=0;i<sources.size();++i) {
    const auto* source=sources[i];
    const auto& registered=registry.sources()[i];
    if (!source || !source->healthy() ||
        source->stream().tenant_id!=registered.stream.tenant_id ||
        source->stream().producer_id!=registered.stream.producer_id ||
        source->stream().partition_key!=registered.stream.partition_key ||
        source->stream().epoch!=registered.stream.epoch ||
        source->path()!=registered.path)
      return std::nullopt;
    const auto id=source->file_identity();
    const auto cut=file_cut(source->path());
    if (!id || !cut || id->device!=registered.device ||
        id->inode!=registered.inode || (*cut)[0]!=id->device ||
        (*cut)[1]!=id->inode || !put_path(out,source->path()))
      return std::nullopt;
    put(out,registered.stream.tenant_id);
    put(out,registered.stream.producer_id);
    put(out,registered.stream.partition_key);
    put(out,registered.stream.epoch);
    put_cut(out,*cut);
    put(out,source->last_durable_sequence());
    put(out,source->last_classified_sequence());
  }
  put(out,corrections.size(),2);
  std::set<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,
                      std::uint64_t>> covered;
  std::set<const execution::DurableCorrectionJournalV2*> seen_journals;
  for (const auto& [journal,recovery]:corrections) {
    if (!journal || !recovery || !journal->healthy() ||
        !recovery->healthy() || !recovery->checkpointed()) return std::nullopt;
    const auto correction_position=journal->journal_position();
    const auto recovery_position=recovery->journal_position();
    if (!correction_position || !recovery_position) return std::nullopt;
    const auto correction_cut=file_cut(journal->path(),correction_position);
    const auto recovery_cut=file_cut(recovery->path(),recovery_position);
    if (!correction_cut || !recovery_cut ||
        !put_path(out,journal->path())) return std::nullopt;
    put_cut(out,*correction_cut);
    if (!put_path(out,recovery->path())) return std::nullopt;
    put_cut(out,*recovery_cut);
    const auto& binding=recovery->binding();
    const auto found=std::find_if(applied->begin(),applied->end(),
        [&](const auto& item) {
          return item.target.tie()==binding.target.tie() &&
              item.original_source.tie()==binding.original_source.tie() &&
              item.correction_source.tie()==binding.correction_source.tie() &&
              item.correction_id==binding.correction_id &&
              item.correction_path==journal->path() &&
              item.recovery_path==recovery->path() &&
              item.correction_journal[0]==(*correction_cut)[0] &&
              item.correction_journal[1]==(*correction_cut)[1] &&
              item.correction_journal[2]<=(*correction_cut)[2] &&
              item.recovery_journal[0]==(*recovery_cut)[0] &&
              item.recovery_journal[1]==(*recovery_cut)[1] &&
              item.recovery_journal[2]<=(*recovery_cut)[2];
        });
    if (found==applied->end() ||
        std::count_if(journal->records().begin(),journal->records().end(),
          [&](const auto& event) {
            return event.source_key.tie()==binding.correction_source.tie() &&
                event.correction_id==binding.correction_id &&
                event.revision==found->applied_revision &&
                event.predecessor_revision==found->predecessor_revision;
          })!=1 ||
        !covered.emplace(found->target.tenant_id,found->target.venue_id,
            found->target.venue_session_id,found->correction_id).second)
      return std::nullopt;
    if (seen_journals.insert(journal).second) {
      for (const auto& event:journal->records()) {
        const auto bound=std::find_if(applied->begin(),applied->end(),
            [&](const auto& item) {
              return item.correction_path==journal->path() &&
                  item.target.tie()==event.target.tie() &&
                  item.correction_source.tie()==event.source_key.tie() &&
                  item.original_source.tie()==event.target_source_key.tie() &&
                  item.correction_id==event.correction_id &&
                  item.predecessor_revision==event.predecessor_revision &&
                  item.applied_revision==event.revision;
            });
        if (bound==applied->end()) return std::nullopt;
      }
    }
    put(out,found->target.tenant_id); put(out,found->target.venue_id);
    put(out,found->target.venue_session_id);
    put(out,found->target.execution_id);
    put(out,found->correction_id);
    put(out,found->predecessor_revision);
    put(out,found->applied_revision);
    if (out.size()>kMaxFrame-20) return std::nullopt;
  }
  if (covered.size()!=applied->size()) return std::nullopt;
  return out;
}
std::optional<Bytes> baseline_snapshot(std::uint64_t consumer_id,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections,
    const execution_flow::HistoricalBaselineReferenceV2* cumulative=nullptr) {
  const auto prior=cumulative ? risk.baseline_prior_checkpoint(*cumulative) :
                               risk.baseline_prior_checkpoint(reference);
  if (cumulative &&
      (cumulative->archive.path!=reference.archive_path ||
       cumulative->archive.cut!=reference.archive_cut ||
       cumulative->baseline.path!=reference.baseline_path ||
       cumulative->baseline.cut!=reference.baseline_cut ||
       cumulative->archive_version!=reference.archive_version ||
       cumulative->baseline_version!=reference.baseline_version))
    return std::nullopt;
  if (!consumer_id || !prior || !manifest.matches(registry) ||
      !risk.matches_source_generation(manifest,registry) ||
      !(cumulative ? risk.baseline_active_sources_match(*cumulative,sources) :
                      risk.baseline_active_sources_match(reference,sources)) ||
      !risk.oms_consistent(oms) || sources.size()>256 ||
      corrections.size()>4096) return std::nullopt;
  const auto applied=risk.applied_corrections_snapshot();
  const auto risk_position=risk.journal_position();
  const auto oms_position=oms.journal_position();
  if (!applied || applied->size()!=corrections.size() ||
      !risk_position || !oms_position) return std::nullopt;
  const auto manifest_cut=file_cut(manifest.path());
  const auto registry_cut=file_cut(registry.path());
  const auto prior_cut=file_cut(prior->path);
  const auto archive_cut=file_cut(reference.archive_path);
  const auto baseline_cut=file_cut(reference.baseline_path);
  const auto cumulative_cut=cumulative ? file_cut(cumulative->cumulative.path) :
                                      std::optional<Cut>{};
  const auto risk_cut=file_cut(risk.path(),risk_position);
  const auto oms_cut=file_cut(oms.path(),oms_position);
  if (!manifest_cut || !registry_cut || !prior_cut || !archive_cut ||
      !baseline_cut || !risk_cut || !oms_cut ||
      *prior_cut!=prior->cut || *archive_cut!=reference.archive_cut ||
      *baseline_cut!=reference.baseline_cut ||
      (cumulative && (!cumulative_cut ||
                      *cumulative_cut!=cumulative->cumulative.cut)))
    return std::nullopt;
  Bytes out;
  put(out,consumer_id); put(out,cumulative ? 3 : 2);
  put(out,manifest.generation());
  if (!put_path(out,manifest.path())) return std::nullopt;
  put_cut(out,*manifest_cut);
  if (!put_path(out,registry.path())) return std::nullopt;
  put_cut(out,*registry_cut);
  if (!put_path(out,prior->path)) return std::nullopt;
  put_cut(out,*prior_cut);
  if (!put_path(out,reference.archive_path)) return std::nullopt;
  put_cut(out,*archive_cut);
  if (!put_path(out,reference.baseline_path)) return std::nullopt;
  put_cut(out,*baseline_cut);
  if (cumulative) {
    if (!put_path(out,cumulative->cumulative.path)) return std::nullopt;
    put_cut(out,*cumulative_cut);
  }
  if (!put_path(out,risk.path())) return std::nullopt;
  put_cut(out,*risk_cut);
  if (!put_path(out,oms.path())) return std::nullopt;
  put_cut(out,*oms_cut);
  put(out,sources.size(),2);
  for (const auto* source:sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
      return std::nullopt;
    const auto identity=source->file_identity();
    const auto cut=file_cut(source->path());
    if (!identity || !cut || (*cut)[0]!=identity->device ||
        (*cut)[1]!=identity->inode || !put_path(out,source->path()))
      return std::nullopt;
    const auto stream=source->stream();
    put(out,stream.tenant_id); put(out,stream.producer_id);
    put(out,stream.partition_key); put(out,stream.epoch);
    put_cut(out,*cut);
    put(out,source->last_durable_sequence());
    put(out,source->last_classified_sequence());
  }
  put(out,corrections.size(),2);
  std::set<std::filesystem::path> seen_journals;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> covered;
  for (const auto& [journal,recovery]:corrections) {
    if (!journal || !recovery || !journal->healthy() ||
        !recovery->healthy() || !recovery->checkpointed())
      return std::nullopt;
    const auto& binding=recovery->binding();
    const auto journal_position=journal->journal_position();
    const auto recovery_position=recovery->journal_position();
    if (!journal_position || !recovery_position) return std::nullopt;
    const auto journal_cut=file_cut(journal->path(),journal_position);
    const auto recovery_cut=file_cut(recovery->path(),recovery_position);
    const auto bound=std::find_if(applied->begin(),applied->end(),
        [&](const auto& item) {
          return item.correction_path==journal->path() &&
                 item.recovery_path==recovery->path() &&
                 item.target.tie()==binding.target.tie() &&
                 item.original_source.tie()==binding.original_source.tie() &&
                 item.correction_source.tie()==binding.correction_source.tie() &&
                 item.correction_id==binding.correction_id &&
                 journal_cut && recovery_cut &&
                 item.correction_journal[0]==(*journal_cut)[0] &&
                 item.correction_journal[1]==(*journal_cut)[1] &&
                 item.correction_journal[2]<=(*journal_cut)[2] &&
                 item.recovery_journal[0]==(*recovery_cut)[0] &&
                 item.recovery_journal[1]==(*recovery_cut)[1] &&
                 item.recovery_journal[2]<=(*recovery_cut)[2];
        });
    if (bound==applied->end() || !journal_cut || !recovery_cut ||
        std::count_if(journal->records().begin(),journal->records().end(),
          [&](const auto& event) {
            return event.source_key.tie()==binding.correction_source.tie() &&
                event.correction_id==binding.correction_id &&
                event.revision==bound->applied_revision &&
                event.predecessor_revision==bound->predecessor_revision;
          })!=1 ||
        !covered.emplace(bound->target.tenant_id,bound->target.venue_id,
            bound->target.venue_session_id,bound->correction_id).second ||
        !put_path(out,journal->path())) return std::nullopt;
    if (seen_journals.insert(journal->path()).second) {
      for (const auto& event:journal->records()) {
        const auto found=std::find_if(applied->begin(),applied->end(),
            [&](const auto& item) {
              return item.correction_path==journal->path() &&
                  item.target.tie()==event.target.tie() &&
                  item.correction_source.tie()==event.source_key.tie() &&
                  item.original_source.tie()==event.target_source_key.tie() &&
                  item.correction_id==event.correction_id &&
                  item.predecessor_revision==event.predecessor_revision &&
                  item.applied_revision==event.revision;
            });
        if (found==applied->end()) return std::nullopt;
      }
    }
    put_cut(out,*journal_cut);
    if (!put_path(out,recovery->path())) return std::nullopt;
    put_cut(out,*recovery_cut);
    put(out,bound->correction_id);
    if (out.size()>kMaxFrame-20) return std::nullopt;
  }
  if (covered.size()!=applied->size()) return std::nullopt;
  return out;
}
Bytes frame(const Bytes& payload,std::uint16_t version=1) {
  Bytes out(kMagic.begin(),kMagic.end());
  put(out,payload.size()+20,4);
  put(out,version,2); put(out,0,2);
  out.insert(out.end(),payload.begin(),payload.end());
  put(out,crc(out,out.size()),4);
  put(out,kMarker,4);
  return out;
}
} // namespace

void DurableRiskConsumerCheckpointV1::fail(
    RiskConsumerCheckpointStatusV1 status) noexcept {
  healthy_=false; status_=status;
}
DurableRiskConsumerCheckpointV1::DurableRiskConsumerCheckpointV1(
    std::filesystem::path path,std::uint64_t consumer_id,
    RiskConsumerCheckpointOpenModeV1 mode,
    std::function<int(int)> before_sync)
    : path_(std::move(path)),consumer_id_(consumer_id),
      before_sync_(std::move(before_sync)) {
  if (!consumer_id_ || !path_.is_absolute() ||
      path_.lexically_normal()!=path_) return;
  bool created=false;
  if (mode==RiskConsumerCheckpointOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
        O_CLOEXEC,S_IRUSR|S_IWUSR);
    created=descriptor_>=0;
    if (descriptor_<0 && errno!=EEXIST) return;
  }
  if (descriptor_<0) descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT?RiskConsumerCheckpointStatusV1::Missing:
                           RiskConsumerCheckpointStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=RiskConsumerCheckpointStatusV1::WriterBusy; return;
  }
  if (created && !sync_parent(path_)) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return;
  }
  recover(created);
}
DurableRiskConsumerCheckpointV1::~DurableRiskConsumerCheckpointV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableRiskConsumerCheckpointV1::recover(bool created) {
  struct stat info{};
  if (!same_file(descriptor_,path_) || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return;
  }
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (!created && size==0) {
    fail(RiskConsumerCheckpointStatusV1::Corrupt); return;
  }
  std::uint64_t at=0;
  while (at<size) {
    std::array<std::uint8_t,8> header{};
    if (size-at<16 || !read_all(descriptor_,at,header.data(),header.size()) ||
        !std::equal(kMagic.begin(),kMagic.end(),header.begin())) {
      fail(RiskConsumerCheckpointStatusV1::Corrupt); return;
    }
    const Bytes head(header.begin(),header.end());
    const auto length=get(head,4,4);
    if (length<16 || length>kMaxFrame || length>size-at) {
      fail(RiskConsumerCheckpointStatusV1::Corrupt); return;
    }
    Bytes bytes(length);
    if (!read_all(descriptor_,at,bytes.data(),bytes.size()) ||
        (get(bytes,8,2)!=1 && get(bytes,8,2)!=2 &&
         get(bytes,8,2)!=3) ||
        (current_payload_ && get(bytes,8,2)!=current_version_) ||
        get(bytes,10,2)!=0 ||
        get(bytes,length-4,4)!=kMarker ||
        get(bytes,length-8,4)!=crc(bytes,length-8)) {
      fail(RiskConsumerCheckpointStatusV1::Corrupt); return;
    }
    Bytes payload(bytes.begin()+12,bytes.end()-8);
    if (payload.size()<16 || get(payload,0,8)!=consumer_id_ ||
        get(payload,8,8)!=get(bytes,8,2)) {
      fail(RiskConsumerCheckpointStatusV1::Corrupt); return;
    }
    current_payload_=std::move(payload);
    current_version_=static_cast<std::uint16_t>(get(bytes,8,2));
    at+=length;
  }
  // A prior writer may have observed an uncertain fsync. Reconfirm every
  // recovered byte before exposing a recovered cut to verify().
  if (::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return;
  }
  current_file_cut_=file_cut(path_);
  if (!current_file_cut_) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return;
  }
  healthy_=true; status_=RiskConsumerCheckpointStatusV1::Ready;
}
bool DurableRiskConsumerCheckpointV1::capture(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || (current_payload_ && current_version_!=1) ||
      !same_file(descriptor_,path_) ||
      !current_file_cut_ || file_cut(path_)!=current_file_cut_) return false;
  const auto before=snapshot(consumer_id_,manifest,registry,risk,oms,
                             sources,corrections);
  if (!before) return false;
  if (current_payload_==before) {
    const auto after=snapshot(consumer_id_,manifest,registry,risk,oms,
                              sources,corrections);
    return after && *after==*before &&
        file_cut(path_)==current_file_cut_;
  }
  const auto bytes=frame(*before);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  if (bytes.size()>kMaxFrame || ::lseek(descriptor_,0,SEEK_END)<0 ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 ||
      !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 ||
      !same_file(descriptor_,path_)) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return false;
  }
  const auto after=snapshot(consumer_id_,manifest,registry,risk,oms,
                            sources,corrections);
  if (!after || *after!=*before) return false;
  current_payload_=*before;
  current_version_=1;
  current_file_cut_=file_cut(path_);
  if (!current_file_cut_) {
    fail(RiskConsumerCheckpointStatusV1::IoError); return false;
  }
  return true;
}
bool DurableRiskConsumerCheckpointV1::verify(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) const {
  if (!healthy_ || !current_payload_ || current_version_!=1 ||
      !same_file(descriptor_,path_) ||
      !current_file_cut_ || file_cut(path_)!=current_file_cut_)
    return false;
  const auto current=snapshot(consumer_id_,manifest,registry,risk,oms,
                              sources,corrections);
  return current && *current==*current_payload_;
}
bool DurableRiskConsumerCheckpointV1::capture_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || (current_payload_ && current_version_!=2) ||
      !same_file(descriptor_,path_) ||
      !current_file_cut_ || file_cut(path_)!=current_file_cut_) return false;
  const auto before=baseline_snapshot(consumer_id_,manifest,registry,risk,oms,
                                      reference,sources,corrections);
  if (!before) return false;
  if (current_payload_==before) {
    const auto after=baseline_snapshot(consumer_id_,manifest,registry,risk,
        oms,reference,sources,corrections);
    return after && *after==*before && file_cut(path_)==current_file_cut_;
  }
  const auto bytes=frame(*before,2);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  if (bytes.size()>kMaxFrame || ::lseek(descriptor_,0,SEEK_END)<0 ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(RiskConsumerCheckpointStatusV1::IoError);return false;
  }
  const auto after=baseline_snapshot(consumer_id_,manifest,registry,risk,oms,
                                     reference,sources,corrections);
  if (!after || *after!=*before) return false;
  current_payload_=*before;
  current_version_=2;
  current_file_cut_=file_cut(path_);
  if (!current_file_cut_) {
    fail(RiskConsumerCheckpointStatusV1::IoError);return false;
  }
  return true;
}
bool DurableRiskConsumerCheckpointV1::verify_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) const {
  if (!healthy_ || !current_payload_ || current_version_!=2 ||
      !same_file(descriptor_,path_) ||
      !current_file_cut_ || file_cut(path_)!=current_file_cut_)
    return false;
  const auto current=baseline_snapshot(consumer_id_,manifest,registry,risk,
      oms,reference,sources,corrections);
  return current && *current==*current_payload_;
}

bool DurableRiskConsumerCheckpointV1::capture_cumulative_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!healthy_ || (current_payload_ && current_version_!=3) ||
      !same_file(descriptor_,path_) || !current_file_cut_ ||
      file_cut(path_)!=current_file_cut_) return false;
  const execution_flow::HistoricalBaselineReferenceV1 latest{
      reference.archive.path,reference.archive.cut,
      reference.baseline.path,reference.baseline.cut,
      reference.archive_version,reference.baseline_version};
  const auto before=baseline_snapshot(consumer_id_,manifest,registry,risk,oms,
      latest,sources,corrections,&reference);
  if (!before) return false;
  if (current_payload_==before) {
    const auto after=baseline_snapshot(consumer_id_,manifest,registry,risk,
        oms,latest,sources,corrections,&reference);
    return after && *after==*before && file_cut(path_)==current_file_cut_;
  }
  const auto bytes=frame(*before,3);
  const Bytes prepared(bytes.begin(),bytes.end()-4);
  const Bytes marker(bytes.end()-4,bytes.end());
  if (bytes.size()>kMaxFrame || ::lseek(descriptor_,0,SEEK_END)<0 ||
      !write_all(descriptor_,prepared) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !write_all(descriptor_,marker) ||
      (before_sync_ && before_sync_(descriptor_)!=0) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
    fail(RiskConsumerCheckpointStatusV1::IoError);return false;
  }
  const auto after=baseline_snapshot(consumer_id_,manifest,registry,risk,oms,
      latest,sources,corrections,&reference);
  if (!after || *after!=*before) return false;
  current_payload_=*before;
  current_version_=3;
  current_file_cut_=file_cut(path_);
  if (!current_file_cut_) {
    fail(RiskConsumerCheckpointStatusV1::IoError);return false;
  }
  return true;
}

bool DurableRiskConsumerCheckpointV1::verify_cumulative_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const RiskCorrectionCheckpointInputsV1& corrections) const {
  if (!healthy_ || !current_payload_ || current_version_!=3 ||
      !same_file(descriptor_,path_) || !current_file_cut_ ||
      file_cut(path_)!=current_file_cut_) return false;
  const execution_flow::HistoricalBaselineReferenceV1 latest{
      reference.archive.path,reference.archive.cut,
      reference.baseline.path,reference.baseline.cut,
      reference.archive_version,reference.baseline_version};
  const auto current=baseline_snapshot(consumer_id_,manifest,registry,risk,
      oms,latest,sources,corrections,&reference);
  return current && *current==*current_payload_;
}

std::optional<std::array<std::uint64_t,4>>
DurableRiskConsumerCheckpointV1::validated_checkpoint_file_cut() const {
  if (!healthy_ || !current_payload_ || !current_file_cut_ ||
      !same_file(descriptor_,path_) || file_cut(path_)!=current_file_cut_)
    return std::nullopt;
  return current_file_cut_;
}

} // namespace gtrader::risk
