#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <array>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::execution_flow {

// Immutable offline generation. GTM3 successors bind a predecessor; source
// retirement still requires a separate barrier protocol.
class DurableSourceManifestV1 {
  struct LineageFile {
    std::filesystem::path path;
    std::uint64_t device{};
    std::uint64_t inode{};
    std::uint64_t generation{};
    std::uint32_t checksum{};
  };
  std::filesystem::path path_;
  std::uint64_t device_{};
  std::uint64_t inode_{};
  std::uint64_t generation_{};
  std::uint32_t checksum_{};
  std::uint64_t frame_size_{};
  std::uint32_t frame_crc_{};
  std::optional<std::array<std::uint64_t,4>> predecessor_frame_;
  std::vector<execution::IngressStreamV1> required_;
  std::vector<std::pair<std::uint64_t,std::uint64_t>> file_identities_;
  std::vector<LineageFile> lineage_;
  bool healthy_{};

  [[nodiscard]] static std::optional<DurableSourceManifestV1>
  publish_generation(const std::filesystem::path& path,
                     std::uint64_t generation,
                     const DurableIngressSourceRegistry& registry,
                     const std::vector<execution::IngressStreamV1>& required,
                     std::optional<std::array<std::uint64_t,4>> predecessor);
  [[nodiscard]] bool matches_registered_subset(
      const DurableIngressSourceRegistry& registry,
      bool require_exact_membership=false) const;
  [[nodiscard]] bool permits_addition(
      std::uint64_t next_generation,
      const DurableIngressSourceRegistry& registry) const;

public:
  [[nodiscard]] static std::optional<DurableSourceManifestV1> publish(
      const std::filesystem::path& path, std::uint64_t generation,
      const DurableIngressSourceRegistry& registry,
      const std::vector<execution::IngressStreamV1>& required);
  [[nodiscard]] static std::optional<DurableSourceManifestV1> recover(
      const std::filesystem::path& path);
  [[nodiscard]] static std::optional<DurableSourceManifestV1> publish_next(
      const std::filesystem::path& path, std::uint64_t generation,
      const DurableIngressSourceRegistry& registry,
      const std::vector<execution::IngressStreamV1>& required,
      const DurableSourceManifestV1& predecessor);
  [[nodiscard]] static std::optional<DurableSourceManifestV1> recover_next(
      const std::filesystem::path& path,
      const DurableSourceManifestV1& predecessor,
      const DurableIngressSourceRegistry& registry);
  // Rebuild an older validated GTM3 lineage after later registrations.
  // The result is historical prefix evidence, never a current subscription.
  [[nodiscard]] static std::optional<DurableSourceManifestV1>
  recover_next_prefix(const std::filesystem::path& path,
      const DurableSourceManifestV1& predecessor,
      const DurableIngressSourceRegistry& registry);
  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::uint64_t generation() const noexcept {
    return generation_;
  }
  [[nodiscard]] std::uint32_t checksum() const noexcept {
    return checksum_;
  }
  // Full frame fingerprint from the immutable recovered manifest.
  [[nodiscard]] std::array<std::uint64_t,4> fingerprint() const noexcept {
    return {device_,inode_,frame_size_,frame_crc_};
  }
  [[nodiscard]] std::pair<std::uint64_t,std::uint64_t> file_identity()
      const noexcept { return {device_,inode_}; }
  [[nodiscard]] const std::vector<execution::IngressStreamV1>& required()
      const noexcept { return required_; }
  [[nodiscard]] bool matches(const DurableIngressSourceRegistry& registry)
      const;
  // True only for an object recovered through its validated GTM3 lineage.
  [[nodiscard]] bool contains_ancestor(
      const DurableSourceManifestV1& ancestor) const;
  // Historical generation check: all of this manifest's registered sources
  // remain present with the same identities, while later additions may exist.
  [[nodiscard]] bool validates_registered_prefix(
      const DurableIngressSourceRegistry& registry) const {
    return matches_registered_subset(registry);
  }
};

// A complete, locked local source set for one manifest generation. The caller
// retains the journals until its business snapshot or recovery scan finishes.
struct ManifestSourceSubscriptionV1 {
  std::uint64_t generation{};
  std::pair<std::uint64_t,std::uint64_t> manifest_file{};
  OpenedIngressSourcesV1 sources;
};

[[nodiscard]] std::optional<ManifestSourceSubscriptionV1>
open_manifest_sources(const DurableSourceManifestV1& manifest,
                      const DurableIngressSourceRegistry& registry,
                      execution::IngressReconciliationVerifierV1
                          reconciliation_verifier={},
                      std::function<bool(const execution::TradeReportV1&)>
                          recovery_admission={});

} // namespace gtrader::execution_flow
