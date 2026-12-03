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
// a remote quorum or a separate external effect commit.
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

  [[nodiscard]] std::optional<SimulatedWriterFenceTokenV1> grant_writer(
      std::uint64_t expected_term,std::uint64_t writer_id) {
    const auto result=fence_.compare_and_grant_writer(expected_term,writer_id);
    if (const auto* token=std::get_if<SimulatedWriterFenceTokenV1>(&result))
      return *token;
    return std::nullopt;
  }

  [[nodiscard]] SimulatedFenceSubmitV1 submit(
      std::uint64_t receiver_id,std::uint64_t receiver_term,
      const SimulatedWriterFenceTokenV1& writer,std::uint64_t operation_id,
      std::string_view payload) {
    return fence_.submit_dual({scope_,receiver_term,receiver_id},writer,
                              operation_id,payload);
  }
};

} // namespace gtrader::runtime
