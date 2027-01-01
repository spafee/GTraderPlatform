#pragma once

#include <gtrader/crossing/crossing.hpp>
#include <gtrader/execution/settlement_line_v1.hpp>
#include <gtrader/execution_projection/system_config_v1.hpp>
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <gtrader/runtime/owner_archive_v1.hpp>
#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <gtrader/runtime/message_wire_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <memory>
#include <atomic>
#include <functional>
#include <thread>
#include <string>
#include <string_view>

namespace gtrader::execution_projection {

// One strategy binding. All bindings of an account share its limit. The caller fences other owners
// and pins these values at a verified, empty initial account cut.
struct BusinessPartitionV1 {
  MemoryScopeV1 scope;
  strategy_sim::StrategyIntentConfigV1 strategy;
  contracts::MarketReferenceV1 reference;
  std::uint64_t order{},revision{},reservation{},plan{},limit{};
  std::uint64_t correction_producer{},correction_epoch{},correction_capacity{};
  std::optional<runtime::PluginApprovalTipV1> promotion;
  // Zero reserves one parent per potential quote. One selects legacy single-order layout.
  std::uint64_t order_capacity{};
  bool operator==(const BusinessPartitionV1&) const=default;
};

struct BusinessGroupConfigV1 {
  runtime::ReplayScopeV1 group;
  std::vector<BusinessPartitionV1> partitions;
  crossing::PolicySnapshotV1 policy;
  crossing::ReferencePriceV1 price;
  // Internal executions are a distinct, independently confirmed stream.
  std::uint64_t internal_producer{},internal_epoch{},internal_session{};
  // Physical working slots are independent of retained identities.
  std::uint64_t active_slots{default_daily_order_slots_v1};
  // Zero selects one generation per pool's worth of admissions.
  std::uint64_t generation_orders{};
  // Optional cold resource ceiling. Zero uses physical memory.
  std::uint64_t memory_budget_bytes{};
  // Startup and writer scheduling hints. Neither changes event identity.
  std::uint64_t prefault_rows{};
  bool coalesce_archive{};
  // Explicitly enable normalized atomic amendment evidence. Two bounded
  // owner rows per request (request and definitive reply). Zero disables it.
  std::uint64_t amendment_capacity{};
  void configure_slots(const SystemConfigV1& system) { active_slots=system.daily_order_slots; }
  bool operator==(const BusinessGroupConfigV1&) const;
};

struct InternalFillV1 {
  std::uint64_t order{},reservation{},execution{},event{},intent{},token{};
  bool operator==(const InternalFillV1&) const=default;
};
struct InternalPairV1 {
  std::uint64_t producer{},epoch{},sequence{},policy{},snapshot{},lots{};
  std::int64_t price{};
  InternalFillV1 buy,sell;
  bool operator==(const InternalPairV1&) const=default;
};

// Revision is the currently effective native version named by the request.
// The original route plan, reservation and settlement identity never change.
struct BusinessAmendmentV1 {
  std::uint64_t request{},revision{},lots{};
  std::int64_t limit_ticks{};
  bool operator==(const BusinessAmendmentV1&) const=default;
};

struct BusinessBalanceV1 {
  std::uint64_t internal{},external{},reserved{},notional_ticks{},cancel_id{};
  std::int64_t position{};
  bool sent{},accepted{},cancelled{},rejected{},revoked{};
  std::uint64_t withdrawn{};
  bool operator==(const BusinessBalanceV1&) const=default;
};

enum class BusinessStepV1 {
  Refused,Replay,Observed,Reserved,Matched,Submitted,CancelRequested,
  Reported,Corrected,Revoked,DayClosed,Isolated,Withdrawn,
  AmendRequested,AmendAccepted,AmendRejected
};

// A single owner serializes turns across partitions. Only submit/cancel
// can return a new simulated Gateway request. No request escapes replay.
class MemoryBusinessGroupV1 final {
  friend class ContinuousTradingV1;
  using Word=std::uint64_t;
  using Step=BusinessStepV1;
  using Fact=MemoryRouteFactV1;
  using Quote=strategy_sim::NormalizedTopOfBookV1;
  using Correction=execution::ExecutionCorrectionV2;
  using Evidence=strategy_sim::CommonQuoteSignalEvidenceV1;
  struct Partition;
  struct Work {
    contracts::ExecutionIntentV1 intent;
    MemoryDispatchTimeV1 expiry;
    Word lane,generation;
  };
  std::vector<Work> work_;
  std::vector<Word> free_;
  struct Segment { Word start,admitted,active; };
  std::vector<Segment> segments_;
  Word window_{},generation_{};
  struct Fill { Word lane,lots,price; };
  std::vector<Fill> fills_;
  struct AmendmentState {
    BusinessAmendmentV1 pending{},effective{};
  };
  std::vector<AmendmentState> amendments_;
  std::vector<std::int64_t> fill_limits_;
  runtime::FixedIndexV1<1> amendment_requests_,amendment_answers_;
  struct Event;
  struct History;
  struct Writer;
  std::shared_ptr<History> history_;
  std::vector<std::unique_ptr<Partition>> lanes_;
  std::unique_ptr<Writer> writer_;
  runtime::FixedIndexV1<3> executions_,corrections_,acknowledgements_;
  runtime::FixedIndexV1<1> pair_events_,pair_executions_,cancel_ids_;
  std::vector<Word> pairs_;
  runtime::FixedIndexV1<1> accounts_,orders_;
  Word last_configured_order_{};
  runtime::FixedIndexV1<3> instruments_;
  std::vector<Word> reserved_;
  std::vector<std::int64_t> positions_;
  // One contiguous history per (producer, partition, epoch), shared by
  // every order on that source. Reports start at 2, corrections at 1.
  struct SourceHistory {
    Word first;
    std::vector<Word> rows;
    runtime::FixedIndexV1<1> events;
    SourceHistory(Word start,Word capacity):first(start),rows(capacity),events(capacity) {}
    [[nodiscard]] Word next() const noexcept { return first+events.size(); }
    [[nodiscard]] std::optional<Word> prior(Word sequence) const noexcept {
      if (sequence<first || sequence>=next()) return {};
      return rows[sequence-first];
    }
    [[nodiscard]] bool append(Word id,Word row) noexcept {
      const auto slot=events.size();
      if (!events.insert({id},slot)) return false;
      rows[slot]=row;
      return true;
    }
  };
  std::vector<SourceHistory> sources_;
  // Feed identities are pinned at startup. Strategies sharing a feed must
  // also share its sequence-to-original-row table (zero means unseen).
  std::vector<std::vector<Word>> quote_rows_;
  Word strategies_{};
  struct Claims;
  Claims* claims_{};
  struct Reservation;
  std::shared_ptr<Reservation> reservation_;
  bool claim_accounts();
  bool reserve_handoff();
  void release_accounts() noexcept;
  std::thread::id owner_=std::this_thread::get_id();
  Word takeover_barrier_{},now_{},pair_sequence_{},day_{},planned_bytes_{},ceiling_bytes_{};
  std::atomic<bool> isolated_{};
  bool closed_{},stopped_{},recovered_{},reports_only_{},cut_taken_{};
  explicit MemoryBusinessGroupV1(BusinessGroupConfigV1);
  bool initialize();
  bool restore(const std::filesystem::path&,const runtime::ReplaySealV1&,const History*);
  bool in_process() const noexcept;
  Step evaluate_quote(Word,const Quote&,Word,Word,const Evidence*,bool observe_only);
  bool on_owner() const noexcept;
  using AmendCapture=std::function<bool(Word)>;
  Step turn(const Event&,Fact* output=nullptr,const AmendCapture* capture=nullptr);
  Step transition(const Event&,Fact&);
  Step match(const Event&);
  Step receive(const Event&);
  Step amend(const Event&,const AmendCapture*);
  Step revise(const Event&);
  bool publish(const Event&,Step,const Fact&);
  bool start_writer(const std::filesystem::path&,runtime::JournalCommitIoV1,bool replica=false);
  [[nodiscard]] std::optional<runtime::ReplaySealV1> copy_published(
      const std::filesystem::path&,runtime::JournalCommitIoV1,std::optional<Word>) const;
public:
  // A read-only settlement view. A match carries both legs at one ordinal.
  // Notional is in tick-lots, not a converted currency or a cash balance.
  struct SettlementLeg {
    Word account,venue,instrument,order,reservation;
    Word account_reserved,available_lots;
    std::int64_t instrument_position;
    BusinessBalanceV1 balance;
    bool operator==(const SettlementLeg&) const=default;
  };
  struct SettlementEvent {
    runtime::ReplayScopeV1 group;
    Word archive_ordinal,owner_ns,generation,trading_day;
    BusinessStepV1 step;
    std::optional<SettlementLeg> primary,peer;
    BusinessAmendmentV1 amendment{};
    bool operator==(const SettlementEvent&) const=default;
  };
  class Replay;
  struct Authorization;
  // Trusted cold controller only. Requires a transferred account reservation,
  // independent end-of-cut proof and the original revoked final receivers.
  [[nodiscard]] std::vector<FencedCounterV1::Channel> reauthorize(
      const Replay&,const Authorization&);
private:
  // Same causal transition for the continuous quote path and offline
  // direct instructions. Never expose the private book or its send rights.
  static bool seal_book(trading_sim::PreallocatedRiskOmsV1& oms) {
    if (!oms.seal()) return false;
    oms.route_claim_state_.store(trading_sim::PreallocatedRiskOmsV1::kRouteFrozen);
    oms.causal_transition_frozen_=true;
    return true;
  }
  static trading_sim::RiskOmsStatusV1 reserve_order(trading_sim::PreallocatedRiskOmsV1& oms,
      const trading_sim::RiskOmsCommandV1& command,std::uint64_t& token) {
    using Status=trading_sim::RiskOmsStatusV1;
    const auto prepared=oms.prepare_causal(command);
    if (prepared.status()!=Status::Ready) return prepared.status();
    if (!prepared.prospective_token()) return Status::Invalid;
    token=*prepared.prospective_token();
    return oms.apply(prepared).status;
  }
  // Only the daily controller can attest an exact working set.
  std::vector<FencedCounterV1::Channel> activate_reconciled(
      const Replay&,const Authorization&,bool working);
public:
  // A complete immutable snapshot, captured with the owner quiescent. Retain
  // this separately from the archive. A partial local file is never a cut.
  class Cut {
    friend class MemoryBusinessGroupV1;
    std::shared_ptr<const History> rows_;
    struct Transfer {
      std::atomic<bool> consumed{};
      std::shared_ptr<Reservation> reservation;
    };
    std::shared_ptr<Transfer> transfer_;
    Claims* origin_;
    explicit Cut(std::shared_ptr<const History> rows,Claims* origin)
        :rows_(std::move(rows)),transfer_(std::make_shared<Transfer>()),origin_(origin) {}
  public:
    // Upper bound for the retained history pages, directory and scratch.
    [[nodiscard]] Word history_bytes() const noexcept;
  };
  static std::unique_ptr<MemoryBusinessGroupV1> start(BusinessGroupConfigV1,
      const std::filesystem::path&,runtime::JournalCommitIoV1 io={});
  ~MemoryBusinessGroupV1();
  // Owner-only diagnostics. Unlike archive progress these need no file
  // or worker access. Capacity is per strategy, slots and rows are shared.
  struct Capacity {
    Word slot_limit,active_slots,order_limit,issued,quote_limit,observed;
    Word row_limit,published_rows,planned_bytes,ceiling_bytes;
    Word unused_bytes_released,retained_history_bound;
  };
  [[nodiscard]] std::optional<Capacity> capacity(Word strategy) const noexcept;
  // Archive ordinals include the immutable configuration prefix.
  struct ArchiveProgress {
    Word published;
    runtime::AsyncArchiveWorkerV1::Progress local;
    Word reclaimed_payload_bytes,attempt;
    // Diagnostic only. Rows offered to the encoder but not yet confirmed,
    // then the remaining published rows. Neither grants durable credit.
    Word in_flight{},queued{};
  };
  // Cold monitoring only. Attempt zero means no observation was available.
  [[nodiscard]] ArchiveProgress archive_progress() const noexcept;
  // Only after terminal failure. Starts a fresh exclusive archive from row
  // one and follows live publications. Does not grant or change authority.
  [[nodiscard]] bool restart_archive(const std::filesystem::path&,
      runtime::JournalCommitIoV1 io={});
  [[nodiscard]] std::optional<runtime::ArchiveDiagnosticV1> archive_diagnostic() const noexcept;
  // Independent destination, optionally on separately provisioned storage.
  // A second local file is not proof of an independent failure domain.
  [[nodiscard]] bool start_replica(const std::filesystem::path&,
      runtime::JournalCommitIoV1 io={});
  [[nodiscard]] std::optional<ArchiveProgress> replica_progress() const noexcept;
  // Called by a separate cold coordinator while the group remains alive.
  // Synchronously seal exactly the published prefix sampled at entry.
  // Never a claim that subsequent orders or reports are covered.
  [[nodiscard]] std::optional<runtime::ReplaySealV1> copy_prefix(
      const std::filesystem::path&,runtime::JournalCommitIoV1 io={}) const;
  // Permanently freeze the owner and signal both sinks without waiting for I/O.
  // Destruction still joins. A wedged device requires process supervision.
  [[nodiscard]] bool request_archive_stop() noexcept;
  [[nodiscard]] std::optional<runtime::ReplaySealV1> finish_replica();
  // An order handle survives reuse of its physical slot and generation change.
  struct Slot { Word index,generation; };
  [[nodiscard]] std::optional<Slot> active_slot(Word lane) const;
  [[nodiscard]] Word generation() const { return on_owner() ? generation_ : 0; }
  [[nodiscard]] Word active_count() const { return on_owner() ? work_.size()-free_.size() : 0; }
  [[nodiscard]] Word slot_capacity() const;
  struct Generation { Word first_event,orders,active; };
  [[nodiscard]] std::optional<Generation> generation_state(Word id) const;
  // Strategy indices are stable. Order operations take the returned order lane.
  // The first parent retains the strategy index for compatibility.
  [[nodiscard]] std::optional<Word> order_lane(Word strategy,Word ordinal) const;
  [[nodiscard]] std::optional<Word> find_order(Word order_id) const;
  [[nodiscard]] std::optional<Word> account_reserved(Word account) const;
  [[nodiscard]] std::optional<std::int64_t> position(Word account,Word venue,Word instrument) const;
  // Optional owner idle work. Bring the next admission's pages into memory
  // without deciding a quote, reserving risk or publishing evidence.
  void warm_next(Word strategy) noexcept;
  using QuoteInbox=runtime::BoundedSpscQueueV1<Quote>;
  // Bounded wait for a dedicated owner. Does not dequeue, evaluate or skip
  // anything. The strategy is a warming hint, never an authorization.
  [[nodiscard]] runtime::QueueStatusV1 poll_quote(Word strategy,
      QuoteInbox& inbox,std::size_t spins,bool warm=true) noexcept;
  [[nodiscard]] Step quote(Word lane,const Quote&,Word evaluated,Word now,
      const Evidence* plugin=nullptr);
  // The receiver binds the source before handing over a borrowed frame.
  // This call performs no transport I/O and retains no view.
  [[nodiscard]] Step ingest(Word lane,const MemoryScopeV1&,const runtime::RuntimeMessageViewV1&,
      Word now,const Evidence* plugin=nullptr);
  [[nodiscard]] Step confirm(Word buy,Word sell,const InternalPairV1&,Word now);
  [[nodiscard]] Step submit(Word lane,Word now,Fact& output);
  // Retire only the never-dispatched residual. No counter cancel is emitted.
  [[nodiscard]] Step withdraw(Word lane,Word now);
  [[nodiscard]] Step cancel(Word lane,Word request,Word now,Fact& output);
  // Trusted controller input for the original receiver only. Never derive
  // a live channel from corrections, archived observations or local holds.
  struct CancelAuthority {
    FencedCounterV1& receiver;
    const FencedCounterV1::Channel& connection;
    Word term;
  };
  [[nodiscard]] Step protective_cancel(Word lane,Word request,Word now,CancelAuthority,Fact&);
  [[nodiscard]] Step report(Word lane,const MemoryScopeV1&,const Fact&,Word now);
  [[nodiscard]] Step correct(Word lane,const Correction&,Word now);
  [[nodiscard]] Step revoke(Word lane,Word now);
  [[nodiscard]] Step close_day(Word next_day,Word now);
  [[nodiscard]] std::optional<BusinessBalanceV1> balance(Word lane) const;
  // Cold comparison of all external commands and reports, in order per
  // receiver. A match grants no authority and cannot certify internal-only
  // events or corrections. Callers must still check each cut at activation.
  // Comparison order, not an inferred event timestamp. A cut-wide
  // disagreement has no source ordinal. Omit identities that cannot be
  // attributed to one verified account, venue, instrument or order.
  struct CutDifference {
    runtime::ReplayCutV1 source{};
    Word day{},ordinal{},account{},venue{},instrument{},order{};
    std::string_view field{};
    std::string evidence{},replay{};
    explicit operator bool() const noexcept { return !field.empty(); }
  };
  struct CounterComparison {
    Word compared{},first_conflict{};
    bool complete{};
    CutDifference first{};
  };
  [[nodiscard]] CounterComparison compare_counter_facts(
      std::span<const FencedCounterV1::History> histories) const;
private:
  [[nodiscard]] CounterComparison compare_counter_image(
      std::span<const FencedCounterV1::History>) const;
public:
  // Stops this owner permanently. Copies share a single takeover right
  // and retain the account reservation until transfer or last release.
  [[nodiscard]] std::optional<Cut> checkpoint();
  // After a process restart the controller supplies the independently
  // retained final seal. No new trading authority is reconstructed.
  static std::unique_ptr<MemoryBusinessGroupV1> reopen(const BusinessGroupConfigV1&,
      const std::filesystem::path&,const runtime::ReplaySealV1&,
      const std::filesystem::path& next);
  [[nodiscard]] std::optional<runtime::ReplaySealV1> finish();
  // Cold recovery after external fencing. Revalidate the sealed prefix and
  // reproduce the complete independent cut into a new archive, never in place.
  // Failure before writer startup leaves the cut reserved for another attempt.
  // Once started, asynchronous failures belong to the returned owner.
  static std::unique_ptr<MemoryBusinessGroupV1> recover(const BusinessGroupConfigV1&,
      const Cut&,const std::filesystem::path& prefix,const runtime::ReplaySealV1&,
      const std::filesystem::path& next);
};
// Offline private reconstruction. No writer, gateway, order command, cut
// or external authority escapes. The archive is verified before opening.
// step() yields every result in order. advance() is for paced inspection.
class MemoryBusinessGroupV1::Replay final {
  friend class MemoryBusinessGroupV1;
  friend class ContinuousTradingV1;
  struct Domain;
  std::unique_ptr<Domain> domain_;
  Replay();
public:
  ~Replay();
  Replay(const Replay&)=delete;
  Replay& operator=(const Replay&)=delete;
  // Share one process budget across concurrent offline recovery workers.
  // Reservations follow retained snapshots, including report-only resumes.
  class BudgetPool {
    friend class Replay;
    std::shared_ptr<std::atomic<Word>> free_;
  public:
    explicit BudgetPool(Word bytes):free_(std::make_shared<std::atomic<Word>>(bytes)) {}
    [[nodiscard]] Word available() const noexcept { return free_->load(); }
    [[nodiscard]] std::shared_ptr<const void> reserve(Word bytes) const;
  };
private:
  // The retained owner is strictly private. No prefix, writer or claim can
  // escape until the controller has validated the entire final archive.
  // A cold restart has a live segment budget. A checkpoint prepared in
  // advance must instead reserve a second owner in the replay pool.
  static std::unique_ptr<Replay> open_impl(const BusinessGroupConfigV1&,
      const std::filesystem::path&,const runtime::ReplaySealV1&,const BudgetPool*,
      std::unique_ptr<MemoryBusinessGroupV1>* retained,std::optional<Word> live_bytes={});
  bool extend_daily(MemoryBusinessGroupV1&,const std::filesystem::path&,
                    const runtime::ReplaySealV1&,const BudgetPool&);
  bool timeline_from(Word offset);
  Word business_rows() const;
public:
  static std::unique_ptr<Replay> open(const BusinessGroupConfigV1&,
      const std::filesystem::path&,const runtime::ReplaySealV1&,const BudgetPool* pool=nullptr);
  [[nodiscard]] bool can_resume(const BusinessGroupConfigV1&) const;
  // A retained, immutable history only. No orders or sending authority.
  class Prefix {
    friend class ContinuousTradingV1;
    friend class Replay;
    std::shared_ptr<const History> source_;
  };
  [[nodiscard]] Prefix verified_prefix() const;
  [[nodiscard]] bool extends(const Prefix&) const;
  // Consume a fully checked in-memory snapshot. The independent final file
  // must cover that exact prefix. Apply only its suffix in the private owner.
  // The new session accepts reports, never a new send or a takeover cut.
  static std::unique_ptr<MemoryBusinessGroupV1> resume_reports(
      std::unique_ptr<Replay> snapshot,const std::filesystem::path& final_archive,
      const runtime::ReplaySealV1& final_seal,const std::filesystem::path& next);
  [[nodiscard]] std::optional<SettlementEvent> step();
  [[nodiscard]] bool warm_to(Word business_ordinal);
  void advance(Word elapsed_ns,std::uint32_t speed=1);
  [[nodiscard]] std::optional<SettlementEvent> current() const;
  [[nodiscard]] Word source_history_bytes() const noexcept;
  // Gross open-only simulation, one currency and a flat per-lot tariff
  // across the account. Caller supplies independent opening funds and rates.
  struct Funding {
    runtime::ReplayScopeV1 group;
    Word account;
    contracts::CurrencyV1 currency;
    Word opening_balance,margin_per_lot,fee_per_lot;
  };
  struct Cash {
    Word archive_ordinal,filled_lots,working_lots;
    Word balance,available,used_margin,frozen_margin,commission,frozen_commission;
    bool operator==(const Cash&) const=default;
  };
  [[nodiscard]] std::optional<Cash> funds(const Funding&) const;

