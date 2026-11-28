#pragma once

#include <gtrader/execution_flow/active_source_prefix_cut_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <variant>
#include <vector>

namespace gtrader::execution_flow {

using HistoricalFactArchiveCutV1=std::array<std::uint64_t,4>;

struct HistoricalArchiveSourceInputV1 {
  const execution::ExecutionIngressJournal* ingress{};
  bool retired{};
  const execution::DurableCorrectionJournalV2* corrections{};
};

struct HistoricalArchiveSourceV1 {
  ActiveSourcePrefixCutV1 prefix;
  bool retired{};
};

using HistoricalArchiveValueV1=std::variant<
    execution::TradeReportV1,
    contracts::ExternalCancelConfirmedV1,
    execution::ExecutionCorrectionV2,
    runtime::EventEnvelopeV1>;

struct HistoricalArchiveFactV1 {
  std::size_t source_index{};
  std::uint64_t sequence{};
  HistoricalArchiveValueV1 value;
  // GTC2 device, inode and classified durable byte cut for corrections.
  std::array<std::uint64_t,3> correction_cut{};
};

// GHA1 is an immutable copy of complete classified Ingress source prefixes.
// It is not the combined Risk/Position baseline or authority for new events.
class HistoricalFactArchiveV1 {
  std::filesystem::path path_;
  HistoricalFactArchiveCutV1 self_{};
  std::filesystem::path registry_path_,manifest_path_;
  SourceRegistryCutV1 registry_cut_;
  std::pair<std::uint64_t,std::uint64_t> manifest_file_{};
  std::uint64_t manifest_generation_{};
  std::vector<HistoricalArchiveSourceV1> sources_;
  std::vector<HistoricalArchiveFactV1> facts_;

public:
  [[nodiscard]] static std::optional<HistoricalFactArchiveV1> publish(
      const std::filesystem::path& path,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& manifest,
      const std::vector<HistoricalArchiveSourceInputV1>& inputs,
      std::function<int(int)> before_sync={});
  [[nodiscard]] static std::optional<HistoricalFactArchiveV1> recover(
      const std::filesystem::path& path,
      std::optional<HistoricalFactArchiveCutV1> expected_cut={});
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] HistoricalFactArchiveCutV1 bound_cut() const noexcept {
    return self_;
  }
  [[nodiscard]] const SourceRegistryCutV1& registry_cut() const noexcept {
    return registry_cut_;
  }
  [[nodiscard]] const std::filesystem::path& registry_path() const noexcept {
    return registry_path_;
  }
  [[nodiscard]] const std::filesystem::path& manifest_path() const noexcept {
    return manifest_path_;
  }
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> manifest_file()
      const noexcept { return manifest_file_; }
  [[nodiscard]] std::uint64_t manifest_generation() const noexcept {
    return manifest_generation_;
  }
  [[nodiscard]] const std::vector<HistoricalArchiveSourceV1>& sources()
      const noexcept { return sources_; }
  [[nodiscard]] const std::vector<HistoricalArchiveFactV1>& facts()
      const noexcept { return facts_; }
  // Recheck only the already covered active prefixes. New suffix facts and
  // OMS/Risk/Position reconciliation require separate consumer validation.
  [[nodiscard]] bool verify_active_prefixes(
      const DurableIngressSourceRegistry& registry,
      const std::vector<const execution::ExecutionIngressJournal*>& active)
      const;
};

} // namespace gtrader::execution_flow
