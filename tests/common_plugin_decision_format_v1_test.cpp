#include <gtrader/strategy_sim/common_plugin_decision_format_v1.hpp>

#include <cassert>

using namespace gtrader::strategy_sim;

int main() {
  CommonPluginDecisionHeaderV1 header;
  header.qd_path="/tmp/quote.gqd";
  header.qd_device=17;
  header.qd_inode=29;
  header.qd_header[0]='G';
  header.scope_digest[0]=1;
  header.configuration_digest[0]=2;
  header.selected.manifest.generation=3;
  header.selected.manifest.effective_sequence=8;
  header.selected.manifest.stage=
      gtrader::runtime::PluginRolloutStageV1::PromotionCandidate;
  header.selected.manifest.scope_digest=header.scope_digest;
  header.selected.manifest.configuration_digest=header.configuration_digest;
  header.selected.approval_digest[0]=4;
  header.prior_approval_digest[0]=5;
  auto bytes=encode_common_plugin_header_v1(header);
  assert(!bytes.empty());
  assert(decode_common_plugin_header_v1(bytes)==header);
  bytes[3]='1';
  assert(!decode_common_plugin_header_v1(bytes));
  bytes=encode_common_plugin_header_v1(header);
  bytes.back()^=1;
  assert(!decode_common_plugin_header_v1(bytes));

  CommonPluginDecisionOutcomeV1 outcome;
  outcome.qd_index=1;
  outcome.qd_frame_crc=123;
  outcome.quote_sequence=8;
  outcome.evaluation_time_ns=456;
  auto no_signal=encode_common_plugin_outcome_v1(outcome);
  assert(!no_signal.empty());
  const auto decoded=decode_common_plugin_outcome_v1(no_signal);
  assert(decoded && !decoded->signal && !decoded->intent &&
      decoded->qd_frame_crc==123);
  no_signal[40]=1;
  assert(!decode_common_plugin_outcome_v1(no_signal));

  outcome.signal=true;
  outcome.intent=gtrader::contracts::ExecutionIntentV1{};
  outcome.intent->intent_id=8;
  auto signal=encode_common_plugin_outcome_v1(outcome);
  assert(!signal.empty());
  const auto derived=decode_common_plugin_outcome_v1(signal);
  assert(derived && derived->signal && derived->intent &&
      derived->intent->intent_id==8);
  signal[3]='1';
  assert(!decode_common_plugin_outcome_v1(signal));
}
