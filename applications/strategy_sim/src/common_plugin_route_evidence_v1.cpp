#include <gtrader/strategy_sim/common_plugin_route_evidence_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kMaxGqpBytes=8192+4096*129;
std::uint64_t word(std::uint64_t hash,std::uint64_t value) {
  for (int shift=56;shift>=0;shift-=8) {
    hash^=static_cast<std::uint8_t>(value>>shift);
    hash*=1099511628211ULL;
  }
  return hash;
}
std::uint64_t fingerprint(const std::filesystem::path& path,
    std::span<const std::uint8_t> prefix,std::uint64_t device,
    std::uint64_t inode) {
  auto hash=14695981039346656037ULL;
  const auto name=path.string();
  hash=word(hash,name.size());
  for (const char character:name) {
    hash^=static_cast<std::uint8_t>(character);
    hash*=1099511628211ULL;
  }
  for (const auto byte:prefix) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return word(word(hash,device),inode);
}
std::uint32_t frame_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size()<8) return 0;
  return (static_cast<std::uint32_t>(bytes[4])<<24U)|
      (static_cast<std::uint32_t>(bytes[5])<<16U)|
      (static_cast<std::uint32_t>(bytes[6])<<8U)|bytes[7];
}
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) {
  return a.intent_id==b.intent_id && a.tenant_id==b.tenant_id &&
      a.account_id==b.account_id && a.book_id==b.book_id &&
      a.venue_id==b.venue_id && a.instrument_id==b.instrument_id &&
      a.side==b.side && a.limit_price_ticks==b.limit_price_ticks &&
      a.open_quantity_lots==b.open_quantity_lots &&
      a.risk_admission_token==b.risk_admission_token;
}
}

std::optional<CommonPluginRouteEvidenceV1>
read_common_plugin_route_evidence_v1(
    const std::filesystem::path& common_path,
    const CommonPluginDecisionHeaderV1& header,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    std::span<const std::filesystem::path> approval_paths,
    const std::filesystem::path& module_path,
    const std::filesystem::path& helper_path,
    const TrustedCommonPluginDecisionReceiptV1& common,
    const TrustedDurableQuoteRecordReceiptV1& raw) {
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(config,scope,configuration) ||
      scope!=header.scope_digest ||
      configuration!=header.configuration_digest ||
      header.selected.manifest.stage!=
          runtime::PluginRolloutStageV1::PromotionCandidate ||
      header.selected.manifest.generation<2 ||
      header.selected.manifest.generation!=approval_paths.size() ||
      header.selected.manifest.input_schema_version!=1 ||
      header.selected.manifest.output_schema_version!=1 ||
      header.selected.manifest.output_bytes!=1)
    return {};
  const auto prior=runtime::DurablePluginApprovalV1::recover(
      approval_paths.first(approval_paths.size()-1),scope,
      header.selected.manifest.capability);
  if (!prior || header.prior_approval_digest!=prior->approval_digest)
    return {};
  const runtime::PluginApprovalExpectationV1 expected{
      scope,configuration,header.selected.manifest.capability,
      header.selected.manifest.input_schema_version,
      header.selected.manifest.output_schema_version,
      header.selected.manifest.input_bytes,
      header.selected.manifest.output_bytes};
  const auto deployment=runtime::ApprovedPluginSessionV1::load(
      module_path,helper_path,approval_paths,expected);
  if (!deployment || deployment->manifest()!=header.selected.manifest)
    return {};
  const auto outcome=DurableCommonPluginDecisionV1::read_candidate_prefix(
      common_path,header,config,reference_path,approval_paths,common,raw);
  const auto original=DurableQuoteDecisionV1::read_quote_record_prefix(
      header.qd_path,config,reference_path,raw);
  if (!outcome || !outcome->intent || !original ||
      !common.fingerprint() ||
      original->record_index!=outcome->qd_index ||
      original->frame_crc!=outcome->qd_frame_crc ||
      original->record.quote.sequence!=outcome->quote_sequence ||
      original->record.evaluation_time_ns!=outcome->evaluation_time_ns)
    return {};
  if (runtime::DurablePluginApprovalV1::recover(
          approval_paths,scope,expected.capability)!=header.selected)
    return {};
  return CommonPluginRouteEvidenceV1{
      {header.qd_path,original->device,original->inode,
       original->record_index,original->frame_crc,
       original->reference_cut,*outcome->intent},
      common.fingerprint()};
}

