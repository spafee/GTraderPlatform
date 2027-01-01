#pragma once
#include <gtrader/execution_projection/memory_settlement_delivery_v1.hpp>
#include <gtrader/execution_projection/rolling_accounts_v1.hpp>
#include <gtrader/execution_projection/memory_archive_relay_v1.hpp>

namespace gtrader::execution_projection {

namespace counter { class CounterRoutesV1; template<class> class ContinuousCounterV1; }

// One owner, bounded live segments. Only the trusted controller can arm
// a fresh scope. Quotes, archives and callbacks cannot issue permits.
class ContinuousTradingV1 final {
  using U=std::uint64_t;
  using Group=MemoryBusinessGroupV1;
  using Replay=Group::Replay;
  using Step=BusinessStepV1;
  using Fact=MemoryRouteFactV1;
public:
  // An immutable identity for cold periodic audits, with no trading surface.
  struct Evidence {
    std::filesystem::path path;
    runtime::ReplaySealV1 seal;
    mutable std::atomic<bool> lost{};
    Evidence(std::filesystem::path p,runtime::ReplaySealV1 s):path(std::move(p)),seal(s) {}
    [[nodiscard]] bool check() const noexcept;
  };
  // Offline direct-entry mode only. Typed book operations cannot reach
  // the quote session, active permits, archives or any counter channel.
  class FamilyBook;
  struct Handle {
    U segment,order;
    bool operator==(const Handle&) const=default;
  };
  struct Permit {
    runtime::ReplayScopeV1 scope;
    U day,term,valid_from_ns;
  };
  struct Limits {
    U segments,bytes,consumer,max_open_layers;
    // Business rows only. Zero high selects one full segment of headroom.
    U high_rows{},resume_rows{},lead_ns{};
    // Cold closing history per account and instrument. Existing sessions keep
    // the 512-day bound; the independent manager simulator opts in explicitly.
    U history_days{RollingAccountsV1::revision_limit};
  };
  struct Status {
    U day,segment,term,live_segments,active,available_slots,planned_bytes;
    U remaining_orders,remaining_quotes,remaining_rows,oldest,denials;
    bool armed,isolated;
  };
  struct Exposure {
    U held,filled,commission,used_margin,frozen_margin,frozen_fees,available;
    bool operator==(const Exposure&) const=default;
  };
  struct Prepared {
  private:
    friend class ContinuousTradingV1;
    std::unique_ptr<Group> group;
    Permit permit{};
    std::shared_ptr<std::vector<U>> sequence;
  };
  // An opaque pin for the cold worker. No order entry through this handle.
  class Source {
    friend class ContinuousTradingV1;
    std::shared_ptr<Group> group_;
    explicit Source(std::shared_ptr<Group> g):group_(std::move(g)) {}
  public:
    [[nodiscard]] std::optional<runtime::ReplaySealV1> copy(
        const std::filesystem::path& path,runtime::JournalCommitIoV1 io={}) const;
    // Cold only. Copy the same fixed tip into independent local, origin
    // and controller files. No progress or delivery is implied by the set.
    [[nodiscard]] std::optional<std::array<runtime::ReplaySealV1,3>> copy_set(
        const std::array<std::filesystem::path,3>& paths,U published_through) const;
    // Observations only. Per-worker wall intervals in ns, in paths order.
    // A failed set clears all three observations, including partial writes.
    struct CopyTiming { U elapsed{},write{},sync{},readback{},bytes{},commits{}; };
    using CopyTimings=std::array<CopyTiming,3>;
    [[nodiscard]] std::optional<std::array<runtime::ReplaySealV1,3>> copy_set_timed(
        const std::array<std::filesystem::path,3>& paths,U published_through,CopyTimings&) const;
  private:
    std::optional<std::array<runtime::ReplaySealV1,3>> copy_files(
        const std::array<std::filesystem::path,3>&,U,CopyTimings*) const;
  public:
    // Copy an earlier observed progress().published, inclusive of pins.
    // Requires at least one business row and never follows a moving tip.
    [[nodiscard]] std::optional<runtime::ReplaySealV1> copy_through(
        const std::filesystem::path&,U published_through,runtime::JournalCommitIoV1 io={}) const;
    [[nodiscard]] Group::ArchiveProgress progress() const;
    // Pointer-free business rows for a surviving, same-host controller.
    // Only the owner publishes. Neither rows nor a sealed image grant authority.
    using Image=std::array<U,96>;
    [[nodiscard]] std::optional<U> mirror(std::span<Image> buffer,U prior) const noexcept;
    [[nodiscard]] static std::optional<runtime::ReplaySealV1> archive_image(
        const BusinessGroupConfigV1&,std::span<const Image>,const std::filesystem::path&);
    // Reconstruct and compare every row to the independently published owner.
    // The extent is sampled by the controller, never inferred from the file.
    // Pass a cold replay cap for configurations with no explicit byte limit.
    [[nodiscard]] std::unique_ptr<Replay> verify(const std::filesystem::path&,
        const runtime::ReplaySealV1&,U expected_through,const Replay::BudgetPool&,
        U replay_bytes=0) const;
    // Cold worker only. A transfer without an authenticated return receipt
    // advances no receiver watermark. Keep the resulting files immutable.
    [[nodiscard]] std::optional<runtime::ReplaySealV1> transfer(
        const std::filesystem::path& spool,MemoryArchiveRelayV1&,
        runtime::AuthenticatedTcpReceiverV1&) const;
  };
  static std::unique_ptr<ContinuousTradingV1> start(BusinessGroupConfigV1,Permit,
      Limits,std::span<const Replay::Funding>,const std::filesystem::path&,
      runtime::JournalCommitIoV1 io={});
  // One funding envelope per account, one tariff per account/venue/contract.
  // The legacy overload is valid for exactly one unambiguous contract.
  using Tariff=RollingAccountsV1::Tariff;
  static std::unique_ptr<ContinuousTradingV1> start_daily(BusinessGroupConfigV1,Permit,
      Limits,const Replay::Funding&,const Tariff&,const std::filesystem::path&);
  static std::unique_ptr<ContinuousTradingV1> start_daily(BusinessGroupConfigV1,Permit,
      Limits,std::span<const Replay::Funding>,std::span<const Tariff>,const std::filesystem::path&,
      runtime::JournalCommitIoV1 io={});
  // Generate non-overlapping identity ranges. A controller must separately
  // approve the resulting source epochs, receiver sessions and time barrier.
  static std::optional<BusinessGroupConfigV1> successor(const BusinessGroupConfigV1&,U day);
  static std::unique_ptr<Prepared> prepare(BusinessGroupConfigV1,Permit,
      const std::filesystem::path&,runtime::JournalCommitIoV1 io={});
  bool arm(Prepared&,const Tariff* tariff=nullptr);
  bool arm(Prepared&,std::span<const Tariff>);
  bool disarm(U now);
  [[nodiscard]] bool advance(U now);
  [[nodiscard]] runtime::QueueStatusV1 poll_quote(U binding,Group::QuoteInbox& inbox,
      std::size_t spins,bool warm=true) noexcept {
    return live_.back().group->poll_quote(binding,inbox,spins,warm);
  }
  void warm_next(U binding) noexcept { live_.back().group->warm_next(binding); }
  // Advisory only. Neither polls writers nor issues a reservation or grant.
  [[nodiscard]] bool admission_room(U rows) const noexcept;
  [[nodiscard]] Step quote(U binding,const strategy_sim::NormalizedTopOfBookV1&,
      U evaluated,U now,Handle&,const strategy_sim::CommonQuoteSignalEvidenceV1* plugin=nullptr,
      bool observe_only=false);
  [[nodiscard]] Step submit(Handle,U now,Fact&);
  // Checks authority against the original reservation without changing it.
  [[nodiscard]] bool authorize_amend(Handle,const MemoryScopeV1&,U filled,U total,
                                     std::int64_t limit,U now);
  // Opt-in normalized requests and definitive replies only. A missing
  // response leaves the request pending, with its original reservation.
  using Amendment=BusinessAmendmentV1;
  enum class AmendOutcome { Unknown,Accepted,Rejected };
  [[nodiscard]] Step request_amend(Handle,const MemoryScopeV1&,const Amendment&,U filled,U now);
  [[nodiscard]] Step resolve_amend(Handle,const MemoryScopeV1&,const Amendment&,U filled,
                                   AmendOutcome,U now);
  [[nodiscard]] Step confirm(Handle,Handle,const InternalPairV1&,U now);
  [[nodiscard]] Step withdraw(Handle,U now);
  [[nodiscard]] Step cancel(Handle,U request,U now,Fact&);
  [[nodiscard]] Step protective_cancel(Handle,U request,U now,Group::CancelAuthority,Fact&);
  [[nodiscard]] Step report(Handle,const MemoryScopeV1&,const Fact&,U now);
  [[nodiscard]] Step correct(Handle,const execution::ExecutionCorrectionV2&,U now);
  [[nodiscard]] Step revoke(U binding,U now);
  [[nodiscard]] std::optional<Status> status(U binding) const;
  [[nodiscard]] std::optional<Exposure> exposure(U account) const;
  [[nodiscard]] std::optional<std::int64_t> position(U account,U venue,U instrument) const;
  // Owner-local published extent including configuration pins. No writer
  // polling or durability claim on this path.
  [[nodiscard]] U published(U segment) const noexcept;
  [[nodiscard]] std::optional<Source> source(U segment) const;
  // Offline finality only. Caller has revoked the counter and drained all
  // reports. Request background readback without releasing a segment.
  [[nodiscard]] bool seal_revoked_daily(U segment);
  enum class Alarm { Healthy, Lagging, Failed, Isolated, Exhausted, Protecting };
  struct Window {
    U segment,published,primary_confirmed,verified_copy,receiver_ack;
    U primary_gap,unverified_rows,unacknowledged_rows,attempt;
    bool failed;
    bool copy_lost{},backup_failed{};
    U backup_attempt{},backup_confirmed{};
    U in_flight{},queued{}; // Primary observations only, including configuration rows.
  };
  [[nodiscard]] std::optional<Window> window(U segment) const;
  struct Monitor {
    Status state;
    U published,confirmed,backlog,failed_writers;
    U draining,free_segments,free_bytes;
    Alarm alarm;
    U next_bytes{},pending_business{},high_rows{},resume_rows{};
    bool fits_next{},protecting{};
    std::optional<U> estimated_ns_to_high{};
    U in_flight{},queued{}; // Split of backlog, independent of pending_business.
  };
  // Cold, owner-side control tick. Refresh conservative credits, estimate
  // backlog growth and release protection only below the resume threshold.
  [[nodiscard]] std::optional<Monitor> sample(U binding,U warn_rows,U monotonic_ns);
  // Control-plane enumeration is owner-only. Audit tickets never pin a
  // group, hold permissions or block segment retirement.
  [[nodiscard]] std::vector<Window> windows() const;
  [[nodiscard]] std::vector<std::weak_ptr<const Evidence>> audits() const;
  bool standby(U segment,const std::filesystem::path& fresh);
  // A stalled supervisor may only restrict admissions. It never grants them.
  bool attach_guard(const std::shared_ptr<std::atomic<bool>>&);
  // Cold maintenance only. Reclaim writers which have already stopped.
  void poll_drains();
  [[nodiscard]] std::optional<Monitor> monitor(U binding,U warn_rows) const;
  // After process loss return only a reconciled, immutable view. The caller
  // supplies the independent published tip, account proof and fenced venues.
  [[nodiscard]] static std::shared_ptr<const Replay::Projection> inspect_after_loss(
      const BusinessGroupConfigV1&,const std::filesystem::path&,const runtime::ReplaySealV1&,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      MemorySettlementDeliveryV1::Latest,const Replay::BudgetPool&,U consumer,U payload_bytes,
      U replay_bytes=0);
  // One independently attested complete initial segment. Later segments
  // require prior carry and cannot be restarted from a suffix alone.
  struct Restart {
    Permit grant;
    Limits limits;
    runtime::ReplayScopeV1 initial_scope;
    std::filesystem::path fresh;
    U payload_bytes;
  };
  [[nodiscard]] static std::unique_ptr<ContinuousTradingV1> resume(
      const BusinessGroupConfigV1&,const std::filesystem::path&,const runtime::ReplaySealV1&,
      const Replay::Reconciliation&,std::span<FencedCounterV1* const>,
      MemorySettlementDeliveryV1::Latest,const Replay::BudgetPool&,const Restart&,
      std::vector<FencedCounterV1::Channel>&);
  // A process-local, single-use checkpoint of two independently replayed
  // prefix images. It conveys no claims, channels or rights to the issuer.
  class DailyCheckpoint final {
    friend class ContinuousTradingV1;
    std::atomic<bool> consumed_{};
    std::unique_ptr<Group> candidate_;
    std::unique_ptr<Replay> cursor_;
    DailyCheckpoint()=default;
  };
  [[nodiscard]] static std::unique_ptr<DailyCheckpoint> prepare_daily_checkpoint(
      const BusinessGroupConfigV1&,const std::filesystem::path&,
      const runtime::ReplaySealV1&,const Replay::BudgetPool&);
  // The controller attests all replies in final notice order, including
  // rejected changes, using the cumulative quantity at that notice.
  struct DailyAmendment {
    Handle handle;
    Amendment request;
    U filled;
    AmendOutcome outcome;
    bool operator==(const DailyAmendment&) const=default;
  };
  // Cold restart. All spans are borrowed for this call only. The controller
  // supplies the entire signed-off history, followed by all unretired segments.
  struct DailyArchive {
    BusinessGroupConfigV1 config;
    Permit permit;
    std::span<const Tariff> tariffs;
    std::filesystem::path local,fresh;
    runtime::ReplaySealV1 seal;
    Replay::Reconciliation proof;
    std::span<FencedCounterV1* const> receivers;
    std::span<const FencedCounterV1::Channel> prior;
    // The final authority callback can run after the latest tip lookup.
    // Bind both files independently before issuing any new channel.
    std::filesystem::path origin_path;
    MemorySettlementDeliveryV1::Latest latest;
    // Optional. Must have been built on the same thread and pool. Once
    // consumed even an unsuccessful retry requires a fresh checkpoint.
    DailyCheckpoint* checkpoint{};
    std::span<const DailyAmendment> amendments{};
    // Optional cold writer observer. Its context must outlive the session.
    runtime::JournalCommitIoV1 writer_io{};
  };
  struct DailyCash { U account; Exposure risk; };
  struct DailyReceipt {
    MemorySettlementDeliveryV1* delivery;
    MemorySettlementDeliveryV1::Consumer* sink;
    // Independent ordered answers for this retired segment, including rejects.
    std::span<const DailyAmendment> amendments{};
    [[nodiscard]] bool matches(const Replay::Projection*) const;
  };
  // A page pins all borrowed spans, projections, deliveries and sinks for
  // one business day. No pointers from a page survive that day's processing.
  struct DailyPage {
    RollingAccountsV1::HistoryDay history;
    std::span<const DailyReceipt> receipts;
  };
  struct DailyHistoryStream {
    U days;
    // Each pass reads days [0,days) in order, at most one page at a time.
    // The independent controller must bind days, order, rates, marks,
    // projections and receipt identities to its approved immutable cutoff.
    std::function<std::shared_ptr<const DailyPage>(U)> load;
    std::function<bool(U,const DailyPage&)> verify;
  };
  struct DailyRevision {
    U predecessor;
    std::span<const RollingAccountsV1::RevisionDay> changes;
  };
  // The independent live query must resolve any amendment before the
  // old plan can be admitted. A changed native plan needs new evidence.
  enum class QueryTerms { Unknown,Original,PendingAmend,Changed };
  struct WorkingOrder {
    Handle handle;
    U remaining,cancel_id;
    QueryTerms terms{};
    // Changed terms must identify the *resulting* version and the request
    // that established it. Remaining is the native open quantity, which
    // may be smaller than the conservative owner hold.
    U revision{},request{},total{};
    std::int64_t limit_ticks{};
    // A cancelled order needs a separate independent finality assertion,
    // bound to the exact acknowledgement and last receiver source sequence.
    U cancel_event{},final_through{};
  };
  struct DailyTimings {
    U load{},replay{},rebuild{},reconcile{},authorize{};
    U prefix_rows{},delta_rows{}; // business rows only, excluding configuration pins
  };
  struct DailyRestart {
    Permit grant;
    Limits limits;
    runtime::ReplayScopeV1 initial_scope;
    U payload_bytes;
    std::span<const RollingAccountsV1::HistoryDay> history;
    std::span<const execution::ExecutionCorrectionV2> edits;
    U revision;
    std::span<const DailyCash> accounts;
    std::span<const Replay::PositionCut> positions;
    std::span<const DailyReceipt> receipts{};
    // One independent revocation bit per binding at the retired cutoff.
    std::span<const unsigned char> retired_revoked{};
    std::span<const DailyRevision> revisions{};
    // Every original hold and every confirmed cancellation requires its
    // own query in segment and proof order. No implicit opt-in.
    std::span<const WorkingOrder> working{};
    DailyTimings* timings{};
    // Complete ordered evidence for previously corrected historical lines.
    std::span<const execution::ExecutionCorrectionV2> prior_edits{};
    // Mutually exclusive with history and receipts. DailyAuthority must
    // approve this exact provider and day count for the whole call.
    const DailyHistoryStream* stream{};
  };
  // Independent controller authority for the exact ordered cuts, approvals,
  // receipts, corrections and new grant. An archive alone conveys no rights.
  using DailyAuthority=std::function<bool(std::span<const DailyArchive>,const DailyRestart&)>;
  [[nodiscard]] static std::unique_ptr<ContinuousTradingV1> resume_daily(
      std::span<const DailyArchive>,const DailyRestart&,const Replay::BudgetPool&,
      const DailyAuthority&,std::vector<FencedCounterV1::Channel>&);
  // Rebuild a retained predecessor from an independent prefix and the
  // complete in-memory tail. Never reopen dispatch or touch a live grant.
  bool rebuild(U segment,const std::filesystem::path& prefix,const runtime::ReplaySealV1&,
               U published_through,const std::filesystem::path& fresh);
  bool retry(U segment,const std::filesystem::path& fresh);
  // Transfer exclusive ownership of a ticket to the cold worker and back.
  // Only capture and publish touch the owner. They never walk history, fills
  // or FIFO layers. The caller retains the ticket for cold reclamation.
  class Retirement;
  [[nodiscard]] std::unique_ptr<Retirement> capture_retirement(U final_through) const;
  [[nodiscard]] static bool prepare_retirement(Retirement&,
      std::span<const MemorySettlementDeliveryV1* const>,std::span<const RollingAccountsV1::Mark>,
      const RollingAccountsV1::DayEnd* daily=nullptr);
  [[nodiscard]] static bool prepare_retirement(Retirement&,
      std::span<const MemorySettlementDeliveryV1* const>,std::span<const RollingAccountsV1::Mark>,
      std::span<const RollingAccountsV1::DayEnd>);
  [[nodiscard]] bool publish_retirement(Retirement&);
  // The owner captures only an immutable reference. All suffix traversal,
  // arithmetic, allocation and reclamation run on the cold settlement worker.
  // Passing a prepared retirement replaces and publishes that exact ticket.
  class Revision {
    friend class ContinuousTradingV1;
    std::shared_ptr<const RollingAccountsV1> prior_,replacement_;
    // The worker allocates these before the owner checks live changes.
    struct Change {
      RollingAccountsV1::Key key;
      std::int64_t prior,corrected;
      U index{};
      std::vector<U> protected_today{};
    };
    struct Credit { U account,available,index{}; };
    std::vector<Change> changes_;
    std::vector<Credit> credits_;
    U slots_{};
    bool pending_{},attempted_{},published_{},position_conflict_{};
  public:
    Revision()=default;
    Revision(const Revision&)=delete;
    Revision& operator=(const Revision&)=delete;
    [[nodiscard]] const RollingAccountsV1* candidate() const noexcept {
      return published_ ? nullptr : replacement_.get();
    }
    [[nodiscard]] bool position_conflict() const noexcept { return position_conflict_; }
  };
  [[nodiscard]] bool capture_revision(Revision&,const Retirement* =nullptr) const;
  [[nodiscard]] static bool prepare_revision(Revision&,U expected,
      std::span<const RollingAccountsV1::RevisionDay>);
  [[nodiscard]] static bool prepare_history(Revision&,U expected,
      std::span<const RollingAccountsV1::HistoryDay>,
      std::span<const execution::ExecutionCorrectionV2>,
      std::span<const execution::ExecutionCorrectionV2> prior={});
  using DayLoader=RollingAccountsV1::DayLoader;
  [[nodiscard]] static bool prepare_history_stream(Revision&,U expected,U days,
      const DayLoader&,std::span<const execution::ExecutionCorrectionV2>,
      std::span<const execution::ExecutionCorrectionV2> prior={});
  [[nodiscard]] bool publish_revision(Revision&,Retirement* =nullptr);
  // Synchronous convenience for offline, non-serving callers only.
  [[nodiscard]] bool retire(const MemorySettlementDeliveryV1&,U final_through,
                             std::span<const RollingAccountsV1::Mark>);
  [[nodiscard]] bool retire(std::span<const MemorySettlementDeliveryV1* const>,U final_through,
                             std::span<const RollingAccountsV1::Mark>);
  // Owner view valid until the next successful settlement publication.
  [[nodiscard]] const RollingAccountsV1& settled() const noexcept { return *book_; }
private:
  static std::unique_ptr<ContinuousTradingV1> bootstrap(BusinessGroupConfigV1,Permit,
      Limits,std::span<const Replay::Funding>,const std::filesystem::path&,
      runtime::JournalCommitIoV1,const std::filesystem::path*,const runtime::ReplaySealV1*,
      std::span<const Tariff> tariffs={},std::span<const Tariff> closing={},
      std::unique_ptr<Group> checked={});
  static std::shared_ptr<const DailyPage> read_daily_page(const DailyHistoryStream&,U);
  bool restore_daily_book(const DailyRestart&);
  bool restore_daily_risk(const DailyArchive&,const Replay&,U,std::vector<U>&);
  bool verify_daily_orders(const DailyArchive&,std::span<const WorkingOrder>,U&);
  struct DailySegment {
    struct Instrument {
      Tariff tariff;
      U gross{},held{},protected_today{};
      // Signed prefix extrema prove intraday direction without scanning
      // fills at publication. A quantity correction invalidates the prefix.
      std::int64_t low{},high{};
      bool reordered{};
    };
    struct Account {
      U margin{},fee{};
      Exposure risk{};
    };
    std::vector<Instrument> instruments;
    std::vector<Account> accounts;
    [[nodiscard]] U bytes() const {
      return instruments.capacity()*sizeof(Instrument)+accounts.capacity()*sizeof(Account);
    }
    bool adjust(U account,U instrument,U old_filled,U old_held,U filled,U held,
                std::int64_t net=0,bool corrected=false);
  };
  static bool bind_daily(DailySegment&,const Group&,std::span<const Tariff>,U day,
                         const DailySegment* prior,U prior_day);
  struct Segment {
    std::shared_ptr<Group> group;
    Permit permit{};
    std::shared_ptr<std::vector<U>> sequence;
    U sampled_rows{};
    std::optional<DailySegment> daily{};
  };
  struct Capital {
    Replay::Funding terms;
    U filled{},base_available{};
  };
  struct Position { U account,venue,instrument; std::int64_t carried; };
  const std::thread::id owner_=std::this_thread::get_id();
  Limits limits_{};
  std::vector<Segment> live_;
  Segment next_;
  // Stopped writers remain charged until their final I/O finishes.
  struct Reclamation {};
  struct Drain {
    std::shared_ptr<Group> local;
    std::weak_ptr<Reclamation> background;
    U bytes;
  };
  std::vector<Drain> draining_;
  void collect();
  void drain(std::shared_ptr<Group>&);
  std::vector<Capital> capital_;
  std::vector<Position> positions_;
  std::vector<unsigned char> revoked_;
  std::shared_ptr<const RollingAccountsV1> book_;
  U last_term_{},bytes_{},now_{},denials_{},sequence_{};
  std::shared_ptr<std::atomic<bool>> guard_;
  bool isolated_{},protecting_{};
  U last_ns_{},last_pending_{},last_active_{},last_oldest_{};
  std::optional<U> free_slots(U limit) const;
  // Owner-only callers already hold the validated lane account index.
  std::optional<Exposure> daily_exposure(U index,U skip,U filled,U base) const;
  std::optional<Exposure> exposure_at(U account_index) const;
  bool protect();
  ContinuousTradingV1()=default;
  ContinuousTradingV1(const ContinuousTradingV1&)=delete;
  ContinuousTradingV1& operator=(const ContinuousTradingV1&)=delete;
  const Group& active() const { return *live_.back().group; }
  Group* find(U) const;
  bool tracks_amendments_{};
  [[nodiscard]] Step request_amend_if(Handle,const MemoryScopeV1&,const Amendment&,U filled,U now,
                                      const Group::AmendCapture&);
  template<class> friend class counter::ContinuousCounterV1;
  friend class counter::CounterRoutesV1;
  // Only the attached counter controller can attest terminal order versions.
  // Neither a settlement receipt nor an archive alone can release a hold.
  struct TerminalHold { U generation,account,lots; };
  [[nodiscard]] std::unique_ptr<Retirement> capture_terminal(
      U through,std::span<const TerminalHold> terminal) const;
  [[nodiscard]] bool publish_checked_retirement(Retirement&,bool checkpoint);
  bool tick(U);
  bool safe() const;
  bool protect_offsets(Revision::Change&,U) const;
  Step record(Step);
  template<class Action> Step change(Handle,U,Action);
};

class ContinuousTradingV1::Retirement final {
  friend class ContinuousTradingV1;
public:
  // Optional daily supervision on the exclusive cold reclamation worker.
  // Joins only stopped primaries after publication. Verified-copy retirement
  // elsewhere does not require a successful primary seal.
  [[nodiscard]] bool finish_daily_primaries();
  // Cold-worker observations in retirement order. Each prefix is sampled
  // just before that join. Supply one cell per retired primary or an
  // empty span to skip sampling. Unvisited cells stay zero on failure.
  struct PrimaryJoin {
    U published{},confirmed{},in_flight{},queued{},verified{},join_ns{};
    // The original-file check follows join. A rejected seal contributes
    // no verified rows, even when the background readback succeeded.
    U early_seal{},recheck_ns{};
    // Coalescing primary only. Sample the phase at join entry, then read
    // whole-attempt counters after join. These times overlap trading.
    enum class Phase : U { Other, Write, Sync, Readback, Done };
    Phase phase{};
    Source::CopyTiming io{};
    U longest_write_ns{},longest_sync_ns{};
  };
  [[nodiscard]] bool finish_daily_primaries_with_stats(std::span<PrimaryJoin> observations);
  // On the exclusive release worker, observe the same stopped replicas
  // the writer destructor must join. This never grants a primary seal.
  struct ReplicaJoin {
    U attempt{},published{},confirmed{},in_flight{},queued{},final_confirmed{},join_ns{};
  };
  [[nodiscard]] bool join_daily_replicas(std::span<ReplicaJoin> observations);
  // A copied value, valid only after preparation and before publication.
  [[nodiscard]] std::optional<RollingAccountsV1::Statement> statement() const noexcept {
    return replacement_ && !published_ ? replacement_->statement() : std::nullopt;
  }
  [[nodiscard]] std::optional<RollingAccountsV1::Statement> statement(
      const RollingAccountsV1::Key& key) const noexcept {
    return replacement_ && !published_ ? replacement_->statement(key) : std::nullopt;
  }
private:
  Retirement()=default;
  Retirement(const Retirement&)=delete;
  Retirement& operator=(const Retirement&)=delete;
  struct Part {
    std::weak_ptr<const Group::History> history;
    U rows,fills;
    std::optional<DailySegment> daily{};
    std::vector<U> terminal{};
  };
  struct Pin {
    // Keep the segment charged until preparation has released these pins.
    std::shared_ptr<const Group> group;
    // Alias only the preallocated, immutable prefix, never vector metadata.
    std::shared_ptr<const U[]> sequence;
  };
  // Destroyed last. Credits cannot be reused before the stopped writers
  // have joined and the background worker has freed their segment storage.
  std::shared_ptr<Reclamation> reclaim_;
  std::vector<Segment> retired_;
  std::vector<Part> parts_;
  std::vector<Pin> pins_;
  std::weak_ptr<const RollingAccountsV1> prior_;
  std::shared_ptr<const RollingAccountsV1> replacement_;
  std::vector<Position> positions_;
  struct Adjustment { Replay::Funding terms; U deduct{},available{}; };
  std::vector<Adjustment> adjustments_;
  U consumer_{},last_fill_{};
  bool attempted_{},published_{};
};
}
