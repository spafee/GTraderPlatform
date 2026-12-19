#pragma once

#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>

#include <string>

namespace gtrader::ems::detail {

// Serialized G2W4 commit authority. All comparisons include expected cluster,
// immutable creation revision, exact key version, state and writer token.
// Losing a reply poisons this instance. Never retry or clear an intent here.
class Gro2QuorumHeadV1 {
public:
  using Digest=std::array<std::uint8_t,32>;
  using Image=std::array<std::uint8_t,232>;
  using Transport=runtime::QuorumTxnTransportV1;
  using Word=std::uint64_t;
  enum class Change : std::uint8_t { Append=1, Rotate=2 };

  Gro2QuorumHeadV1(const Gro2QuorumConfigV1& config,const Digest& root,
                   std::unique_ptr<Transport> transport);
  Gro2QuorumHeadV1(const Gro2QuorumHeadV1&)=delete;
  Gro2QuorumHeadV1& operator=(const Gro2QuorumHeadV1&)=delete;
  [[nodiscard]] static bool valid(const Gro2QuorumConfigV1& config) noexcept;
  [[nodiscard]] static std::unique_ptr<Gro2QuorumHeadV1> loopback(
      const Gro2QuorumConfigV1& config,const Digest& root);
  // Fresh provisioning only. Reopen always requires this revision.
  [[nodiscard]] Word create(const Image& genesis) noexcept;
  [[nodiscard]] bool open(Word creation,const Image& expected,bool writer) noexcept;
  [[nodiscard]] bool current() noexcept;
  [[nodiscard]] bool prepare(Change change,std::span<const std::uint8_t> frame) noexcept;
  [[nodiscard]] bool commit(Change change,const Image& previous,const Image& next) noexcept;
  [[nodiscard]] bool fault(Word creation) noexcept;
  // Called only from the serialized worker after a failed local byte check.
  // Block future opens before waiting for the in-flight publisher. This
  // notice cannot invalidate an already accepted handoff.
  void block_reopen() noexcept;
  void quarantine() noexcept;
  [[nodiscard]] Word transactions() const noexcept { return transactions_; }

private:
  using Reply=runtime::QuorumTxnReplyV1;
  using Request=runtime::QuorumTxnRequestV1;
  Gro2QuorumConfigV1 config_;
  Digest root_;
  std::unique_ptr<Transport> transport_;
  std::string key_,state_;
  const pid_t owner_;
  Word creation_{},version_{},modified_{},revision_{},transactions_{};
  bool valid_{},writer_{},pending_{};
  Change change_{};
  using Phase=Gro2QuorumPhaseV1;
  std::optional<Reply> transact(const Request& request,Phase phase=Phase::Other);
  [[nodiscard]] bool check() const noexcept;
  [[nodiscard]] bool replace(std::string value);
  [[nodiscard]] bool matches(const Image& image) const noexcept;
};
} // namespace gtrader::ems::detail
