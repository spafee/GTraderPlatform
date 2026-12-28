#pragma once

#include <gtrader/contracts/execution_correction_v2.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

namespace gtrader::execution {

struct ExecutionTargetKeyV2 {
  std::uint64_t tenant_id{};
  std::uint64_t venue_id{};
  std::uint64_t venue_session_id{};
  std::uint64_t execution_id{};
  auto tie() const noexcept {
    return std::tie(tenant_id,venue_id,venue_session_id,execution_id);
  }
  bool operator<(const ExecutionTargetKeyV2& other) const noexcept {
    return tie()<other.tie();
  }
};

struct SourceEventKeyV2 {
  std::uint64_t tenant_id{};
  std::uint64_t producer_id{};
  std::uint64_t partition_key{};
  std::uint64_t epoch{};
  std::uint64_t event_id{};
  auto tie() const noexcept {
    return std::tie(tenant_id,producer_id,partition_key,epoch,event_id);
  }
  bool operator<(const SourceEventKeyV2& other) const noexcept {
    return tie()<other.tie();
  }
};

enum class CorrectionKindV2 : std::uint8_t { Reverse, Replace };
enum class CorrectionStatusV2 : std::uint8_t {
  Applied, DurableCommitted, Replay, Invalid, IoError, IdentityConflict, MissingTarget,
  MissingPredecessor, Fork
};

struct ExecutionCorrectionV2 {
  std::uint64_t source_event_id{};
  std::uint64_t tenant_id{};
  std::uint64_t venue_id{};
  std::uint64_t producer_id{};
  std::uint64_t source_epoch{};
  std::uint64_t producer_sequence{};
  std::uint64_t correction_id{};
  std::uint64_t target_source_event_id{};
  ExecutionTargetKeyV2 target{};
  std::uint64_t predecessor_revision{};
  std::uint64_t revision{};
  CorrectionKindV2 kind{CorrectionKindV2::Reverse};
  SourceEventKeyV2 source_key{};
  SourceEventKeyV2 target_source_key{};
  std::optional<contracts::ReplacementTradeV2> replacement{};
  auto tie() const noexcept {
    return std::tie(source_event_id,tenant_id,venue_id,producer_id,
                    source_epoch,producer_sequence,correction_id,
                    target_source_event_id,target.tenant_id,target.venue_id,
                    target.venue_session_id,target.execution_id,
                    predecessor_revision,revision,kind,
                    source_key.tenant_id,source_key.producer_id,
                    source_key.partition_key,source_key.epoch,
                    source_key.event_id,target_source_key.tenant_id,
                    target_source_key.producer_id,
                    target_source_key.partition_key,target_source_key.epoch,
                    target_source_key.event_id,replacement);
  }
};

// Logical chain validator only. Durability and OMS application are separate.
class ExecutionCorrectionLedgerV2 {
  struct Chain {
    std::uint64_t revision{};
    std::uint64_t effective_lots{};
    SourceEventKeyV2 original_source{};
  };
  std::map<ExecutionTargetKeyV2,Chain> chains_;
  std::map<SourceEventKeyV2,ExecutionTargetKeyV2> original_sources_;
  using CorrectionKey=std::tuple<std::uint64_t,std::uint64_t,
                                 std::uint64_t,std::uint64_t>;
  std::map<CorrectionKey,ExecutionCorrectionV2> corrections_;
  std::map<SourceEventKeyV2,CorrectionKey> source_events_;

public:
  static bool valid_event(const ExecutionCorrectionV2& event) noexcept {
    return valid_revision(event,false);
  }
  // Additional replacement revisions are only for an independently approved
  // cold settlement chain. Online ledgers retain their original policy.
  static bool valid_revision(const ExecutionCorrectionV2& event,bool history) noexcept {
    return event.source_event_id && event.tenant_id && event.venue_id &&
        event.producer_id && event.source_epoch && event.producer_sequence &&
        event.correction_id && event.target_source_event_id &&
        event.target.tenant_id==event.tenant_id &&
        event.target.venue_id==event.venue_id &&
        event.source_key.tenant_id==event.tenant_id &&
        event.source_key.producer_id==event.producer_id &&
        event.source_key.epoch==event.source_epoch &&
        event.source_key.event_id==event.source_event_id &&
        event.source_key.partition_key &&
        event.target_source_key.tenant_id==event.tenant_id &&
        event.target_source_key.event_id==event.target_source_event_id &&
        ((event.kind==CorrectionKindV2::Reverse && !event.replacement) ||
         (event.kind==CorrectionKindV2::Replace && event.replacement &&
          (history || (event.predecessor_revision==0 && event.revision==1)) &&
          event.replacement->account_id &&
          event.replacement->instrument_id &&
          (event.replacement->side==contracts::Side::Buy ||
           event.replacement->side==contracts::Side::Sell) &&
          event.replacement->order_id &&
          event.replacement->order_revision &&
          event.replacement->quantity_lots &&
          event.replacement->price_ticks>0)) &&
        event.predecessor_revision!=UINT64_MAX &&
        event.revision==event.predecessor_revision+1;
  }
  CorrectionStatusV2 append_original(const ExecutionTargetKeyV2& target,
                                     std::uint64_t lots,
                                     const SourceEventKeyV2& source) {
    if (!target.tenant_id || !target.venue_id || !target.venue_session_id ||
        !target.execution_id || !lots ||
        source.tenant_id!=target.tenant_id || !source.producer_id ||
        !source.partition_key || !source.epoch || !source.event_id)
      return CorrectionStatusV2::Invalid;
    if (chains_.count(target) || original_sources_.count(source) ||
        source_events_.count(source))
      return CorrectionStatusV2::IdentityConflict;
    chains_.emplace(target,Chain{0,lots,source});
    original_sources_.emplace(source,target);
    return CorrectionStatusV2::Applied;
  }
  CorrectionStatusV2 apply(const ExecutionCorrectionV2& event) {
    const CorrectionKey key{event.tenant_id,event.venue_id,
                            event.target.venue_session_id,event.correction_id};
    if (const auto prior=corrections_.find(key);
        prior!=corrections_.end())
      return prior->second.tie()==event.tie()
          ? CorrectionStatusV2::Replay : CorrectionStatusV2::IdentityConflict;
    if (source_events_.count(event.source_key) ||
        original_sources_.count(event.source_key))
      return CorrectionStatusV2::IdentityConflict;
    if (!valid_event(event))
      return CorrectionStatusV2::Invalid;
    const auto chain=chains_.find(event.target);
    if (chain==chains_.end()) return CorrectionStatusV2::MissingTarget;
    if (chain->second.original_source.tie()!=event.target_source_key.tie())
      return CorrectionStatusV2::IdentityConflict;
    if (chain->second.revision!=event.predecessor_revision)
      return chain->second.revision>event.predecessor_revision
          ? CorrectionStatusV2::Fork : CorrectionStatusV2::MissingPredecessor;
    chain->second.revision=event.revision;
    chain->second.effective_lots=event.kind==CorrectionKindV2::Reverse
        ? 0 : event.replacement->quantity_lots;
    corrections_.emplace(key,event);
    source_events_.emplace(event.source_key,key);
    return CorrectionStatusV2::Applied;
  }
  std::optional<std::uint64_t> effective_lots(
      const ExecutionTargetKeyV2& target) const {
    const auto found=chains_.find(target);
    if (found==chains_.end()) return std::nullopt;
    return found->second.effective_lots;
  }
};

} // namespace gtrader::execution
