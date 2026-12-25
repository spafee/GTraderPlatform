#pragma once

#include <gtrader/execution_projection/memory_business_group_v1.hpp>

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
    virtual Attempt submit(const Key&,std::span<const Word>)=0;
    // Read committed consumer state only. Missing evidence is not rejection.
    virtual std::optional<Receipt> lookup(const Key&)=0;
  };

  [[nodiscard]] static std::unique_ptr<MemorySettlementDeliveryV1> prepare(
      const Replay&,Word consumer,Word version,const std::filesystem::path& local,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>);
  MemorySettlementDeliveryV1(const MemorySettlementDeliveryV1&)=delete;
  [[nodiscard]] const Key& key() const noexcept { return key_; }
  [[nodiscard]] Status status() const noexcept { return status_; }
  // On restart use resolve, never infer permission to post from a missing ACK.
  [[nodiscard]] Status submit_once(Consumer&) noexcept;
  [[nodiscard]] Status resolve(Consumer&) noexcept;
private:
  explicit MemorySettlementDeliveryV1(const Replay::JointHandoff&);
  Key key_;
  std::vector<Word> payload_;
  Status status_{Status::Ready};
  bool busy_{};
};
}
