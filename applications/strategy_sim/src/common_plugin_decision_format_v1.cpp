#include <gtrader/strategy_sim/common_plugin_decision_format_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/plugin_approval_record_v1.hpp>

#include <algorithm>
#include <string>

namespace gtrader::strategy_sim {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kPrefix=12,kSuffix=8,kIntent=80;
void put(Bytes& out,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    out.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint64_t get(std::span<const std::uint8_t> bytes,std::size_t at,int width) {
  std::uint64_t result=0;
  for (int i=0;i<width;++i) result=(result<<8U)|bytes[at+static_cast<std::size_t>(i)];
  return result;
}
Bytes frame(std::uint16_t type,const Bytes& body) {
  Bytes result{'G','Q','P','2'};
  put(result,kPrefix+body.size()+kSuffix,4);
  put(result,1,2); put(result,type,2);
  result.insert(result.end(),body.begin(),body.end());
  put(result,runtime::journal_crc32_v1(result),4);
  put(result,runtime::kJournalCommitMarkerV1,4);
  return result;
}
bool valid(std::span<const std::uint8_t> bytes,std::uint16_t type) {
  return bytes.size()>=kPrefix+kSuffix &&
      std::equal(bytes.begin(),bytes.begin()+4,"GQP2") &&
      get(bytes,4,4)==bytes.size() && get(bytes,8,2)==1 &&
      get(bytes,10,2)==type &&
      get(bytes,bytes.size()-8,4)==runtime::journal_crc32_v1(
          bytes.first(bytes.size()-8)) &&
      get(bytes,bytes.size()-4,4)==runtime::kJournalCommitMarkerV1;
}
bool zero(std::span<const std::uint8_t> bytes) {
  return std::all_of(bytes.begin(),bytes.end(),[](auto x){return x==0;});
}
}

Bytes encode_common_plugin_header_v1(const CommonPluginDecisionHeaderV1& x) {
  const auto path=x.qd_path.string();
  if (!x.qd_path.is_absolute() || path.empty() || path.size()>4096 ||
      path.find('\0')!=std::string::npos || !x.qd_device || !x.qd_inode ||
      !x.selected.manifest.generation ||
      x.selected.manifest.scope_digest!=x.scope_digest ||
      x.selected.manifest.configuration_digest!=x.configuration_digest ||
      x.selected.manifest.stage!=runtime::PluginRolloutStageV1::PromotionCandidate)
    return {};
  const runtime::PluginApprovalRecordV1 approval{
      x.selected.manifest,x.prior_approval_digest};
  const auto approval_bytes=runtime::encode_plugin_approval_record_v1(approval);
  if (approval_bytes.size()!=runtime::kPluginApprovalRecordSizeV1) return {};
  Bytes body;
  put(body,path.size(),4); body.insert(body.end(),path.begin(),path.end());
  put(body,x.qd_device,8); put(body,x.qd_inode,8);
  body.insert(body.end(),x.qd_header.begin(),x.qd_header.end());
  body.insert(body.end(),x.scope_digest.begin(),x.scope_digest.end());
  body.insert(body.end(),x.configuration_digest.begin(),x.configuration_digest.end());
  body.insert(body.end(),approval_bytes.begin(),approval_bytes.end());
  body.insert(body.end(),x.selected.approval_digest.begin(),
      x.selected.approval_digest.end());
  return frame(1,body);
}

std::optional<CommonPluginDecisionHeaderV1> decode_common_plugin_header_v1(
    std::span<const std::uint8_t> bytes) {
  constexpr auto fixed=4+8+8+276+32+32+runtime::kPluginApprovalRecordSizeV1+32;
  if (!valid(bytes,1) || bytes.size()<kPrefix+kSuffix+fixed) return {};
  const auto length=get(bytes,kPrefix,4);
  if (!length || length>4096 || bytes.size()!=kPrefix+kSuffix+fixed+length)
    return {};
  std::size_t at=kPrefix+4;
  const std::string path(bytes.begin()+static_cast<std::ptrdiff_t>(at),
      bytes.begin()+static_cast<std::ptrdiff_t>(at+length));
  if (path.find('\0')!=std::string::npos) return {};
  at+=length;
  CommonPluginDecisionHeaderV1 x;
  x.qd_path=path;
  x.qd_device=get(bytes,at,8); at+=8;
  x.qd_inode=get(bytes,at,8); at+=8;
  std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),276,
      x.qd_header.begin()); at+=276;
  std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),32,
      x.scope_digest.begin()); at+=32;
  std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),32,
      x.configuration_digest.begin()); at+=32;
  auto approval=runtime::decode_plugin_approval_record_v1(
      bytes.subspan(at,runtime::kPluginApprovalRecordSizeV1));
  if (!approval) return {};
  x.selected.manifest=approval->manifest;
  x.prior_approval_digest=approval->prior_approval_digest;
  at+=runtime::kPluginApprovalRecordSizeV1;
  std::copy_n(bytes.begin()+static_cast<std::ptrdiff_t>(at),32,
      x.selected.approval_digest.begin());
  return encode_common_plugin_header_v1(x)==Bytes(bytes.begin(),bytes.end()) ?
      std::optional(x) : std::nullopt;
}

