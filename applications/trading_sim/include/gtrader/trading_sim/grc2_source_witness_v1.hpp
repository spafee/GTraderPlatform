#pragma once

#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <sys/stat.h>

namespace gtrader::trading_sim {

// The path is stable across restarts and is also the durable GRC1 retirement
// marker. A legacy writable GRC1 worker rejects it under the GRC1 file lock.
[[nodiscard]] std::filesystem::path grc2_source_witness_path_v1(
    const std::filesystem::path& grc1_path);

enum class Grc2SourceWitnessOpenModeV1 : std::uint8_t {
  CreateNew,RecoverExisting
};
enum class Grc2SourceWitnessStatusV1 : std::uint8_t {
  Ready,InvalidConfig,AlreadyExists,Missing,WriterBusy,Corrupt,
  BindingMismatch,IoError
};

// Canonical TRP1 runtime wire frame, including its event envelope.
using Grc2FillReportImageV1=std::array<std::uint8_t,157>;

struct Grc2FillIntentV1 {
  std::uint64_t sequence{},event_id{},oms_command_id{};
  bool operator==(const Grc2FillIntentV1&) const = default;
};

// Independent, append-only high-water evidence for classified GTW prefixes.
// The storage thread writes a cut before returning BusinessApplied to the
// owner. Recovery must validate the last witnessed prefix before activation.
class Grc2SourceWitnessV1 {
  std::filesystem::path path_;
  Grc2JournalBindingV1 binding_{};
  Grc2IngressCutV1 high_water_{};
  Grc2SourceWitnessStatusV1 status_{
      Grc2SourceWitnessStatusV1::InvalidConfig};
  std::uint64_t byte_cut_{};
  std::uint32_t prefix_crc_{};
  int descriptor_{-1};
  struct stat durable_file_{};
  std::optional<Grc2FillIntentV1> pending_fill_;
  std::optional<Grc2FillReportImageV1> pending_report_;
  [[nodiscard]] bool append_frame(std::span<const std::uint8_t> bytes) noexcept;
public:
  Grc2SourceWitnessV1(std::filesystem::path path,
      Grc2JournalBindingV1 binding,Grc2SourceWitnessOpenModeV1 mode);
  ~Grc2SourceWitnessV1();
  Grc2SourceWitnessV1(const Grc2SourceWitnessV1&)=delete;
  Grc2SourceWitnessV1& operator=(const Grc2SourceWitnessV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Grc2SourceWitnessStatusV1::Ready;
  }
  [[nodiscard]] Grc2SourceWitnessStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] std::optional<Grc2IngressCutV1> high_water() const noexcept {
    return healthy() ? std::optional{high_water_} : std::nullopt;
  }
  [[nodiscard]] std::optional<Grc2FillIntentV1> pending_fill() const noexcept {
    return pending_fill_;
  }
  [[nodiscard]] bool verifies_fill_intents(
      const std::function<bool(const Grc2FillIntentV1&)>& matches) const;
  [[nodiscard]] const std::optional<Grc2FillReportImageV1>& pending_fill_report() const noexcept {
    return pending_report_;
  }
  [[nodiscard]] bool prepare_fill(const Grc2FillIntentV1& intent,
      const Grc2FillReportImageV1& report) noexcept;
  [[nodiscard]] bool append(const Grc2IngressCutV1& cut) noexcept;
  // Check the named file against the descriptor state captured at its last
  // verified write or recovery. This is a storage-thread operation.
  [[nodiscard]] bool durable_state_current() const noexcept;
  [[nodiscard]] bool validates_durable_prefix() const noexcept;
};

} // namespace gtrader::trading_sim
