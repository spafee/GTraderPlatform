#pragma once

#include <gtrader/execution_flow/historical_fact_archive_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

enum class RetiredWalAccessV1 : std::uint8_t {
  // Publication and origin verification recheck retained WAL bytes.
  FullPrefix, MetadataOnly
};

struct BoundLineageFileV1 {
  std::filesystem::path path;
  std::array<std::uint64_t,4> cut{};
};

// Immutable role claim only. Current source and business evidence must be
// checked separately before this can authorize omitting an Ingress WAL.
struct RetiredRoleFrameV1 {
  execution::IngressStreamV1 retired_stream{};
  std::uint64_t terminal_sequence{};
  std::size_t source_index{};
  std::filesystem::path path;
  std::uint64_t device{},inode{};
};

// Pure, offline proof of the retired role and terminal sequence. The proof
// reads immutable lineage frames and active source bytes. MetadataOnly uses
// the sealed archive's old CRC and checks the retained WAL's named identity
// and size without opening it. Neither mode replays retired Ingress records.
class RetiredLineageProofV1 {
  execution::IngressStreamV1 retired_{};
  std::uint64_t terminal_sequence_{};
  std::size_t archive_source_index_{};
  std::array<std::uint64_t,4> transition_cut_{};
  std::array<std::uint64_t,4> history_cut_{};
  std::array<std::uint64_t,4> current_cut_{};
  std::filesystem::path transition_path_,history_path_,current_path_;
  std::filesystem::path archive_path_;
  std::array<std::uint64_t,4> archive_cut_{};
  std::vector<ActiveSourcePrefixCutV1> covered_;

public:
  [[nodiscard]] static std::optional<RetiredRoleFrameV1> inspect_immutable(
      const std::array<BoundLineageFileV1,3>& lineage,
      const std::vector<ActiveSourcePrefixCutV1>& covered);
  [[nodiscard]] static std::optional<RetiredLineageProofV1> recover(
      const std::filesystem::path& transition_path,
      const std::filesystem::path& history_path,
      const std::filesystem::path& current_path,
      const HistoricalFactArchiveV1& archive,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& current_manifest,
      std::optional<std::array<std::uint64_t,4>> expected_current_cut={},
      std::function<void()> before_final_check={},
      RetiredWalAccessV1 retired_wal_access=RetiredWalAccessV1::FullPrefix);
  [[nodiscard]] execution::IngressStreamV1 retired_stream() const noexcept {
    return retired_;
  }
  [[nodiscard]] std::uint64_t terminal_sequence() const noexcept {
    return terminal_sequence_;
  }
  [[nodiscard]] std::size_t archive_source_index() const noexcept {
    return archive_source_index_;
  }
  [[nodiscard]] std::array<std::uint64_t,4> transition_cut() const noexcept {
    return transition_cut_;
  }
  [[nodiscard]] std::array<std::uint64_t,4> history_cut() const noexcept {
    return history_cut_;
  }
  [[nodiscard]] std::array<std::uint64_t,4> current_cut() const noexcept {
    return current_cut_;
  }
  [[nodiscard]] const std::filesystem::path& transition_path() const noexcept {
    return transition_path_;
  }
  [[nodiscard]] const std::filesystem::path& history_path() const noexcept {
    return history_path_;
  }
  [[nodiscard]] const std::filesystem::path& current_path() const noexcept {
    return current_path_;
  }
  [[nodiscard]] const std::filesystem::path& archive_path() const noexcept {
    return archive_path_;
  }
  [[nodiscard]] std::array<std::uint64_t,4> archive_cut() const noexcept {
    return archive_cut_;
  }
  [[nodiscard]] const std::vector<ActiveSourcePrefixCutV1>& covered_cuts()
      const noexcept { return covered_; }
};

} // namespace gtrader::execution_flow