std::optional<CommonPluginRouteEvidenceV1>
read_fenced_common_plugin_route_evidence_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const std::filesystem::path& common_path,
    const std::filesystem::path& fence_path,
    const StrategyIntentConfigV1& config,
    std::span<const std::filesystem::path> approval_paths,
    const std::filesystem::path& module_path,
    const std::filesystem::path& helper_path,
    std::uint64_t qd_index) {
  if (!qd_index || qd_index>raw.record_count() ||
      common_path.empty() || fence_path.empty()) return {};
  const auto original=raw.decision(static_cast<std::size_t>(qd_index-1));
  if (!original) return {};
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(config,scope,configuration)) return {};
  const auto selected=runtime::DurablePluginApprovalV1::
      select_promotion_history(approval_paths,scope,
          {0x51554f54455f5631ULL,0x5349474e414c5f31ULL},
          original->record.quote.sequence);
  if (!selected ||
      selected->selected.manifest.generation>=approval_paths.size() ||
      selected->selected.manifest.generation<2 ||
      selected->selected.manifest.input_schema_version!=1 ||
      selected->selected.manifest.output_schema_version!=1 ||
      selected->selected.manifest.output_bytes!=1) return {};
  const auto rollback=runtime::DurablePluginApprovalV1::recover(
      approval_paths.first(static_cast<std::size_t>(
          selected->selected.manifest.generation+1)),scope,
      selected->selected.manifest.capability);
  if (!rollback || rollback->manifest.stage!=
          runtime::PluginRolloutStageV1::Rollback)
    return {};
  const auto fence=CommonPluginRollbackFenceV1::verify(
      fence_path,common_path,selected->selected.approval_digest,
      rollback->approval_digest,1);
  if (!fence || fence->gqp_bytes>kMaxGqpBytes) return {};
  const int fd=::open(common_path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  struct stat opened{},named{};
  const auto identity=[&] {
    return ::fstat(fd,&opened)==0 && ::lstat(common_path.c_str(),&named)==0 &&
        S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
        opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
        static_cast<std::uint64_t>(opened.st_dev)==fence->gqp_device &&
        static_cast<std::uint64_t>(opened.st_ino)==fence->gqp_inode &&
        opened.st_size>=static_cast<off_t>(fence->gqp_bytes);
  };
  Bytes bytes(static_cast<std::size_t>(fence->gqp_bytes));
  bool valid=identity() && runtime::journal_read_exact_v1(
      fd,0,bytes.data(),bytes.size());
  std::optional<CommonPluginDecisionHeaderV1> header;
  std::optional<CommonPluginDecisionOutcomeV1> outcome;
  std::size_t candidate_end{};
  std::uint64_t last_index{},last_sequence{};
  for (std::size_t at=0;valid && at<bytes.size();) {
    const auto size=frame_size(std::span(bytes).subspan(at));
    if (size<20 || size>bytes.size()-at) { valid=false; break; }
    const auto frame=std::span(bytes).subspan(at,size);
    if (!at) {
      header=decode_common_plugin_header_v1(frame);
      valid=header && header->selected==selected->selected &&
          header->scope_digest==scope &&
          header->configuration_digest==configuration &&
          header->qd_path==raw.source().path &&
          header->qd_device==raw.source().device &&
          header->qd_inode==raw.source().inode;
    } else {
      const auto decoded=decode_common_plugin_outcome_v1(frame);
      valid=decoded && decoded->qd_index>last_index &&
          decoded->quote_sequence>last_sequence &&
          runtime::plugin_rollout_selects_v1(
              selected->selected.manifest,decoded->quote_sequence);
      if (valid) {
        last_index=decoded->qd_index;
        last_sequence=decoded->quote_sequence;
        if (decoded->qd_index==qd_index) {
          outcome=*decoded;
          candidate_end=at+size;
        }
      }
    }
    at+=size;
  }
  Bytes rechecked(bytes.size());
  valid=valid && header && outcome && candidate_end &&
      runtime::journal_read_exact_v1(fd,0,rechecked.data(),rechecked.size()) &&
      rechecked==bytes && identity();
  ::close(fd);
  if (!valid || !outcome->signal || !outcome->intent ||
      outcome->qd_frame_crc!=original->frame_crc ||
      outcome->quote_sequence!=original->record.quote.sequence ||
      outcome->evaluation_time_ns!=original->record.evaluation_time_ns ||
      !CommonPluginRollbackFenceV1::verify(fence_path,common_path,
          selected->selected.approval_digest,
          rollback->approval_digest,candidate_end)) return {};
  const runtime::PluginApprovalExpectationV1 expected{
      scope,configuration,selected->selected.manifest.capability,
      selected->selected.manifest.input_schema_version,
      selected->selected.manifest.output_schema_version,
      selected->selected.manifest.input_bytes,
      selected->selected.manifest.output_bytes};
  const auto prior_paths=approval_paths.first(
      static_cast<std::size_t>(selected->selected.manifest.generation));
  const auto prior=runtime::DurablePluginApprovalV1::recover(
      prior_paths.first(prior_paths.size()-1),scope,
      selected->selected.manifest.capability);
  if (!prior || header->prior_approval_digest!=prior->approval_digest)
    return {};
  const int qd=::open(raw.source().path.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (qd<0) return {};
  struct stat qd_opened{},qd_named{};
  std::array<std::uint8_t,276> qd_bytes{};
  const bool qd_valid=::fstat(qd,&qd_opened)==0 &&
      ::lstat(raw.source().path.c_str(),&qd_named)==0 &&
      S_ISREG(qd_opened.st_mode) && S_ISREG(qd_named.st_mode) &&
      qd_opened.st_dev==qd_named.st_dev &&
      qd_opened.st_ino==qd_named.st_ino &&
      static_cast<std::uint64_t>(qd_opened.st_dev)==raw.source().device &&
      static_cast<std::uint64_t>(qd_opened.st_ino)==raw.source().inode &&
      runtime::journal_read_exact_v1(qd,0,qd_bytes.data(),qd_bytes.size()) &&
      qd_bytes==header->qd_header;
  ::close(qd);
  if (!qd_valid) return {};
  const auto deployment=runtime::ApprovedPluginSessionV1::load(
      module_path,helper_path,prior_paths,expected);
  const auto derived=derive_promoted_quote_decision_v1(config,
      original->record.quote,original->record.decision,outcome->signal);
  if (!deployment || deployment->manifest()!=selected->selected.manifest ||
      derived.status!=QuoteDecisionStatusV1::Candidate ||
      !derived.intent || !same_intent(*derived.intent,*outcome->intent) ||
      runtime::DurablePluginApprovalV1::select_promotion_history(
          approval_paths,scope,expected.capability,
          original->record.quote.sequence)!=selected) return {};
  const auto proof=fingerprint(common_path,
      std::span(bytes).first(candidate_end),fence->gqp_device,fence->gqp_inode);
  if (!proof) return {};
  const auto& source=raw.source();
  return CommonPluginRouteEvidenceV1{
      {source.path,source.device,source.inode,
       original->record_index,original->frame_crc,
       source.reference_cut,*outcome->intent},proof};
}

std::optional<CommonPluginRouteEvidenceV1>
read_recovered_common_plugin_route_evidence_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const RecoveredCommonPluginDecisionHistoryViewV1& common,
    const StrategyIntentConfigV1& config,
    std::span<const std::filesystem::path> approval_paths,
    const std::filesystem::path& module_path,
    const std::filesystem::path& helper_path,
    std::uint64_t qd_index) {
  if (!qd_index || qd_index>raw.record_count() ||
      common.header().qd_path!=raw.source().path ||
      common.header().qd_device!=raw.source().device ||
      common.header().qd_inode!=raw.source().inode) return {};
  const auto original=raw.decision(static_cast<std::size_t>(qd_index-1));
  const auto outcome=common.outcome(qd_index);
  const auto proof=common.fingerprint(qd_index);
  if (!original || !outcome || !outcome->signal || !outcome->intent ||
      !proof || !*proof || outcome->qd_index!=original->record_index ||
      outcome->qd_frame_crc!=original->frame_crc ||
      outcome->quote_sequence!=original->record.quote.sequence ||
      outcome->evaluation_time_ns!=original->record.evaluation_time_ns)
    return {};
  const auto& manifest=common.header().selected.manifest;
  std::array<std::uint8_t,32> scope{},configuration{};
  if (!common_quote_plugin_digests_v1(config,scope,configuration) ||
      scope!=common.header().scope_digest ||
      configuration!=common.header().configuration_digest ||
      manifest.stage!=runtime::PluginRolloutStageV1::PromotionCandidate ||
      manifest.generation<2 ||
      manifest.generation!=approval_paths.size() ||
      manifest.input_schema_version!=1 ||
      manifest.output_schema_version!=1 || manifest.output_bytes!=1)
    return {};
  const auto prior=runtime::DurablePluginApprovalV1::recover(
      approval_paths.first(approval_paths.size()-1),scope,manifest.capability);
  if (!prior || common.header().prior_approval_digest!=prior->approval_digest)
    return {};
  const runtime::PluginApprovalExpectationV1 expected{
      scope,configuration,manifest.capability,
      manifest.input_schema_version,manifest.output_schema_version,
      manifest.input_bytes,manifest.output_bytes};
  const auto deployment=runtime::ApprovedPluginSessionV1::load(
      module_path,helper_path,approval_paths,expected);
  if (!deployment || deployment->manifest()!=manifest) return {};
  const auto derived=derive_promoted_quote_decision_v1(config,
      original->record.quote,original->record.decision,outcome->signal);
  if (derived.status!=QuoteDecisionStatusV1::Candidate || !derived.intent ||
      !same_intent(*derived.intent,*outcome->intent) ||
      runtime::DurablePluginApprovalV1::recover(approval_paths,scope,
          manifest.capability)!=common.header().selected) return {};
  const auto& source=raw.source();
  return CommonPluginRouteEvidenceV1{
      {source.path,source.device,source.inode,original->record_index,
       original->frame_crc,source.reference_cut,*outcome->intent},*proof};
}

} // namespace gtrader::strategy_sim