  // Cold independent end-of-cut evidence. No missing or duplicate accounts,
  // instruments or issued orders, including terminal orders and idle books.
  struct AccountCut { Funding terms; Cash cash; Word available_lots; };
  struct PositionCut { Word account,venue,instrument; std::int64_t lots; };
  struct OrderCut {
    Word account,venue,instrument,order,reservation,intent;
    BusinessBalanceV1 balance;
  };
  struct Reconciliation {
    runtime::ReplaySealV1 origin;
    Word generation,trading_day;
    std::span<const AccountCut> accounts;
    std::span<const PositionCut> positions;
    std::span<const OrderCut> orders;
    std::span<const FencedCounterV1::History> receivers;
  };
  // A comparison only. The controller must authenticate the evidence and
  // check live receiver cuts again before any change of grant.
  [[nodiscard]] CounterComparison reconcile(const Reconciliation&) const;
  // Cold projection in original execution order. A matched pair produces
  // two adjacent lines. Corrections update the effective values in place.
  [[nodiscard]] std::optional<std::vector<settlement::SettlementExecutionLineV1>>
      settlement_lines() const;
  // Continuous owner execution ids in settlement_lines order. Gaps can
  // belong to overlapping generations. Callers must prove joint coverage.
  [[nodiscard]] std::optional<std::vector<Word>> execution_sequence() const;
  // Immutable cold handoff. No spans into controller input and no dispatch,
  // journal or settlement acknowledgment authority are carried across.
  struct JointHandoff {
    Word consumer,projection_version,generation,trading_day,external_facts;
    runtime::ReplaySealV1 origin,local;
    std::vector<AccountCut> accounts;
    std::vector<PositionCut> positions;
    std::vector<OrderCut> orders;
    std::vector<FencedCounterV1::Cut> receivers;
    std::vector<settlement::SettlementExecutionLineV1> lines;
  };
  // Exact gross turnover in the pinned currency's minor units. No netting,
  // floating point or implicit rounding. Zero is a valid reversed order.
  [[nodiscard]] static std::optional<Word> turnover(Word ticks,
      const contracts::InstrumentV1&,const contracts::CurrencyV1&) noexcept;
  struct Money {
    Word order,account,currency,notional_minor,commission_minor,used_margin_minor,
        frozen_margin_minor,frozen_commission_minor;
  };
  // One common read-only cut. Ingress histories pin the original source
  // sequence. Orders and cash are the OMS and Risk views. Lines retain
  // correction identity and final economic values in execution order.
  struct Projection {
    std::unique_ptr<const JointHandoff> cut;
    std::vector<FencedCounterV1::History> ingress;
    std::vector<Money> amounts;
    // Derived from the verified immutable owner rows. These notices are
    // compared with independent receiver evidence before restoring authority.
    struct AmendmentReply {
      Word order;
      BusinessAmendmentV1 request;
      Word filled;
      bool accepted;
    };
    std::vector<AmendmentReply> amendments{};
  };
  [[nodiscard]] Word projection_scratch() const noexcept;
  [[nodiscard]] std::unique_ptr<const Projection> project(
      Word consumer,const std::filesystem::path&,const Reconciliation&,
      std::span<FencedCounterV1* const>) const;
  // Ordering applies only to the owned snapshot after reconciliation.
  // Funding and execution lines always preserve their original sequence.
  enum class HandoffOrder { Evidence, Identity };
  // Receivers must remain alive throughout this call, in evidence order.
  [[nodiscard]] std::unique_ptr<const JointHandoff> handoff(
      Word consumer,Word projection_version,const std::filesystem::path& local,
      const Reconciliation&,std::span<FencedCounterV1* const>) const;
  [[nodiscard]] std::unique_ptr<const JointHandoff> ordered_handoff(
      Word consumer,Word projection_version,const std::filesystem::path& local,
      const Reconciliation&,std::span<FencedCounterV1* const>,HandoffOrder) const;
  [[nodiscard]] runtime::ReplayDifferenceV1 difference() const;
  [[nodiscard]] bool complete() const;
};
// Receiver order matches proof.receivers. The new term and the feed/time
// fence are issued independently by the trusted simulation controller.
struct MemoryBusinessGroupV1::Authorization {
  const Replay::Reconciliation& proof;
  std::span<FencedCounterV1* const> receivers;
  Word term,now_ns;
};
} // namespace gtrader::execution_projection
