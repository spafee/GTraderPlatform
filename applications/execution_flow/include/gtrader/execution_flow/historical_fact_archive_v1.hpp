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
  const execution::DurableCorrectionJournalV2* corrections{};
};

struct HistoricalArchiveSourceV1 {
  ActiveSourcePrefixCutV1 prefix;
  // Captured at publication; enables stat-only verification of retired WAL.
  std::array<std::uint64_t,4> wal_times{};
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
  std::filesystem::path correction_path;
  std::uint32_t correction_crc32{};
  // V3 attests the verified V9 reservation at publication.
  std::uint64_t reconciled_reservation_id{};
};

// GHA1 copies complete classified Ingress source prefixes. Frame version 2
// binds each WAL's mtime and ctime for stat-only retired-source checks.
// Version 3 also records the verified reservation for V9 trades;
// version 1 remains readable for origin verification only. It does not
// declare a source retired: GHB1's verified lineage must bind that role and
// terminal cut. It is not a Risk/Position baseline or authority for new events.
class HistoricalFactArchiveV1 {
  std::filesystem::path path_;
  HistoricalFactArchiveCutV1 self_{};
  std::uint16_t format_version_{};
  std::filesystem::path registry_path_,manifest_path_;
  SourceRegistryCutV1 registry_cut_;
  std::pair<std::uint64_t,std::uint64_t> manifest_file_{};
  std::uint64_t manifest_generation_{};
  std::vector<HistoricalArchiveSourceV1> sources_;
  std::vector<HistoricalArchiveFactV1> facts_;

public:
  [[nodiscard]] static constexpr bool supports_retired_metadata(
      std::uint16_t version) noexcept {
    return version==2 || version==3;
  }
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
  [[nodiscard]] std::uint16_t format_version() const noexcept {
    return format_version_;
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
  // Recheck one covered source. A caller uses verified lineage to decide
  // which sources may be omitted from a current read. New publication
  // requires an archived reservation for every covered V9 fact.
  [[nodiscard]] bool verify_source_prefix(
      const DurableIngressSourceRegistry& registry,
      std::size_t source_index,
      const execution::ExecutionIngressJournal& source,
      bool require_v9_attestations=false) const;
};

} // namespace gtrader::execution_flow
