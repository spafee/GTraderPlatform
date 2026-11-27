#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/gateway_sim/simulated_terminal_candidate_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>

namespace gtrader::gateway_sim {

enum class SimulatedProducerOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class SimulatedProducerStatusV1 : std::uint8_t {
  Open, Closed, WriterBusy, Missing, Corrupt, SourceUnavailable, IoError
};

// Single-writer simulated producer endpoint. Its durable GTP1 close record
// stops this adapter from sending the epoch after restart. Direct Ingress
// writes remain outside the adapter and invalidate closed_and_matches().
class SimulatedProducerEpochV1 : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  execution::ExecutionIngressJournal& source_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  int descriptor_{-1};
  std::uint64_t file_device_{},file_inode_{};
  std::uint64_t wal_device_{},wal_inode_{},terminal_sequence_{};
  std::uint64_t candidate_device_{},candidate_inode_{};
  SimulatedProducerStatusV1 status_{SimulatedProducerStatusV1::IoError};

  [[nodiscard]] bool file_matches() const noexcept;
  [[nodiscard]] bool source_matches() const noexcept;
  void recover();
  [[nodiscard]] bool can_send();

public:
  SimulatedProducerEpochV1(
      std::filesystem::path path,
      execution::ExecutionIngressJournal& source,
      const execution_flow::DurableIngressSourceRegistry& registry,
      SimulatedProducerOpenModeV1 mode=
          SimulatedProducerOpenModeV1::CreateIfMissing);
  ~SimulatedProducerEpochV1();
  SimulatedProducerEpochV1(const SimulatedProducerEpochV1&)=delete;
  SimulatedProducerEpochV1& operator=(const SimulatedProducerEpochV1&)=delete;

  [[nodiscard]] SimulatedProducerStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] execution::IngressAppendResult send_trade(
      const execution::TradeReportV1& report);
  [[nodiscard]] execution::IngressAppendResult send_non_economic(
      const runtime::EventEnvelopeV1& envelope);
  [[nodiscard]] execution::IngressAppendResult send_cancel_confirmed(
      const contracts::ExternalCancelConfirmedV1& fact);
  [[nodiscard]] execution::IngressAppendResult send_raw_correction(
      const execution::ExecutionCorrectionV2& correction);
  [[nodiscard]] bool close(const SimulatedTerminalCandidateV1& candidate,
                           std::function<int(int)> sync={});
  [[nodiscard]] bool closed_and_matches(
      const SimulatedTerminalCandidateV1& candidate) const;
};

} // namespace gtrader::gateway_sim
