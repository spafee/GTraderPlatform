#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace gtrader::strategy_sim {
namespace {
constexpr runtime::PluginCapabilityV1 kQuoteCapability{
    0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
static_assert(static_cast<std::uint32_t>(contracts::Side::Buy)==
    GTRADER_QUOTE_SIGNAL_BUY);
static_assert(static_cast<std::uint32_t>(contracts::Side::Sell)==
    GTRADER_QUOTE_SIGNAL_SELL);

void put(std::uint8_t* output,std::size_t& offset,std::uint64_t value) noexcept {
  for (int shift=56;shift>=0;shift-=8)
    output[offset++]=static_cast<std::uint8_t>(value>>shift);
}

std::array<std::uint8_t,sizeof(gtrader_quote_signal_input_v1)> encode(
    const gtrader_quote_signal_input_v1& input) noexcept {
  std::array<std::uint8_t,sizeof(input)> bytes{};
  const auto copy=[&](std::size_t offset,const auto& field) {
    std::memcpy(bytes.data()+offset,&field,sizeof(field));
  };
  copy(offsetof(gtrader_quote_signal_input_v1,struct_size),input.struct_size);
  copy(offsetof(gtrader_quote_signal_input_v1,side),input.side);
  copy(offsetof(gtrader_quote_signal_input_v1,sequence),input.sequence);
  copy(offsetof(gtrader_quote_signal_input_v1,evaluation_time_ns),
      input.evaluation_time_ns);
  copy(offsetof(gtrader_quote_signal_input_v1,bid_ticks),input.bid_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,ask_ticks),input.ask_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,threshold_ticks),
      input.threshold_ticks);
  copy(offsetof(gtrader_quote_signal_input_v1,bid_lots),input.bid_lots);
  copy(offsetof(gtrader_quote_signal_input_v1,ask_lots),input.ask_lots);
  return bytes;
}
}

bool common_quote_plugin_digests_v1(const StrategyIntentConfigV1& c,
    std::array<std::uint8_t,32>& scope_digest,
    std::array<std::uint8_t,32>& configuration_digest) noexcept {
  scope_digest.fill(0);
  configuration_digest.fill(0);
  if (!c.source.tenant || !c.source.feed || !c.source.partition ||
      !c.source.epoch || !c.account || !c.book || !c.venue ||
      !c.instrument ||
      (c.side!=contracts::Side::Buy && c.side!=contracts::Side::Sell) ||
      c.threshold_ticks<=0 || !c.lots || !c.intent_id_base ||
      !c.max_sequence || !c.max_age_ns ||
      c.max_sequence>std::numeric_limits<std::uint64_t>::max()-
          c.intent_id_base) return false;
  std::array<std::uint8_t,5+6*8> scope{'G','Q','S','C','1'};
  std::size_t offset=5;
  put(scope.data(),offset,c.source.tenant);
  put(scope.data(),offset,c.source.feed);
  put(scope.data(),offset,c.source.partition);
  put(scope.data(),offset,c.source.epoch);
  put(scope.data(),offset,c.venue);
  put(scope.data(),offset,c.instrument);
  std::array<std::uint8_t,5+14*8> configuration{'G','Q','C','F','1'};
  offset=5;
  put(configuration.data(),offset,c.source.tenant);
  put(configuration.data(),offset,c.source.feed);
  put(configuration.data(),offset,c.source.partition);
  put(configuration.data(),offset,c.source.epoch);
  put(configuration.data(),offset,c.account);
  put(configuration.data(),offset,c.book);
  put(configuration.data(),offset,c.venue);
  put(configuration.data(),offset,c.instrument);
  put(configuration.data(),offset,static_cast<std::uint64_t>(c.side));
  put(configuration.data(),offset,static_cast<std::uint64_t>(c.threshold_ticks));
  put(configuration.data(),offset,c.lots);
  put(configuration.data(),offset,c.intent_id_base);
  put(configuration.data(),offset,c.max_sequence);
  put(configuration.data(),offset,c.max_age_ns);
  return runtime::plugin_sha256_bytes_v1(scope,scope_digest) &&
      runtime::plugin_sha256_bytes_v1(configuration,configuration_digest);
}

