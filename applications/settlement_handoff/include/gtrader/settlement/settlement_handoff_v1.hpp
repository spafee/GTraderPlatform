#pragma once

#include <gtrader/positions/durable_position_checkpoint_v2.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace gtrader::settlement {

// A local read value, not a clearing message or an external ACK.
struct SettlementExecutionLineV1 {
  execution::TradeReportV1 original{};
  std::uint64_t source_epoch{};
  std::uint64_t effective_lots{};
  // Empty after Reverse; the original immutable price remains in original.
  std::optional<std::int64_t> effective_price_ticks;
  std::optional<execution::ExecutionCorrectionV2> correction;
};

class SettlementFactHandoffV1 {
  positions::PositionCheckpointSnapshotV2 position_snapshot_;
  std::vector<SettlementExecutionLineV1> lines_;

public:
  [[nodiscard]] static std::optional<SettlementFactHandoffV1> read(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const positions::DurablePositionCheckpointV2& position_checkpoint,
      const std::vector<positions::CorrectionSourceLocationV2>& corrections,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const std::vector<positions::OpenedCorrectionSourceV2>&
          opened_corrections);
  [[nodiscard]] const positions::PositionSnapshotTokenV2& snapshot_token()
      const noexcept { return position_snapshot_.token; }
  [[nodiscard]] std::array<std::uint64_t,4> checkpoint_cut() const noexcept {
    return position_snapshot_.checkpoint.cut;
  }
  [[nodiscard]] const positions::PositionCheckpointSnapshotV2& position_snapshot()
      const noexcept { return position_snapshot_; }
  [[nodiscard]] const std::vector<SettlementExecutionLineV1>& lines()
      const noexcept { return lines_; }
};

} // namespace gtrader::settlement
