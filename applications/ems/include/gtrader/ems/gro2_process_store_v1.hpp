#pragma once

#include <gtrader/ems/gro2_wal_v1.hpp>

namespace gtrader::ems {

// Opt in only in a host whose main dispatches --gro2-storage-child-v1
// before initializing other services. The private channel is local to this
// executable. Never use a helper selected by a receipt or environment variable.
void enable_gro2_storage_host_v1() noexcept;
[[nodiscard]] int run_gro2_storage_child_v1() noexcept;

// Serialized offline storage client for a witnessed, packed GRO2 manifest.
// The child owns the actual writer. The supervisor retains the manifest lock
// until destruction, even after a lost reply. No automatic retry or fallback.
class Gro2ProcessStoreV1 {
  struct Client;
  std::unique_ptr<Client> client_;
public:
  Gro2ProcessStoreV1(const Gro2WriterRetirementV1& retirement,
                     const Gro2ContinuationManifestReceiptV1& receipt,bool parallel_history=false);
  ~Gro2ProcessStoreV1();
  Gro2ProcessStoreV1(const Gro2ProcessStoreV1&)=delete;
  Gro2ProcessStoreV1& operator=(const Gro2ProcessStoreV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] bool retained() const noexcept;
  // Only a final guard under the publication fence after a fresh Plan reply.
  // A disconnected or expired audit denies handoff. This grants no authority.
  [[nodiscard]] bool publication_current() const noexcept;
  // Negative guard at the end of one uninterrupted G2W4 or G2W5 response.
  // Cannot replace the response, authorize an operation or span a pause.
  [[nodiscard]] bool completion_link_current() const noexcept;
  [[nodiscard]] std::size_t generation() const noexcept;
  [[nodiscard]] pid_t process_id() const noexcept;
  [[nodiscard]] bool rotate();
  [[nodiscard]] Gro2ReadyStatusV1 append_ready(const Gro2RecordV1& ready);
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown_if_ready(const Gro2RecordV1& expected);
  [[nodiscard]] Gro2PlanStatusV1 read_plan(std::uint64_t id,Gro2RecordV1& ready) const;
  // Reports the scope of this exact read. Active requires a fully checked
  // quorum-bound Ready and, for Unknown, its later frame in the same active
  // segment. This does not select or imply tiered archive verification.
  [[nodiscard]] Gro2PlanStatusV1 read_plan_with_location(std::uint64_t id,
      Gro2RecordV1& ready,bool& active) const;
  // True only for a validated quorum-bound Unknown with both frames in the
  // selected active segment. This describes this read, never a future one.
  [[nodiscard]] Gro2PlanStatusV1 read_plan(std::uint64_t id,Gro2RecordV1& ready,
                                           bool& active_unknown) const;
  [[nodiscard]] std::optional<Gro2RecordV1> ready(std::uint64_t id) const;
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t id) const;
  [[nodiscard]] std::optional<bool> has_ready_version(std::uint16_t version) const;
  [[nodiscard]] std::optional<Gro2UnknownEvidenceV1> capture_unknown(std::uint64_t id) const;
};
} // namespace gtrader::ems
