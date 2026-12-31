#pragma once

#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <functional>

namespace gtrader::execution_projection {

// Offline downstream snapshot contract. No storage, retries or endpoints on
// the owner. Consumer storage and authentication are external responsibilities.
class MemorySettlementDeliveryV1 final {
  friend class ContinuousTradingV1;
  // Private cold preparation only. No public accessor for an undelivered snapshot.
  friend class OfflineReceiptImageV1;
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

  // Trusted independent published tip, not derived from the local replay.
  // Return no seal when the source is unavailable or has an unresolved gap.
  using Latest=std::function<std::optional<runtime::ReplaySealV1>()>;
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare_current(
      const Replay&,Word consumer,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Latest,const Replay::BudgetPool&,Word max_payload_bytes,
      const MemorySettlementDeliveryV1* previous=nullptr);
  // Rebuild the exact historical format 2 receipt for lookup only.
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare_lookup(
      const Replay&,Word consumer,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      const Replay::BudgetPool&,Word max_payload_bytes);
  [[nodiscard]] const Replay::Projection* projection() const noexcept { return projection_.get(); }
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Word max_retained_payload_bytes=UINT64_MAX,Latest latest={});
  // Exact historical evidence order, for independent lookup only.
  // Once confirmed this snapshot can anchor the next ordered delivery.
  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare_legacy_lookup(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      Word max_retained_payload_bytes=UINT64_MAX);
  [[nodiscard]] std::unique_ptr<MemorySettlementDeliveryV1> prepare_next(
      const Replay&,const std::filesystem::path& local,const Replay::Reconciliation&,
      std::span<FencedCounterV1* const>,Latest latest={}) const;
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
  MemorySettlementDeliveryV1(const Replay::JointHandoff&,Word max_bytes,
      const Replay::Projection* projection=nullptr);
  bool continues(const Replay&,const Replay::Reconciliation&) const;
  bool current() const noexcept;
  std::shared_ptr<const void> reservation_,prior_reservation_;
  std::unique_ptr<const Replay::Projection> projection_;
  runtime::ReplaySealV1 origin_;
  Latest latest_;
  static std::unique_ptr<MemorySettlementDeliveryV1> projected(
      const Replay&,Word,const std::filesystem::path&,const Replay::Reconciliation&,
      std::span<FencedCounterV1* const>,Latest,const Replay::BudgetPool&,Word,
      const MemorySettlementDeliveryV1*);
  Word max_bytes_;
  std::shared_ptr<Receipt> candidate_;
  std::shared_ptr<const Receipt> prior_;
  Replay::Prefix prefix_;
  Word version_;
  std::vector<Replay::Funding> funding_;
  Status status_{Status::Ready};
  bool busy_{},inspection_only_{};
};
}
