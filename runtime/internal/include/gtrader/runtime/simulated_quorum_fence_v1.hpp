#pragma once

#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <cstdint>
#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace gtrader::runtime {

// A typed subset of etcd v3 KV Txn. All keys and values are opaque bytes.
struct QuorumTxnCompareV1 {
  enum class Target { Version, CreateRevision, Value } target;
  std::string key;
  std::uint64_t number{};
  std::string value;
};

struct QuorumTxnOpV1 {
  enum class Kind { Put, Get } kind;
  std::string key;
  std::string value;
};

struct QuorumTxnRequestV1 {
  std::vector<QuorumTxnCompareV1> compares;
  std::vector<QuorumTxnOpV1> success;
  std::vector<QuorumTxnOpV1> failure;
};

struct QuorumTxnRecordV1 {
  std::string key,value;
  std::uint64_t version{},create_revision{},mod_revision{};
};

struct QuorumTxnOpResultV1 {
  QuorumTxnOpV1::Kind kind;
  std::optional<QuorumTxnRecordV1> record;
};

struct QuorumTxnReplyV1 {
  std::uint64_t cluster_id{},revision{};
  bool succeeded{};
  std::vector<QuorumTxnOpResultV1> results;
};

struct QuorumRangeRequestV1 {
  std::string begin,end;
  std::uint64_t revision{}; // Zero captures a fresh linearizable revision.
  std::uint64_t limit{};
};

struct QuorumRangeReplyV1 {
  std::uint64_t cluster_id{},revision{},count{};
  bool more{};
  std::vector<QuorumTxnRecordV1> records;
};

class QuorumTxnTransportV1 {
public:
  virtual ~QuorumTxnTransportV1()=default;
  [[nodiscard]] virtual std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request)=0;
  [[nodiscard]] virtual std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request)=0;
};

// Deterministic protocol backend; this is not a distributed authority.
class InMemoryQuorumTxnStoreV1 final : public QuorumTxnTransportV1 {
  std::mutex mutex_;
  const std::uint64_t cluster_id_;
  std::uint64_t revision_{};
  std::map<std::string,QuorumTxnRecordV1> records_;
  std::map<std::uint64_t,std::map<std::string,QuorumTxnRecordV1>> history_;
public:
  explicit InMemoryQuorumTxnStoreV1(std::uint64_t cluster_id)
      :cluster_id_(cluster_id) {}
  [[nodiscard]] std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override;
  [[nodiscard]] std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override;
  [[nodiscard]] bool erase_for_test(std::string_view key);
};

// The caller must persist this witness before using it after a restart.
struct SimulatedQuorumIdentityV1 {
  SimulatedFenceScopeV1 scope;
  std::string namespace_id;
  std::uint64_t cluster_id{},genesis_nonce{};
  std::uint64_t genesis_create_revision{},highest_revision{};
  std::uint64_t highest_receiver_term{},highest_writer_term{};
  std::uint64_t highest_effect_count{};
  std::array<std::uint8_t,32> highest_effect_digest{};
};

// Offline effect authority. Every decision goes through one Txn transport.
class SimulatedQuorumFenceV1 {
public:
  using Persist=std::function<bool(const SimulatedQuorumIdentityV1&)>;
private:
  QuorumTxnTransportV1& transport_;
  Persist persist_;
  SimulatedFenceScopeV1 scope_;
  std::string namespace_id_,prefix_,genesis_;
  std::uint64_t genesis_nonce_{};
  std::uint64_t cluster_id_{},genesis_create_revision_{},observed_revision_{};
  std::uint64_t observed_receiver_term_{},observed_writer_term_{};
  std::uint64_t observed_effect_count_{};
  std::array<std::uint8_t,32> observed_effect_digest_{};
  // Rebuilt only from a verified cold cut, then updated on successful writes.
  std::unordered_set<std::uint64_t> effect_ids_;
  bool effect_index_ready_{true};
  std::uint64_t prepared_receiver_term_{},prepared_receiver_id_{};
  bool healthy_{true};

  [[nodiscard]] bool accept(const QuorumTxnReplyV1& reply);
  [[nodiscard]] bool persist_identity();
  [[nodiscard]] bool reconcile_initialization();
  [[nodiscard]] std::optional<std::vector<QuorumTxnRecordV1>> read_state();
  [[nodiscard]] std::optional<QuorumTxnRecordV1> read_effect_head();
  [[nodiscard]] std::optional<SimulatedFenceTokenV1> grant_receiver_or_writer(
      bool receiver,std::uint64_t expected_term,std::uint64_t id,
      std::uint64_t request_id);
public:
  SimulatedQuorumFenceV1(QuorumTxnTransportV1& transport,
      SimulatedFenceScopeV1 scope,std::string_view namespace_id,
      std::uint64_t cluster_id,std::uint64_t genesis_nonce,
      Persist persist={});
  SimulatedQuorumFenceV1(QuorumTxnTransportV1& transport,
      const SimulatedQuorumIdentityV1& identity,Persist persist={});
  [[nodiscard]] bool initialize();
  [[nodiscard]] bool recover();
  [[nodiscard]] std::optional<SimulatedQuorumIdentityV1> identity() const;
  [[nodiscard]] std::optional<SimulatedFenceTokenV1> grant_receiver(
      std::uint64_t expected_term,std::uint64_t receiver_id,
      std::uint64_t request_id);
  [[nodiscard]] std::optional<SimulatedWriterFenceTokenV1> grant_writer(
      std::uint64_t expected_term,std::uint64_t writer_id,
      std::uint64_t request_id);
  [[nodiscard]] SimulatedFenceSubmitV1 submit(
      const SimulatedFenceTokenV1& receiver,
      const SimulatedWriterFenceTokenV1& writer,
      std::uint64_t operation_id,std::string_view payload);
  [[nodiscard]] std::optional<std::vector<QuorumTxnRecordV1>> effect_snapshot(
      std::uint64_t page_limit=64,std::uint64_t max_effects=4096);
};

} // namespace gtrader::runtime
