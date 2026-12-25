#pragma once

#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>

namespace gtrader::execution_projection {

// Offline downstream snapshot contract. No storage, retries or endpoints on
// the owner. Consumer storage and authentication are external responsibilities.
class MemorySettlementDeliveryV1 final {
  using Word=std::uint64_t;
  using Replay=MemoryBusinessGroupV1::Replay;
public:
  struct Key {
    Word consumer;
    runtime::ReplayScopeV1 scope;
    Word ordinal;
    bool operator==(const Key&) const=default;
  };
  enum class Status { Ready, Unknown, Confirmed, Rejected, Conflict, Forbidden };
  enum class Attempt { Submitted, Rejected, Conflict, Unknown };
  struct Receipt {
    Key key;
    std::vector<Word> committed;
  };
  struct Consumer {
    virtual ~Consumer()=default;
    // Atomically persist a full snapshot and its key, never additive fills.
    // Identical retries have no effect. Reject divergent or stale snapshots.
    // A null prior permits creation only. For an update compare both the
    // prior key and its entire committed payload in the same transaction.
    virtual Attempt submit(const Receipt& candidate,const Receipt* prior)=0;
    // Read committed consumer state only. Missing evidence is not rejection.
    virtual std::optional<Receipt> lookup(const Key&)=0;
  };

  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Word max_retained_payload_bytes=UINT64_MAX);
  // Exact historical evidence order, for independent lookup only.
  // Once confirmed this snapshot can anchor the next ordered delivery.
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare_legacy_lookup(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Word max_retained_payload_bytes=UINT64_MAX);
  [[nodiscard]] std::unique_ptr<MemorySettlementDeliveryV1> prepare_next(
      const Replay&,const std::filesystem::path& local,const Replay::Reconciliation&,
      std::span<FencedCounterV1* const>) const;
  MemorySettlementDeliveryV1(const MemorySettlementDeliveryV1&)=delete;
  [[nodiscard]] const Key& key() const noexcept { return candidate_->key; }
  // Logical receipt bytes only. The next delivery shares this receipt
  // and drops its predecessor. Replay and consumer storage are separate.
  [[nodiscard]] Word payload_bytes() const noexcept {
    return candidate_->committed.size()*sizeof(Word);
  }
  [[nodiscard]] Word retained_payload_bytes() const noexcept {
    return payload_bytes()+(prior_ ? prior_->committed.size()*sizeof(Word) : 0);
  }
  [[nodiscard]] Status status() const noexcept { return status_; }
  // On restart use resolve, never infer permission to post from a missing ACK.
  // Cold settlement worker only. Use the same independently retained
  // directory across restarts. An existing or uncertain marker blocks send.
  [[nodiscard]] Status submit_once(Consumer&,const std::filesystem::path& intent_root,
                                   runtime::JournalCommitIoV1 io={}) noexcept;
  [[nodiscard]] Status resolve(Consumer&) noexcept;
private:
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare_ordered(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Word max_retained_payload_bytes,Replay::HandoffOrder);
  MemorySettlementDeliveryV1(const Replay::JointHandoff&,Word max_bytes);
  Word max_bytes_;
  std::shared_ptr<Receipt> candidate_;
  std::shared_ptr<const Receipt> prior_;
  Replay::Prefix prefix_;
  Word version_;
  std::vector<Replay::Funding> funding_;
  Status status_{Status::Ready};
  bool busy_{};
};
}
