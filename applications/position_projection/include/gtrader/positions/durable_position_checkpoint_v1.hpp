#pragma once

#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::positions {

enum class PositionCheckpointOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class PositionCheckpointStatusV1 : std::uint8_t {
  Ready, WriterBusy, Missing, Corrupt, IoError, Mismatch
};

struct PositionConsumerCheckpointV1 {
  std::uint64_t consumer_id{};
  std::uint64_t projection_version{};
  PositionSnapshotTokenV2 token{};
};

// Local append-only consumer checkpoint. Caller persists the projection first.
// This records a cut for replay; it never acknowledges an upstream source.
class DurablePositionCheckpointV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  std::uint64_t consumer_id_{};
  bool healthy_{};
  PositionCheckpointStatusV1 status_{PositionCheckpointStatusV1::IoError};
  std::optional<PositionConsumerCheckpointV1> current_;

  void fail(PositionCheckpointStatusV1 status) noexcept;
  void recover(bool created);

public:
  DurablePositionCheckpointV1(std::filesystem::path path,
      std::uint64_t consumer_id,
      PositionCheckpointOpenModeV1 mode=
          PositionCheckpointOpenModeV1::CreateIfMissing);
  ~DurablePositionCheckpointV1();
  DurablePositionCheckpointV1(const DurablePositionCheckpointV1&)=delete;
  DurablePositionCheckpointV1& operator=(const DurablePositionCheckpointV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] PositionCheckpointStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] const std::optional<PositionConsumerCheckpointV1>& current()
      const noexcept { return current_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool record_after_projection_persisted(
      std::uint64_t projection_version,
      const PositionSnapshotTokenV2& token);
};

} // namespace gtrader::positions
