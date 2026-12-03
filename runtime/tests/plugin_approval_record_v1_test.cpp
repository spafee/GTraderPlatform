#include <gtrader/runtime/plugin_approval_record_v1.hpp>

#include <cassert>

int main() {
  using namespace gtrader::runtime;
  PluginApprovalRecordV1 first{};
  auto& m=first.manifest;
  m.generation=1;
  m.effective_sequence=100;
  m.capability={1,2};
  m.abi_version=GTRADER_PLUGIN_ABI_V1;
  m.input_schema_version=1;
  m.output_schema_version=1;
  m.input_bytes=32;
  m.output_bytes=1;
  m.scope_digest[0]=1;
  m.module_digest[0]=2;
  m.helper_digest[0]=3;
  m.configuration_digest[0]=4;
  m.first_sequence=100;
  m.last_sequence=300;
  m.every_nth=2;
  assert(valid_plugin_rollout_next_v1(m,{}));
  auto bytes=encode_plugin_approval_record_v1(first);
  assert(bytes.size()==kPluginApprovalRecordSizeV1);
  assert(decode_plugin_approval_record_v1(bytes)==first);
  bytes[0]='G'; bytes[1]='P'; bytes[2]='A'; bytes[3]='1';
  assert(!decode_plugin_approval_record_v1(bytes));
  bytes=encode_plugin_approval_record_v1(first);
  bytes[76]^=1;
  assert(!decode_plugin_approval_record_v1(bytes));
  bytes=encode_plugin_approval_record_v1(first);
  bytes.back()^=1;
  assert(!decode_plugin_approval_record_v1(bytes));
  auto second=first;
  second.manifest.generation=2;
  second.manifest.effective_sequence=120;
  second.manifest.stage=PluginRolloutStageV1::CanaryVetoOnly;
  second.prior_approval_digest[0]=9;
  assert(valid_plugin_rollout_next_v1(second.manifest,first.manifest));
  assert(decode_plugin_approval_record_v1(
      encode_plugin_approval_record_v1(second))==second);
  second.prior_approval_digest.fill(0);
  assert(!decode_plugin_approval_record_v1(
      encode_plugin_approval_record_v1(second)));
}
