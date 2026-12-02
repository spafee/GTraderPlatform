#include <gtrader/source_retirement/materialized_baseline_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::source_retirement {
namespace {
using Bound=execution_flow::MaterializedBoundFileV1;
std::uint32_t crc32(const std::uint8_t* data,std::size_t size,
                    std::uint32_t running=0xffffffffU) {
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return running;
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
std::optional<Bound> file_cut(const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      path.native().size()>4096) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{},named{};
  bool okay=::fstat(fd,&before)==0 && S_ISREG(before.st_mode) &&
      before.st_size>=0 &&
      ::lstat(path.c_str(),&named)==0 && S_ISREG(named.st_mode) &&
      before.st_dev==named.st_dev && before.st_ino==named.st_ino;
  std::uint32_t running=0xffffffffU;
  std::array<std::uint8_t,8192> buffer{};
  for (std::uint64_t at=0;okay &&
       at<static_cast<std::uint64_t>(before.st_size);) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),
            static_cast<std::uint64_t>(before.st_size)-at));
    const auto n=::pread(fd,buffer.data(),count,static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { okay=false;break; }
    running=crc32(buffer.data(),static_cast<std::size_t>(n),running);
    at+=static_cast<std::uint64_t>(n);
  }
  okay=okay && ::fstat(fd,&after)==0 && stable(before,after) &&
      ::lstat(path.c_str(),&named)==0 && S_ISREG(named.st_mode) &&
      named.st_dev==before.st_dev && named.st_ino==before.st_ino;
  ::close(fd);
  if (!okay) return std::nullopt;
  return Bound{path,{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),
      static_cast<std::uint64_t>(before.st_size),~running}};
}
std::optional<std::vector<positions::OpenedCorrectionSourceV2>>
opened_corrections(const RetirementReadinessInputsV1& current) {
  if (current.risk_corrections.size()!=current.position_corrections.size())
    return std::nullopt;
  std::vector<positions::OpenedCorrectionSourceV2> result;
  for (const auto& location:current.position_corrections) {
    const auto found=std::find_if(current.risk_corrections.begin(),
        current.risk_corrections.end(),[&](const auto& pair) {
          return pair.first && pair.second &&
              pair.first->path()==location.correction_path &&
              pair.second->path()==location.checkpoint_path;
        });
    if (found==current.risk_corrections.end()) return std::nullopt;
    result.push_back({location.stream,found->first,found->second});
  }
  return result;
}
std::optional<std::vector<risk::RiskCorrectionEvidenceV1>>
replay_corrections(const RetirementReadinessInputsV1& current) {
  std::vector<risk::RiskCorrectionEvidenceV1> result;
  for (const auto& [journal,recovery]:current.risk_corrections) {
    if (!journal || !recovery) return std::nullopt;
    const auto& key=recovery->binding().correction_source;
    const auto found=std::find_if(current.sources.begin(),
        current.sources.end(),[&](const auto* source) {
          if (!source) return false;
          const auto stream=source->stream();
          return stream.tenant_id==key.tenant_id &&
              stream.producer_id==key.producer_id &&
              stream.partition_key==key.partition_key &&
              stream.epoch==key.epoch;
        });
    if (found==current.sources.end()) return std::nullopt;
    result.push_back({*found,journal,recovery,&current.oms});
  }
  return result;
}
auto neutral_liabilities(const risk::RiskLiabilitySnapshotV1& liabilities) {
  std::pair<std::vector<execution_flow::MaterializedRiskScopeV1>,
            std::vector<execution_flow::MaterializedRiskTokenV1>> result;
  for (const auto& item:liabilities.scopes)
    result.first.push_back({item.scope.tenant_id,item.scope.account_id,
        item.scope.instrument_id,item.maximum_lots,item.reserved_lots});
  for (const auto& item:liabilities.tokens) {
    const auto& intent=item.admission.intent;
    result.second.push_back({item.admission.token,intent.tenant_id,
        intent.account_id,intent.instrument_id,item.admission.command_id,
        intent.intent_id,intent.open_quantity_lots,item.remaining_lots,
        item.cancelled_pending_late_fill,item.order_id,item.order_revision,
        item.reservation_id,item.cancel_fact ?
            item.cancel_fact->envelope.event_id : 0});
  }
  return result;
}
std::optional<execution_flow::MaterializedBaselinePayloadV1> payload(
    const RetirementReadinessInputsV1& current) {
  const auto liabilities=current.risk.liabilities_snapshot();
  const auto opened=opened_corrections(current);
  const auto correction_evidence=replay_corrections(current);
  if (!liabilities || !opened || !correction_evidence) return std::nullopt;
  const auto replayed=current.risk.replay_liabilities_snapshot(
      current.oms,current.sources,*correction_evidence);
  if (!replayed || neutral_liabilities(*liabilities)!=
                   neutral_liabilities(*replayed)) return std::nullopt;
  const auto position=positions::PositionDeltaProjectionV2::rebuild_opened(
      current.manifest,current.registry,current.oms,
      current.position_corrections,current.sources,*opened);
  const auto risk_corrections=current.risk.applied_corrections_snapshot();
  const auto risk_checkpoint=
      current.risk_checkpoint.validated_checkpoint_file_cut();
  const auto position_checkpoint=
      current.position_checkpoint.validated_checkpoint_file_cut();
  const auto oms_position=current.oms.journal_position();
  const auto risk_position=current.risk.journal_position();
  if (!position || !risk_corrections || !risk_checkpoint ||
      !position_checkpoint ||
      !oms_position || !risk_position || !current.risk.oms_consistent(current.oms))
    return std::nullopt;
  auto risk_checkpoint_file=file_cut(current.risk_checkpoint.path());
  auto position_checkpoint_file=file_cut(current.position_checkpoint.path());
  auto oms_file=file_cut(current.oms.path());
  auto risk_file=file_cut(current.risk.path());
  if (!risk_checkpoint_file || !position_checkpoint_file || !oms_file ||
      !risk_file || risk_checkpoint_file->cut!=*risk_checkpoint ||
      position_checkpoint_file->cut!=*position_checkpoint ||
      std::array{oms_file->cut[0],oms_file->cut[1],oms_file->cut[2]}!=
          *oms_position ||
      std::array{risk_file->cut[0],risk_file->cut[1],risk_file->cut[2]}!=
          *risk_position) return std::nullopt;
  execution_flow::MaterializedBaselinePayloadV1 result;
  result.risk_checkpoint=*risk_checkpoint_file;
  result.position_checkpoint=*position_checkpoint_file;
  result.oms=*oms_file;result.risk=*risk_file;
  for (const auto& [correction,recovery]:current.risk_corrections) {
    if (!correction || !recovery) return std::nullopt;
    const auto first=file_cut(correction->path());
    const auto second=file_cut(recovery->path());
    if (!first || !second) return std::nullopt;
    result.correction_evidence.push_back(*first);
    result.correction_evidence.push_back(*second);
  }
  std::sort(result.correction_evidence.begin(),
      result.correction_evidence.end(),[](const auto& a,const auto& b) {
        return a.path<b.path;
      });
  const auto position_lots=position->lots_snapshot();
  const auto execution_ids=position->execution_identities();
  const auto correction_ids=position->correction_identities();
  const auto revisions=position->correction_revisions();
  if (!position_lots || !execution_ids || !correction_ids || !revisions)
    return std::nullopt;
  for (const auto& [scope,lots]:*position_lots)
    result.lots.push_back({std::get<0>(scope),std::get<1>(scope),
                           std::get<2>(scope),lots});
  for (const auto& identity:*execution_ids)
    result.execution_identities.push_back({std::get<0>(identity),
        std::get<1>(identity),std::get<2>(identity),std::get<3>(identity)});
  for (const auto& identity:*correction_ids)
    result.correction_identities.push_back({std::get<0>(identity),
        std::get<1>(identity),std::get<2>(identity),std::get<3>(identity)});
  for (const auto& item:*revisions)
    result.correction_revisions.push_back({item.tenant_id,item.venue_id,
        item.venue_session_id,item.execution_id,item.correction_id,
        item.predecessor_revision,item.revision});
  std::vector<execution_flow::MaterializedCorrectionRevisionV1>
      risk_revisions;
  for (const auto& item:*risk_corrections)
    risk_revisions.push_back({item.target.tenant_id,item.target.venue_id,
        item.target.venue_session_id,item.target.execution_id,
        item.correction_id,item.predecessor_revision,
        item.applied_revision});
  std::sort(risk_revisions.begin(),risk_revisions.end());
  if (result.correction_revisions!=risk_revisions) return std::nullopt;
  auto [scopes,tokens]=neutral_liabilities(*replayed);
  result.risk_scopes=std::move(scopes);
  result.risk_tokens=std::move(tokens);
  return result;
}
bool same_payload(const execution_flow::MaterializedBaselinePayloadV1& a,
                  const execution_flow::MaterializedBaselinePayloadV1& b) {
  if (a.risk_checkpoint.path!=b.risk_checkpoint.path ||
      a.risk_checkpoint.cut!=b.risk_checkpoint.cut ||
      a.position_checkpoint.path!=b.position_checkpoint.path ||
      a.position_checkpoint.cut!=b.position_checkpoint.cut ||
      a.oms.path!=b.oms.path || a.oms.cut!=b.oms.cut ||
      a.risk.path!=b.risk.path || a.risk.cut!=b.risk.cut ||
      a.correction_evidence.size()!=b.correction_evidence.size() ||
      a.lots!=b.lots ||
      a.execution_identities!=b.execution_identities ||
      a.correction_identities!=b.correction_identities ||
      a.correction_revisions!=b.correction_revisions ||
      a.risk_scopes!=b.risk_scopes ||
      a.risk_tokens!=b.risk_tokens) return false;
  for (std::size_t i=0;i<a.correction_evidence.size();++i)
    if (a.correction_evidence[i].path!=b.correction_evidence[i].path ||
        a.correction_evidence[i].cut!=b.correction_evidence[i].cut)
      return false;
  return true;
}
} // namespace

