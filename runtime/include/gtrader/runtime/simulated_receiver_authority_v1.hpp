#pragma once

#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <cstdint>
#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gtrader::runtime {

struct SimulatedReceiverPrefixV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{};
  std::vector<std::pair<std::uint64_t,std::string>> effects;
  bool operator==(const SimulatedReceiverPrefixV1&) const = default;
};

// Process-local protocol model. A real receiver authority must provide the
// same atomic decision at the durable external-effect commit boundary.
class SimulatedReceiverAuthorityV1 {
  const SimulatedFenceScopeV1 scope_;
  std::mutex mutex_;
  std::uint64_t term_{},receiver_id_{};
  bool available_{true};
  std::vector<std::pair<std::uint64_t,std::string>> effects_;

public:
  explicit SimulatedReceiverAuthorityV1(SimulatedFenceScopeV1 scope)
      : scope_(scope) {}

  void set_available(bool available) {
    std::lock_guard lock(mutex_);
    available_=available;
  }

  [[nodiscard]] std::optional<SimulatedReceiverPrefixV1> prefix() {
    std::lock_guard lock(mutex_);
    if (!available_) return std::nullopt;
    return SimulatedReceiverPrefixV1{scope_,term_,effects_};
  }

  [[nodiscard]] std::optional<std::uint64_t> promote(
      std::uint64_t expected_term,std::uint64_t receiver_id,
      const SimulatedReceiverPrefixV1& candidate_prefix) {
    std::lock_guard lock(mutex_);
    if (!available_ || !receiver_id || term_!=expected_term ||
        term_==UINT64_MAX || candidate_prefix.scope!=scope_ ||
        candidate_prefix.term!=term_ || candidate_prefix.effects!=effects_)
      return std::nullopt;
    receiver_id_=receiver_id;
    return ++term_;
  }

  [[nodiscard]] SimulatedFenceSubmitV1 submit(
      std::uint64_t receiver_id,std::uint64_t receiver_term,
      const SimulatedFenceTokenV1& writer,std::uint64_t operation_id,
      std::string_view payload) {
    std::lock_guard lock(mutex_);
    if (!available_) return SimulatedFenceSubmitV1::Unavailable;
    if (receiver_id!=receiver_id_ || receiver_term!=term_ ||
        writer.scope!=scope_ || !writer.term || !writer.owner_id)
      return SimulatedFenceSubmitV1::Fenced;
    if (!operation_id || payload.empty() || payload.size()>1024)
      return SimulatedFenceSubmitV1::Conflict;
    const auto existing=std::find_if(effects_.begin(),effects_.end(),
        [operation_id](const auto& effect) {
          return effect.first==operation_id;
        });
    if (existing!=effects_.end())
      return existing->second==payload ?
          SimulatedFenceSubmitV1::Replay : SimulatedFenceSubmitV1::Conflict;
    effects_.emplace_back(operation_id,payload);
    return SimulatedFenceSubmitV1::Applied;
  }

  [[nodiscard]] std::size_t effect_count() {
    std::lock_guard lock(mutex_);
    return effects_.size();
  }
};

} // namespace gtrader::runtime
