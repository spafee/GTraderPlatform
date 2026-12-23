#pragma once

#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>

#include <string>

namespace gtrader::ems::detail {

// Serialized G2W4 commit authority. All comparisons include expected cluster,
// immutable creation revision, exact key version, state and writer token.
// Losing a reply poisons this instance. Never retry or clear an intent here.
class Gro2QuorumHeadV1 {
  friend class Gro2ReservedAppendV1;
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
  [[nodiscard]] bool prepared_append(const Image& previous) const noexcept {
    return check() && writer_ && !config_.archive_window_ms && pending_ &&
           change_==Change::Append && matches(previous);
  }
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

// Offline G2W6 experiment. Only the full-verification worker may serve it.
// The reservation records the only permitted successor before local I/O.
// A fresh opener also needs the independent receipt released after readback.
class Gro2ReservedAppendV1 final {
  using Head=Gro2QuorumHeadV1;
  using Word=Head::Word;
  using Digest=Head::Digest;
  using Image=Head::Image;
  friend class ::gtrader::ems::Gro2StorageWitnessV1;
  Head head_;
  [[nodiscard]] bool reserve_bound(const Image& previous,std::span<const std::uint8_t> frame,
                                   const Image& next) noexcept;
  enum class Stage { Closed, Idle, Reserved, Released, Rotating };
  Stage stage_{Stage::Closed};
  bool pending_append() const noexcept { return stage_==Stage::Reserved && head_.check(); }
  Digest receipt_{};
  bool reject() noexcept { head_.valid_=false; return false; }
public:
  Gro2ReservedAppendV1(const Gro2QuorumConfigV1&,const Digest&,std::unique_ptr<Head::Transport>);
  [[nodiscard]] static std::unique_ptr<Gro2ReservedAppendV1> loopback(
      const Gro2QuorumConfigV1&,const Digest&);
  [[nodiscard]] Word transactions() const noexcept { return head_.transactions(); }
  void block_reopen() noexcept { head_.block_reopen(); }
  void quarantine() noexcept { head_.quarantine(); }
  [[nodiscard]] Word create(const Image& genesis) noexcept { return head_.create(genesis); }
  [[nodiscard]] bool open(Word creation,const Image&,const Digest& receipt,bool writer) noexcept;
  [[nodiscard]] bool current() noexcept { return stage_==Stage::Idle && head_.current(); }
  [[nodiscard]] bool reserve(const Image& previous,std::span<const std::uint8_t> proposed,
                             const Image& next) noexcept;
  // Caller must supply the independently read durable image. Until confirm
  // checks the persisted receipt and a fresh head, this instance cannot serve.
  [[nodiscard]] std::optional<Digest> release(const Image& durable) noexcept;
  [[nodiscard]] bool confirm(const Digest& readback) noexcept;
  [[nodiscard]] bool prepare_rotation(const Image& previous) noexcept;
  [[nodiscard]] bool commit_rotation(const Image& previous,const Image& next) noexcept;
  [[nodiscard]] bool fault(Word creation) noexcept { return head_.fault(creation); }
};
} // namespace gtrader::ems::detail
