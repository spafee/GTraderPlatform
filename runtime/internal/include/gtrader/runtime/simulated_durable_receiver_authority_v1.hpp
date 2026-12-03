#pragma once

#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/runtime/simulated_receiver_prefix_file_v1.hpp>

#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>

namespace gtrader::runtime {

// Single local GFE1 authority for offline receiver failover experiments. The
// authority log is also the only simulated effect sink. It does not establish
// a remote quorum, an external effect commit, or writer-token authenticity.
class SimulatedDurableReceiverAuthorityV1 {
  SimulatedEpochFenceV1 fence_;
  const SimulatedFenceScopeV1 scope_;
public:
  SimulatedDurableReceiverAuthorityV1(std::filesystem::path path,
      SimulatedFenceScopeV1 scope,SimulatedFenceOpenV1 mode)
      :fence_(std::move(path),scope,mode),scope_(scope) {}

  [[nodiscard]] bool healthy() const noexcept { return fence_.healthy(); }

  [[nodiscard]] std::optional<SimulatedReceiverPrefixV1> prefix() {
    const auto snapshot=fence_.exact_snapshot();
    if (!snapshot) return std::nullopt;
    return SimulatedReceiverPrefixV1{snapshot->scope,snapshot->term,
                                     snapshot->effects};
  }

  [[nodiscard]] std::optional<std::uint64_t> promote(
      std::uint64_t expected_term,std::uint64_t receiver_id,
      const std::filesystem::path& candidate_prefix_path) {
    const auto result=fence_.compare_and_grant_with_prefix(expected_term,
        receiver_id,candidate_prefix_path);
    if (const auto* token=std::get_if<SimulatedFenceTokenV1>(&result))
      return token->term;
    return std::nullopt;
  }

  [[nodiscard]] SimulatedFenceSubmitV1 submit(
      std::uint64_t receiver_id,std::uint64_t receiver_term,
      const SimulatedFenceTokenV1& writer,std::uint64_t operation_id,
      std::string_view payload) {
    if (writer.scope!=scope_ || !writer.term || !writer.owner_id)
      return SimulatedFenceSubmitV1::Fenced;
    return fence_.submit({scope_,receiver_term,receiver_id},operation_id,
                         payload);
  }
};

} // namespace gtrader::runtime
