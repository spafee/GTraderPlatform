#include <gtrader/market_reference/advisory_plugin_v1.hpp>
#include <gtrader/market_reference/reference_advisory_plugin.h>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gtrader::market_reference {
namespace {
constexpr runtime::PluginCapabilityV1 kCapability{
    GTRADER_REFERENCE_ADVISORY_CAPABILITY_HIGH,
    GTRADER_REFERENCE_ADVISORY_CAPABILITY_LOW};

void put(std::uint8_t* output,std::size_t& offset,std::uint64_t value) noexcept {
  for (int shift=56;shift>=0;shift-=8)
    output[offset++]=static_cast<std::uint8_t>(value>>shift);
}

std::array<std::uint8_t,sizeof(gtrader_reference_advisory_input_v1)> encode(
    const gtrader_reference_advisory_input_v1& input) noexcept {
  std::array<std::uint8_t,sizeof(input)> bytes{};
  const auto copy=[&](std::size_t offset,const auto& field) {
    std::memcpy(bytes.data()+offset,&field,sizeof(field));
  };
  copy(offsetof(gtrader_reference_advisory_input_v1,struct_size),input.struct_size);
  copy(offsetof(gtrader_reference_advisory_input_v1,max_tick_scale),
      input.max_tick_scale);
  copy(offsetof(gtrader_reference_advisory_input_v1,publication_sequence),
      input.publication_sequence);
  copy(offsetof(gtrader_reference_advisory_input_v1,tenant_id),input.tenant_id);
  copy(offsetof(gtrader_reference_advisory_input_v1,venue_id),input.venue_id);
  copy(offsetof(gtrader_reference_advisory_input_v1,instrument_id),
      input.instrument_id);
  copy(offsetof(gtrader_reference_advisory_input_v1,tick_coefficient),
      input.tick_coefficient);
  copy(offsetof(gtrader_reference_advisory_input_v1,tick_scale),input.tick_scale);
  copy(offsetof(gtrader_reference_advisory_input_v1,reserved),input.reserved);
  return bytes;
}
}

bool reference_advisory_plugin_digests_v1(
    const TrustedMarketReferenceCutV1& cut,std::uint32_t max_tick_scale,
    std::array<std::uint8_t,32>& scope_digest,
    std::array<std::uint8_t,32>& configuration_digest) noexcept {
  scope_digest.fill(0);
  configuration_digest.fill(0);
  if (runtime::HotPathIoScopeV1::active() || max_tick_scale>9) return false;
  try {
    if (!DurableMarketReferenceV1::verify_current(cut)) return false;
    const auto& reference=cut.evidence().reference;
    if (!reference.valid()) return false;
    std::array<std::uint8_t,5+5*8> scope{'G','R','S','C','1'};
    std::size_t offset=5;
    put(scope.data(),offset,reference.book.tenant_id);
    put(scope.data(),offset,reference.book.account_id);
    put(scope.data(),offset,reference.book.book_id);
    put(scope.data(),offset,reference.instrument.venue_id);
    put(scope.data(),offset,reference.instrument.instrument_id);
    std::array<std::uint8_t,5+6*8> configuration{'G','R','C','F','1'};
    offset=5;
    put(configuration.data(),offset,reference.book.tenant_id);
    put(configuration.data(),offset,reference.book.account_id);
    put(configuration.data(),offset,reference.book.book_id);
    put(configuration.data(),offset,reference.instrument.venue_id);
    put(configuration.data(),offset,reference.instrument.instrument_id);
    put(configuration.data(),offset,max_tick_scale);
    return runtime::plugin_sha256_bytes_v1(scope,scope_digest) &&
        runtime::plugin_sha256_bytes_v1(
            configuration,configuration_digest) &&
        DurableMarketReferenceV1::verify_current(cut);
  } catch (...) { return false; }
}

std::unique_ptr<ReferenceAdvisoryPluginV1> ReferenceAdvisoryPluginV1::load(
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
    return std::unique_ptr<ReferenceAdvisoryPluginV1>(
        new ReferenceAdvisoryPluginV1(module,helper,module_digest,helper_digest));
  } catch (...) { return {}; }
}

std::unique_ptr<ReferenceAdvisoryPluginV1>
ReferenceAdvisoryPluginV1::load_approved(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::span<const std::filesystem::path> approval_paths,
    const TrustedMarketReferenceCutV1& cut,
    std::uint32_t max_tick_scale) noexcept {
  if (runtime::HotPathIoScopeV1::active()) return {};
  try {
    std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
    if (!reference_advisory_plugin_digests_v1(
            cut,max_tick_scale,scope_digest,configuration_digest)) return {};
    const runtime::PluginApprovalExpectationV1 expected{
        scope_digest,configuration_digest,kCapability,1,1,
        sizeof(gtrader_reference_advisory_input_v1),1};
    auto approved=runtime::ApprovedPluginSessionV1::load(
        module,helper,approval_paths,expected);
    if (!approved) return {};
    const auto manifest=approved->manifest();
    if (manifest.stage==runtime::PluginRolloutStageV1::PromotionCandidate)
      return {};
    auto result=std::unique_ptr<ReferenceAdvisoryPluginV1>(
        new ReferenceAdvisoryPluginV1(module,helper,
            manifest.module_digest,manifest.helper_digest));
    result->approved_scope_digest_=scope_digest;
    result->approved_max_tick_scale_=max_tick_scale;
    result->approved_=std::move(approved);
    return result;
  } catch (...) { return {}; }
}

std::optional<bool> ReferenceAdvisoryPluginV1::evaluate(
    const TrustedMarketReferenceCutV1& cut,
    std::uint32_t max_tick_scale) noexcept {
  if (runtime::HotPathIoScopeV1::active() || max_tick_scale>9) return {};
  try {
    if (!DurableMarketReferenceV1::verify_current(cut)) return {};
    const auto& evidence=cut.evidence();
    const auto& reference=evidence.reference;
    if (!reference.valid()) return {};
    if (approved_) {
      std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
      if (max_tick_scale!=*approved_max_tick_scale_ ||
          !reference_advisory_plugin_digests_v1(cut,max_tick_scale,
              scope_digest,configuration_digest) ||
          scope_digest!=*approved_scope_digest_) return {};
    }
    const gtrader_reference_advisory_input_v1 input{
        sizeof(gtrader_reference_advisory_input_v1),max_tick_scale,
        evidence.publication_sequence,reference.book.tenant_id,
        reference.instrument.venue_id,reference.instrument.instrument_id,
        reference.instrument.price_tick.coefficient,
        reference.instrument.price_tick.scale,0};
    const auto bytes=encode(input);
    const auto result=approved_ ? approved_->evaluate(
        evidence.publication_sequence,bytes,std::chrono::seconds(2)) :
        process_.run_pinned(helper_.c_str(),module_.c_str(),kCapability,
            helper_digest_,module_digest_,bytes,1,std::chrono::seconds(2));
    if (!result || result->size()!=1 || (*result)[0]>1 ||
        !DurableMarketReferenceV1::verify_current(cut)) return {};
    return (*result)[0]!=0;
  } catch (...) { return {}; }
}

} // namespace gtrader::market_reference