Bytes encode_common_plugin_outcome_v1(const CommonPluginDecisionOutcomeV1& x) {
  if (!x.qd_index || !x.quote_sequence || !x.evaluation_time_ns ||
      x.signal!=x.intent.has_value()) return {};
  Bytes body;
  put(body,x.qd_index,8); put(body,x.qd_frame_crc,4);
  put(body,x.quote_sequence,8); put(body,x.evaluation_time_ns,8);
  put(body,x.signal?1:0,1);
  const auto i=x.intent.value_or(contracts::ExecutionIntentV1{});
  for (auto value:{i.intent_id,i.tenant_id,i.account_id,i.book_id,i.venue_id,
      i.instrument_id,static_cast<std::uint64_t>(i.side),
      static_cast<std::uint64_t>(i.limit_price_ticks),i.open_quantity_lots,
      i.risk_admission_token}) put(body,value,8);
  return frame(2,body);
}

std::optional<CommonPluginDecisionOutcomeV1> decode_common_plugin_outcome_v1(
    std::span<const std::uint8_t> bytes) {
  if (!valid(bytes,2) || bytes.size()!=kPrefix+8+4+8+8+1+kIntent+kSuffix)
    return {};
  CommonPluginDecisionOutcomeV1 x;
  x.qd_index=get(bytes,12,8); x.qd_frame_crc=get(bytes,20,4);
  x.quote_sequence=get(bytes,24,8); x.evaluation_time_ns=get(bytes,32,8);
  if (bytes[40]>1) return {};
  x.signal=bytes[40]==1;
  if (x.signal) {
    contracts::ExecutionIntentV1 i;
    i.intent_id=get(bytes,41,8); i.tenant_id=get(bytes,49,8);
    i.account_id=get(bytes,57,8); i.book_id=get(bytes,65,8);
    i.venue_id=get(bytes,73,8); i.instrument_id=get(bytes,81,8);
    const auto side=get(bytes,89,8);
    if (side>2) return {};
    i.side=static_cast<contracts::Side>(side);
    i.limit_price_ticks=static_cast<std::int64_t>(get(bytes,97,8));
    i.open_quantity_lots=get(bytes,105,8);
    i.risk_admission_token=get(bytes,113,8);
    x.intent=i;
  } else if (!zero(bytes.subspan(41,kIntent))) return {};
  return encode_common_plugin_outcome_v1(x)==Bytes(bytes.begin(),bytes.end()) ?
      std::optional(x) : std::nullopt;
}
} // namespace gtrader::strategy_sim