std::optional<MaterializedBaselineV1> MaterializedBaselineV1::publish(
    const std::filesystem::path& path,
    const DurableSuccessorManifestV1& retired,
    const DurableCurrentLineageAnchorV1& anchor,
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& history,
    const RetirementReadinessInputsV1& current,
    const execution_flow::HistoricalFactArchiveV1& archive,
    std::function<int(int)> before_sync) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!retired.validates_historical_prefix(transition,history) ||
      current.sources.size()!=archive.sources().size() ||
      !current.manifest.matches(current.registry)) return std::nullopt;
  const auto readiness=RetirementReadinessV1::capture(current);
  if (!readiness) return std::nullopt;
  const auto sources_match=[&] {
    for (std::size_t i=0;i<current.sources.size();++i) {
      const auto* source=current.sources[i];
      if (!source || source->last_durable_sequence()!=
                         archive.sources()[i].prefix.classified_sequence ||
          source->last_classified_sequence()!=
                         archive.sources()[i].prefix.classified_sequence ||
          !archive.verify_source_prefix(current.registry,i,*source,true))
        return false;
    }
    return true;
  };
  if (!sources_match()) return std::nullopt;
  const auto proof=execution_flow::RetiredLineageProofV1::recover(
      transition.path(),retired.path(),anchor.path(),archive,
      current.registry,current.manifest,anchor.bound_cut());
  if (!proof || proof->retired_stream().epoch!=
                    history.retiring_source.stream().epoch ||
      proof->terminal_sequence()!=history.terminal.terminal_sequence() ||
      anchor.retired_cut()!=retired.bound_cut()) return std::nullopt;
  const auto before=payload(current);
  if (!before || !readiness->matches_exact(current)) return std::nullopt;
  unsigned phase{};
  auto format=execution_flow::MaterializedBaselineFormatV1::publish(
      path,*proof,*before,archive,current.registry,current.manifest,
      [&](int fd) {
        if (before_sync && before_sync(fd)!=0) return -1;
        if (++phase==1) return 0;
        const auto sealed=payload(current);
        return sealed && same_payload(*before,*sealed) && sources_match()
            ? 0 : -1;
      });
  if (!format) return std::nullopt;
  const auto after=payload(current);
  const auto confirmed=execution_flow::RetiredLineageProofV1::recover(
      transition.path(),retired.path(),anchor.path(),archive,
      current.registry,current.manifest,anchor.bound_cut());
  if (!after || !same_payload(*before,*after) || !confirmed ||
      !readiness->matches_exact(current) || !sources_match() ||
      !execution_flow::MaterializedBaselineFormatV1::recover(
          path,format->bound_cut(),*confirmed,archive,current.registry,
          current.manifest)) return std::nullopt;
  MaterializedBaselineV1 result;
  result.format_=std::move(*format);
  return result;
}

std::optional<MaterializedBaselineV1> MaterializedBaselineV1::recover(
    const std::filesystem::path& path,
    const execution_flow::MaterializedCutV1& expected_cut,
    const execution_flow::RetiredLineageProofV1& proof,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const RetirementReadinessInputsV1& current) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  const auto readiness=RetirementReadinessV1::capture(current);
  if (!readiness) return std::nullopt;
  const auto rebuilt=payload(current);
  if (!rebuilt || !readiness->matches_exact(current) ||
      archive.sources().size()>current.sources.size())
    return std::nullopt;
  for (std::size_t i=0;i<archive.sources().size();++i)
    if (!current.sources[i] ||
        !archive.verify_source_prefix(current.registry,i,*current.sources[i]))
      return std::nullopt;
  // Verify the named baseline and its bound evidence after source callbacks.
  auto format=execution_flow::MaterializedBaselineFormatV1::recover(
      path,expected_cut,proof,archive,current.registry,current.manifest);
  if (!format || !same_payload(format->payload(),*rebuilt))
    return std::nullopt;
  MaterializedBaselineV1 result;
  result.format_=std::move(*format);
  return result;
}

} // namespace gtrader::source_retirement