std::unique_ptr<CommonQuoteSignalPluginV1> CommonQuoteSignalPluginV1::load(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::array<std::uint8_t,32> module_digest,
    std::array<std::uint8_t,32> helper_digest) noexcept {
  if (runtime::HotPathIoScopeV1::active() || !module.is_absolute() ||
      !helper.is_absolute() ||
      std::all_of(module_digest.begin(),module_digest.end(),
          [](std::uint8_t byte) { return byte==0; }) ||
      std::all_of(helper_digest.begin(),helper_digest.end(),
          [](std::uint8_t byte) { return byte==0; })) return {};
  try {
    return std::unique_ptr<CommonQuoteSignalPluginV1>(
        new CommonQuoteSignalPluginV1(module,helper,module_digest,helper_digest));
  } catch (...) { return {}; }
}

std::unique_ptr<CommonQuoteSignalPluginV1>
CommonQuoteSignalPluginV1::load_approved(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::span<const std::filesystem::path> approval_paths,
    const StrategyIntentConfigV1& config) noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  try {
    std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
    if (!common_quote_plugin_digests_v1(
            config,scope_digest,configuration_digest)) return {};
    const runtime::PluginApprovalExpectationV1 expected{
        scope_digest,configuration_digest,kQuoteCapability,1,1,
        sizeof(gtrader_quote_signal_input_v1),1};
    auto approved=runtime::ApprovedPluginSessionV1::load(
        module,helper,approval_paths,expected);
    if (!approved) return {};
    const auto manifest=approved->manifest();
    if (manifest.last_sequence>config.max_sequence ||
        manifest.stage==runtime::PluginRolloutStageV1::PromotionCandidate)
      return {};
    auto result=std::unique_ptr<CommonQuoteSignalPluginV1>(
        new CommonQuoteSignalPluginV1(module,helper,
            manifest.module_digest,manifest.helper_digest));
    result->approved_config_=config;
    result->approved_=std::move(approved);
    return result;
  } catch (...) { return {}; }
}

std::optional<bool> CommonQuoteSignalPluginV1::evaluate(
    const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
    std::uint64_t evaluation_time_ns) noexcept {
  if (approved_) {
    const auto evidence=evaluate_approved_with_evidence(
        quote,config,evaluation_time_ns);
    return evidence ? std::optional<bool>(evidence->signal) : std::nullopt;
  }
  const gtrader_quote_signal_input_v1 input{
      sizeof(gtrader_quote_signal_input_v1),
      static_cast<std::uint32_t>(config.side),quote.sequence,evaluation_time_ns,
      quote.bid_ticks,quote.ask_ticks,config.threshold_ticks,
      quote.bid_lots,quote.ask_lots};
  const auto bytes=encode(input);
  const auto output=process_.run_pinned(helper_.c_str(),module_.c_str(),
      kQuoteCapability,helper_digest_,module_digest_,bytes,1,
      std::chrono::seconds(2));
  if (!output || output->size()!=1 || (*output)[0]>1) return {};
  return (*output)[0]!=0;
}

std::optional<CommonQuoteSignalEvidenceV1>
CommonQuoteSignalPluginV1::evaluate_approved_with_evidence(
    const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
    std::uint64_t evaluation_time_ns) noexcept {
  if (!approved_ || config!=*approved_config_ ||
      quote.source!=config.source || quote.venue!=config.venue ||
      quote.instrument!=config.instrument) return {};
  const gtrader_quote_signal_input_v1 input{
      sizeof(gtrader_quote_signal_input_v1),
      static_cast<std::uint32_t>(config.side),quote.sequence,evaluation_time_ns,
      quote.bid_ticks,quote.ask_ticks,config.threshold_ticks,
      quote.bid_lots,quote.ask_lots};
  auto evaluation=approved_->evaluate_with_evidence(
      quote.sequence,encode(input),std::chrono::seconds(2));
  if (!evaluation || evaluation->payload.size()!=1 ||
      evaluation->payload[0]>1) return {};
  return CommonQuoteSignalEvidenceV1{
      evaluation->payload[0]!=0,std::move(*evaluation)};
}

} // namespace gtrader::strategy_sim
