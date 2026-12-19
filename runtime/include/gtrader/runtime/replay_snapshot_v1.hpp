#pragma once

#include <gtrader/runtime/owner_replay_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace gtrader::runtime {

// In-memory, single-owner snapshots. Domain(inputs,state) constructs an
// isolated simulation without dispatching events. Domain::State and state()
// must cover all continuation data, including hidden timers and RNG state.
// State, Input and Observation must own their values and compare exactly.
// No bytes, pointers or callbacks supplied by a snapshot are deserialized.
template<class Input,class Observation,class Domain> class ReplaySnapshotSessionV1 {
  using Record=OwnerRecordV1<Input,Observation>;
  using State=typename Domain::State;
  const ReplayManifestV1 inputs_;
  const State initial_;
  const bool from_archive_{};
  OwnerReplayV1<Input,Observation> player_;
  std::optional<Domain> domain_;

  void initialize() {
    if (player_.error_) return;
    if (!inputs_.valid() || inputs_.experiment) {
      player_.error_={1,"inputs"};
      return;
    }
    domain_.emplace(inputs_,initial_);
    if (!(domain_->state()==initial_)) player_.error_={1,"initial"};
  }

  static bool same_record(const Record& a,const Record& b) {
    // The player has already checked version, scope, envelope and ordinal
    // on both runs. Compare the full logical values, never object padding.
    return a.scope==b.scope && a.version==b.version && a.ordinal==b.ordinal &&
        identity_of(a.event)==identity_of(b.event) &&
        a.event.producer_sequence==b.event.producer_sequence &&
        a.event.correlation_id==b.event.correlation_id &&
        a.event.causation_id==b.event.causation_id &&
        a.event.schema_version==b.event.schema_version &&
        a.source_ns==b.source_ns && a.owner_ns==b.owner_ns &&
        a.input==b.input && a.expected==b.expected;
  }

public:
  // Only a successful sequence of checked transitions can issue a snapshot.
  // Keep the typed prefix so verification does not require a domain codec.
  class Snapshot {
    friend class ReplaySnapshotSessionV1;
    ReplayManifestV1 inputs_;
    bool from_archive_;
    State initial_,state_;
    std::vector<Record> prefix_;
    explicit Snapshot(const ReplaySnapshotSessionV1& session)
        :inputs_(session.inputs_),from_archive_(session.from_archive_),
         initial_(session.initial_),state_(session.domain_->state()),
         prefix_(session.player_.rows_.begin(),
                 session.player_.rows_.begin()+session.player_.next_) {}
  public:
    [[nodiscard]] std::uint64_t ordinal() const noexcept { return prefix_.size(); }
  };

  // Exact sessions reject a mismatched or experimental archive before
  // constructing the isolated domain, including when resuming a snapshot.
  ReplaySnapshotSessionV1(ReplayManifestV1 inputs,State initial,
                          const ReplaySourceV1<Input,Observation>& source)
      :inputs_(inputs),initial_(std::move(initial)),from_archive_(true),player_(inputs,source) {
    initialize();
  }

  // Low-level rows have no archive provenance. Their snapshots are usable
  // only with other low-level sessions, even if the prefix is identical.
  ReplaySnapshotSessionV1(ReplayManifestV1 inputs,State initial,ReplayCutV1 cut,
                          std::span<const Record> rows)
      :inputs_(inputs),initial_(std::move(initial)),player_(inputs.scope,cut,rows) {
    initialize();
  }

  [[nodiscard]] std::optional<Snapshot> snapshot() const {
    if (player_.error_ || !player_.next_) return std::nullopt;
    return Snapshot(*this);
  }

  // Call once on a fresh session with an independent, one-based cut. The
  // player checked the entire new stream before this call, including every
  // cross-cut duplicate. Compare the prefix without applying it again.
  [[nodiscard]] bool resume_after(std::uint64_t ordinal,const Snapshot& saved) {
    if (player_.error_) return false;
    player_.error_={ordinal,"snapshot_cut"};
    if (player_.next_ || !ordinal || ordinal!=saved.ordinal() || ordinal>player_.rows_.size())
      return false;
    player_.error_.field="snapshot_inputs";
    if ((from_archive_ && !saved.from_archive_) ||
        inputs_!=saved.inputs_ || !(initial_==saved.initial_)) return false;
    for (std::size_t i=0;i<saved.prefix_.size();++i) {
      if (!same_record(player_.rows_[i],saved.prefix_[i])) {
        player_.error_={i+1,"snapshot_prefix"};
        return false;
      }
    }
    player_.error_.field="snapshot_state";
    const auto& last=player_.rows_[ordinal-1];
    domain_.emplace(inputs_,saved.state_);
    if (!(domain_->state()==saved.state_)) return false;
    const std::string_view field=domain_->compare(last.expected);
    if (!field.empty()) return false;
    player_.next_=ordinal;
    player_.now_=last.owner_ns;
    player_.error_={};
    return true;
  }

  [[nodiscard]] ReplayDifferenceV1 difference() const noexcept { return player_.difference(); }
  [[nodiscard]] bool complete() const noexcept { return player_.complete(); }
  [[nodiscard]] BusinessClockV1 clock() const noexcept { return player_.clock(); }
  [[nodiscard]] std::optional<State> state() const {
    if (player_.error_) return std::nullopt;
    return domain_->state();
  }
  bool step() { return !player_.error_ && player_.step(*domain_); }
  // Same elapsed-time origin as an uninterrupted replay, including pauses.
  void advance(std::uint64_t elapsed_ns,std::uint32_t speed=1) {
    if (!player_.error_) player_.advance(*domain_,elapsed_ns,speed);
  }
};

} // namespace gtrader::runtime
