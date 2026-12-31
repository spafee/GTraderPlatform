#pragma once
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <gtrader/execution_projection/offline_order_v1.hpp>

namespace gtrader::execution_projection::counter {

// Independent per-binding row budgets, renewed only by a new segment.
// A zero setting preserves the original defaults. Neither pool can borrow
// space from working orders or from the ledger reserved for executions.
struct CounterHistoryBudgetV1 {
  // Pending, Working, CancelPending and Cancelled have distinct ExecIDs.
  static constexpr std::size_t order_statuses=4;
  std::size_t amendments{},fix_statuses{};
  std::optional<CounterHistoryBudgetV1> resolve(Vendor vendor,std::size_t orders,
                                                std::size_t executions) const noexcept;
  CounterHistoryBudgetV1 checked(Vendor vendor,std::size_t orders,std::size_t executions) const {
    const auto value=resolve(vendor,orders,executions);
    if (!value) throw std::length_error("counter history budget");
    return *value;
  }
};

// One append-only table per enabled binding. Only its single owner writes.
// A fill keeps the index of the version under which it was first booked.
// Index zero denotes the immutable original submission.
class CounterAmendBookV1 final {
  friend struct CounterHistoryBudgetV1;
  template<class> friend class ContinuousCounterV1;
  template<class> friend class OfflineGatewayV1;
  struct Entry {
    Amend command{};
    Id previous;
    std::size_t slot{};
    std::optional<AmendReport> pending,answer;
    bool uncertain{};
  };
  struct Cursor {
    U version{},pending{};
  };
  static auto key(const Id& ref) { return offline::native_id_key<7>(ref.view()); }
  std::size_t outstanding_{},pending_statuses_{};
  std::vector<Cursor> cursors_;
  std::vector<Entry> history_;
  runtime::FixedIndexV1<1> requests_;
  runtime::FixedIndexV1<7> aliases_;
  runtime::FixedIndexV1<11> systems_;
  bool reserved_key(const runtime::FixedIndexV1<7>::Key& k) const {
    return aliases_.find(k).has_value();
  }
public:
  CounterAmendBookV1(std::size_t orders,std::size_t changes)
      :cursors_(orders),history_(changes),requests_(history_.size()),aliases_(history_.size()),
       systems_(history_.size()) {}
  std::size_t outstanding() const noexcept { return outstanding_; }
  std::size_t pending_statuses() const noexcept { return pending_statuses_; }
  std::size_t remaining() const noexcept { return history_.size()-requests_.size(); }
  // Only unissued storage and index metadata. No pending input or
  // working order is consulted before the command is published.
  void warm_writer() noexcept {
    if (!room()) return;
    requests_.warm_next();
    aliases_.warm_next();
    // The next append-only row is already constructed. Touch both ends
    // during idle polls, even when the entry straddles a page boundary.
    const auto& next=history_[requests_.size()];
    (void)*static_cast<const volatile U*>(&next.command.id);
    (void)*static_cast<const volatile bool*>(&next.uncertain);
#if defined(__GNUC__) || defined(__clang__)
    const auto* start=reinterpret_cast<const unsigned char*>(&next);
    for (std::size_t i=0;i<sizeof(Entry);i+=64) __builtin_prefetch(start+i,1);
#endif
  }
  bool room() const { return requests_.size()<history_.size(); }
  U version(std::size_t n) const { return cursors_[n].version; }
  U revision(std::size_t n) const {
    return version(n) ? history_[version(n)-1].command.revision+1 : 1;
  }
  const Amend& terms(U version) const { return history_[version-1].command; }
  const Amend* request(U id) const {
    auto i=requests_.find({id});
    return i ? &history_[*i].command : nullptr;
  }
  U pending(std::size_t n) const {
    auto index=cursors_[n].pending;
    return index ? terms(index).id : 0;
  }
  bool uncertain(std::size_t n) const {
    auto index=cursors_[n].pending;
    return index && history_[index-1].uncertain;
  }
  const Id& native_system(U version) const { return history_[version-1].answer->native_system; }
  bool known_system(const Id& id) const {
    return systems_.find(offline::native_id_key<11>(id.view())).has_value();
  }
  bool reserved(const Id& ref) const { return reserved_key(key(ref)); }
  std::optional<std::size_t> resolve(const Id& ref) const {
    auto i=aliases_.find(key(ref));
    if (!i || !history_[*i].answer || history_[*i].answer->state!=AmendState::Accepted)
      return {};
    return history_[*i].slot;
  }
private:
  // The adapter may reuse its admission key only within the same owner turn.
  // Insertion still enforces uniqueness before publishing the pending cursor.
  bool record_checked(std::size_t n,const Amend& a,const Id& previous,
                      const runtime::FixedIndexV1<7>::Key* alias) {
    const auto index=requests_.size();
    if (!room() || pending(n) || !requests_.insert({a.id},index) ||
        (a.reference!=previous && !aliases_.insert(alias ? *alias : key(a.reference),index))) return false;
    history_[index]={a,previous,n,{},{},false};
    cursors_[n].pending=index+1;
    ++outstanding_;
    pending_statuses_+=2;
    return true;
  }
public:
  bool record(std::size_t n,const Amend& a,const Id& previous) {
    return record_checked(n,a,previous,nullptr);
  }
  // No mutation on a mismatch. The caller isolates the account on Frozen.
  AmendResult notice(std::size_t n,const AmendReport& r,Order& live,U filled,bool completed,
                     offline::ExecutionLedgerV1& ledger,U& id) {
    if (n>=cursors_.size()) return AmendResult::Frozen;
    // record() binds a changed reference before publishing the pending
    // cursor. A matching FIX report can use that exact row. A late report
    // still needs the historical alias, even during a newer amendment.
    const auto pending_index=cursors_[n].pending;
    std::optional<std::size_t> i;
    if (r.id) i=requests_.find({r.id});
    else if (pending_index && history_[pending_index-1].command.reference==r.reference &&
             history_[pending_index-1].previous!=r.reference)
      i=pending_index-1;
    else i=aliases_.find(key(r.reference));
    if (!i || history_[*i].slot!=n) return AmendResult::Frozen;
    auto& row=history_[*i];
    const auto& a=row.command;
    id=a.id;
    if (r.previous!=row.previous || r.reference!=a.reference || r.system!=live.system ||
        r.server!=live.server || (r.side && *r.side!=live.side) ||
        (r.offset && *r.offset!=live.offset)) return AmendResult::Frozen;
    if (row.answer==r || row.pending==r) return AmendResult::Replay;
    auto& cursor=cursors_[n];
    if (row.answer || cursor.pending!=*i+1 || live.reference!=r.previous ||
        a.revision!=revision(n)) return AmendResult::Frozen;
    if (r.state==AmendState::Unknown) {
      if (row.uncertain) return AmendResult::Replay;
      row.uncertain=true;
      return AmendResult::Unknown;
    }
    // An exact pending replay returned above. A conflict must not spend
    // the local status slot reserved for the definitive response.
    if (r.state==AmendState::Pending && row.pending) return AmendResult::Frozen;
    // A correction can reduce matched lots after a full fill. It cannot
    // reopen the order for a pending amendment. Exact repeats above are safe.
    const bool accepted=r.state==AmendState::Accepted;
    if ((!accepted && r.native_system!=live.native_system) ||
        (r.partial && *r.partial!=(filled!=0)) ||
        (r.state==AmendState::Rejected)!=bool(r.error) ||
        (accepted && (completed || !r.lots || filled>=a.lots || filled>=live.lots)) ||
        (r.lots && (r.filled!=filled || r.lots!=(accepted ? a.lots : live.lots) ||
                     r.limit_ticks!=(accepted ? a.limit_ticks : live.limit_ticks))) ||
        (r.report_id && !ledger.status(r.report_id.view(),
            cursors_.size()*(std::size_t(State::CancelPending)+1)+*i*4+std::size_t(r.state)))) return AmendResult::Frozen;
    if (r.state==AmendState::Pending) {
      --pending_statuses_;
      row.pending=r;
      return AmendResult::Pending;
    }
    if (!accepted && r.state!=AmendState::Rejected) return AmendResult::Frozen;
    if (accepted && r.native_system &&
        !systems_.insert(offline::native_id_key<11>(r.native_system.view()),n))
      return AmendResult::Frozen;
    row.answer=r;
    cursor.pending=0;
    --outstanding_;
    pending_statuses_-=row.pending ? 1 : 2;
    if (!accepted) return AmendResult::Rejected;
    cursor.version=*i+1;
    live.reference=a.reference;
    live.native_system=r.native_system;
    live.lots=a.lots;
    live.limit_ticks=a.limit_ticks;
    live.filled=filled;
    live.state=filled ? State::Partial : State::Working;
    return AmendResult::Accepted;
  }
};

inline std::optional<CounterHistoryBudgetV1> CounterHistoryBudgetV1::resolve(
    Vendor vendor,std::size_t orders,std::size_t executions) const noexcept {
  constexpr auto states=std::size_t(State::CancelPending)+1;
  constexpr auto notices=std::size_t(AmendState::Rejected)+1;
  if (orders>(SIZE_MAX-executions)/states || (vendor!=Vendor::Fix && fix_statuses)) return {};
  const auto changes=amendments ? amendments : 4*orders;
  const auto statuses=vendor!=Vendor::Fix ? 0 : fix_statuses ? fix_statuses : 8*orders;
  // Validate storage extents as well as the independent numeric namespace
  // for fills, ordinary status keys and amendment row/state pairs.
  const auto keys=runtime::FixedIndexV1<11>::max_capacity();
  if (changes>std::vector<CounterAmendBookV1::Entry>{}.max_size() ||
      changes>(SIZE_MAX-executions-states*orders)/notices || changes>keys ||
      executions>keys || statuses>keys-executions ||
      (vendor==Vendor::Fix && statuses<order_statuses*orders)) return {};
  return CounterHistoryBudgetV1{changes,statuses};
}
}
