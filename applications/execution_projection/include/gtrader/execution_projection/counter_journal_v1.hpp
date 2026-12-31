#pragma once

#include <gtrader/execution_projection/counter_evidence_v1.hpp>
#include <gtrader/runtime/owner_archive_v1.hpp>
#include <algorithm>
#include <bit>
#include <span>
#include <utility>

namespace gtrader::execution_projection::counter {

// GOA1 supplies the framing and checksums. These words describe only the
// counter boundary. IDs carry an explicit length and ten big-endian words.
struct CounterCodecV1 {
  static constexpr bool ordinal_envelope=true;
  static constexpr U domain=0x434a5631,schema=1;
  static constexpr std::size_t width=28+3*11+24+4+18;
  using Words=std::array<U,width>;
  using Risk=CounterPositionRiskV1;

  static bool valid(const CounterEventV1& e) noexcept {
    return e.action>=CounterActionV1::Bind && e.action<=CounterActionV1::Retire &&
        (e.action!=CounterActionV1::AmendNotice || e.state<=U(AmendState::Rejected)) &&
        e.origin>=CounterOriginV1::Owner && e.origin<=CounterOriginV1::Query &&
        U(e.vendor)<=U(Vendor::Fix) && U(e.offset)<=U(Offset::Net) &&
        (e.side==Side{} || e.side==Side::Buy || e.side==Side::Sell) &&
        (U(e.initial.close_rule)<=U(Risk::CloseRule::TodayFirst) ||
         (e.initial.close_rule==Risk::CloseRule::NetYesterdayFirst &&
          e.action==CounterActionV1::Bind && e.vendor==Vendor::Tap)) &&
        (e.action!=CounterActionV1::OrderNotice || e.state<=U(State::CancelPending)) &&
        (e.action!=CounterActionV1::QueryEvidence || e.state<=U(Query::Trade)) &&
        (e.action!=CounterActionV1::Failure || e.state==U(MemoryRouteKindV1::Submit) ||
          e.state==U(MemoryRouteKindV1::CancelRequest));
  }

  Words encode(const CounterEventV1& e,const CounterViewV1& v) const noexcept {
    Words words{};
    encode_into(words,e,v);
    return words;
  }

  void encode_into(std::span<U,width> words,const CounterEventV1& e,
                   const CounterViewV1& v) const noexcept {
    auto at=words.begin();
    const auto put=[&](auto... values) { ((*at++=U(values)),...); };
    const auto& s=e.scope;
    put(e.action,e.origin,s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,
        s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,s.feed_partition,
        s.feed_epoch,e.vendor,e.segment,e.route,e.connection,e.order,e.event,e.sequence,e.target,
        e.cancel,e.lots,std::bit_cast<U>(e.ticks),e.side,e.offset);
    for (auto bytes:{e.reference.view(),e.system.view(),e.execution.view()}) {
      put(bytes.size());
      std::fill_n(at,10,U{}); // IDs are packed with OR and padded with zeroes.
      for (std::size_t i=0;i<bytes.size();++i)
        at[i/8]|=U(static_cast<unsigned char>(bytes[i]))<<(56-8*(i%8));
      at+=10;
    }
    const auto& i=e.initial;
    const auto& f=e.finality;
    put(static_cast<unsigned char>(e.server),e.revision,e.predecessor,e.correction,e.producer,
        e.epoch,e.day,e.opening,e.margin,e.fee,i.long_today,i.long_yesterday,i.short_today,
        i.short_yesterday,i.close_rule,f.last_event,f.filled,f.cut,f.absent,f.late_window_closed,
        e.state,e.cumulative,e.request,e.published,
        std::bit_cast<std::uint32_t>(e.front),std::bit_cast<std::uint32_t>(e.session),
        static_cast<unsigned char>(e.native_state),static_cast<unsigned char>(e.native_submit));
    put(v.held,v.filled,v.commission,v.used_margin,v.frozen_margin,v.frozen_fees,
        v.available,std::bit_cast<U>(v.position));
    for (const auto& b:{v.longs,v.shorts})
      put(b.today,b.yesterday,b.frozen_today,b.frozen_yesterday,b.pending_open);
  }

  bool decode(std::span<const U> words,CounterEventV1& event,CounterViewV1& view) const noexcept {
    if (words.size()!=width) return false;
    auto at=words.begin();
    const auto get=[&] { return *at++; };
    CounterEventV1 e{};
    e.action=CounterActionV1(get());
    e.origin=CounterOriginV1(get());
    e.scope={get(),get(),get(),get(),get(),get(),get(),get(),get(),get(),get(),get(),get()};
    const auto vendor=get();
    if (vendor>U(Vendor::Fix)) return false;
    e.vendor=Vendor(vendor);
    const auto take=[&](auto&... fields) { ((fields=get()),...); };
    take(e.segment,e.route,e.connection,e.order,e.event,e.sequence,e.target,e.cancel,e.lots);
    e.ticks=std::bit_cast<Amount>(get());
    const auto side=get(),offset=get();
    if (side>U(Side::Sell) || offset>U(Offset::Net)) return false;
    e.side=Side(side);
    e.offset=Offset(offset);
    for (auto* id:{&e.reference,&e.system,&e.execution}) {
      const auto length=get();
      std::array<char,80> bytes;
      if (length>bytes.size()) return false;
      // Validate the unused low bytes of the last big-endian word and
      // all subsequent padding words without unpacking the full 80 bytes.
      const auto tail=length%8;
      if (tail && (at[length/8]<<(8*tail))) return false;
      for (auto i=(length+7)/8;i<10;++i) if (at[i]) return false;
      for (std::size_t i=0;i<length;++i) {
        auto byte=static_cast<unsigned char>(at[i/8]>>(56-8*(i%8)));
        bytes[i]=std::bit_cast<char>(byte);
      }
      at+=10;
      *id=Id(Text(bytes.data(),length));
      if (id->view().size()!=length) return false; // Id rejected an embedded NUL.
    }
    const auto server=get();
    if (server>255) return false;
    e.server=std::bit_cast<char>(static_cast<unsigned char>(server));
    auto& i=e.initial;
    take(e.revision,e.predecessor,e.correction,e.producer,e.epoch,e.day,e.opening,e.margin,e.fee,
         i.long_today,i.long_yesterday,i.short_today,i.short_yesterday);
    const auto rule=get();
    if (rule>U(Risk::CloseRule::NetYesterdayFirst)) return false;
    i.close_rule=Risk::CloseRule(rule);
    auto& f=e.finality;
    take(f.last_event,f.filled,f.cut);
    const auto absent=get(),closed=get();
    if (absent>1 || closed>1) return false;
    f.absent=absent;
    f.late_window_closed=closed;
    take(e.state,e.cumulative,e.request,e.published);
    const auto front=get(),session=get(),state=get(),submit=get();
    if (front>UINT32_MAX || session>UINT32_MAX || state>255 || submit>255) return false;
    e.front=std::bit_cast<int>(std::uint32_t(front));
    e.session=std::bit_cast<int>(std::uint32_t(session));
    e.native_state=std::bit_cast<char>(static_cast<unsigned char>(state));
    e.native_submit=std::bit_cast<char>(static_cast<unsigned char>(submit));
    if (!valid(e)) return false;
    CounterViewV1 v{};
    take(v.held,v.filled,v.commission,v.used_margin,v.frozen_margin,v.frozen_fees,v.available);
    v.position=std::bit_cast<Amount>(get());
    for (auto* b:{&v.longs,&v.shorts})
      take(b->today,b->yesterday,b->frozen_today,b->frozen_yesterday,b->pending_open);
    if (at!=words.end()) return false;
    event=e;
    view=v;
    return true;
  }
};

// Single producer. Only the background thread calls the archive writer.
// Finish and destroy on the cold path after the last owner callback.
class CounterJournalV1 final:public ICounterEvidenceV1 {
public:
  // Volatile owner-side diagnostic. The writer may advance between the
  // failed enqueue and these observations. They cannot authorize replay.
  struct FirstMiss {
    U ordinal,segment,route,order;
    CounterActionV1 action;
    CounterOriginV1 origin;
    U confirmed,queued;
  };
  // The most recent owner admission check denied for queue space.
  // The cursor identifies the sample, not a lost row or a retry right.
  struct AdmissionPressure {
    U attempted,queued,limit;
  };
private:
  std::optional<FirstMiss> missed_;
  const runtime::ReplayManifestV1 manifest_;
  runtime::OwnerRecorderV1<CounterEventV1,CounterViewV1> recorder_;
  std::atomic<bool> stopped_{false};
  runtime::ArchiveDiagnosticV1 pending_,diagnostic_;
  runtime::ArchiveResultV1 result_;
  runtime::AsyncArchiveWorkerV1 writer_;
  // The remaining physical slots stay available to append() for in-flight work.
  const std::size_t admission_limit_;
  U last_{1};
  bool rejected_{};
  mutable std::optional<AdmissionPressure> pressure_;

  bool room(U n,bool admission) const noexcept {
    if (!recorder_.on_owner_thread() || !n || n>admission_limit_ || rejected_ || !writable()) return false;
    const auto cut=recorder_.cut();
    if (cut.first_loss || n>UINT64_MAX-cut.attempted) return false;
    // The consumer may drain before diagnostics run. Keep the exact depth
    // used here, excluding rows already handed to the writer.
    const auto queued=recorder_.pending();
    if (queued<=admission_limit_-n) return true;
    if (admission) pressure_=AdmissionPressure{cut.attempted,queued,admission_limit_};
    return false;
  }

  void stop() {
    writer_.request_stop();
    stopped_.store(true,std::memory_order_release);
    writer_.join();
    diagnostic_=pending_;
  }
public:
  CounterJournalV1(runtime::ReplayManifestV1 manifest,std::size_t capacity,
                   std::filesystem::path path,runtime::JournalCommitIoV1 io={},
                   std::size_t inflight_rows=0)
      :manifest_(manifest),recorder_(manifest.scope,capacity),
       admission_limit_(capacity>inflight_rows ? capacity-inflight_rows : 0) {
    if (runtime::HotPathIoScopeV1::active() || !manifest.valid() || !admission_limit_ ||
        manifest.domain!=CounterCodecV1::domain || manifest.schema!=CounterCodecV1::schema ||
        path.empty()) {
      stopped_.store(true);
      writer_.fail();
      return;
    }
    writer_.start([this,manifest,path=std::move(path),io](auto& worker) {
      if (!worker.confirm(0,0)) return false;
      // Keep small queues responsive. For large rings leave at least
      // eight normal bursts of admission headroom before opting in.
      constexpr auto burst=runtime::ArchiveBatchV1::Burst;
      const auto idle=admission_limit_>=8*static_cast<unsigned>(burst) ?
          runtime::ArchiveIdleV1::Coalesce : runtime::ArchiveIdleV1::Immediate;
      result_=runtime::archive_owner_v1(path,manifest,recorder_,stopped_,CounterCodecV1{},io,
                                        pending_,&worker,burst,idle);
      return result_.status==runtime::ArchiveStatusV1::Sealed;
    });
  }
  ~CounterJournalV1() override { stop(); }

  // Reserve and submit are adjacent in the common path. Keep the next
  // two slots resident without changing callbacks, timestamps or ordering.
  void warm_next() const noexcept override { recorder_.warm_producer(2); }
  // Owner-only. Read the cursor before queue depth. Any intervening drain
  // can only enlarge the conservative range awaiting confirmation.
  [[nodiscard]] std::optional<runtime::ArchiveExposureV1> exposure() const noexcept {
    if (!recorder_.on_owner_thread()) return {};
    const auto cursor=writer_.progress();
    return runtime::ArchiveExposureV1::observe(recorder_.cut(),cursor,recorder_.pending());
  }
  struct Review {
    runtime::ReplayManifestV1 source;
    runtime::ReplayCutV1 cut;
    runtime::ArchiveExposureV1 exposure;
    bool fault;
    U outstanding() const noexcept {return cut.attempted-exposure.confirmed;}
  };
  // Owner-side supervisor sample. Keep it outside the archive. An observed
  // writer loss can never be cleared by a later sample of queue depth.
  [[nodiscard]] std::optional<Review> monitor() const noexcept {
    const auto sample=exposure();
    if (!sample) return {};
    return Review{manifest_,cut(),*sample,failed() || rejected_ || bool(sample->rejected)};
  }
  [[nodiscard]] std::optional<FirstMiss> first_miss() const noexcept {
    if (!recorder_.on_owner_thread() || !missed_ || missed_->ordinal!=cut().first_loss) return {};
    return missed_;
  }
  [[nodiscard]] auto progress() const noexcept { return writer_.progress(); }
  [[nodiscard]] bool failed() const noexcept override {
    return writer_.state()==runtime::AsyncArchiveWorkerV1::State::Failed;
  }
  [[nodiscard]] bool writable() const noexcept override {
    return !stopped_.load(std::memory_order_acquire) && !failed();
  }
  [[nodiscard]] std::optional<AdmissionPressure> last_admission_pressure() const noexcept {
    if (!recorder_.on_owner_thread()) return {};
    return pressure_;
  }
  [[nodiscard]] bool can_admit() const noexcept override { return room(1,true); }
  [[nodiscard]] bool can_checkpoint(U n) const noexcept override { return room(n,false); }
  bool append(const CounterEventV1& e,const CounterViewV1& v,U now) noexcept override {
    if (!writable()) return false;
    // The recorder latches cross-thread writes without touching its owner cursor.
    if (!recorder_.on_owner_thread()) return recorder_.record({},0,0,e,v);
    if (rejected_) return false;
    const auto s=recorder_.scope();
    const U n=recorder_.cut().attempted+1;
    const runtime::EventEnvelopeV1 envelope{n,s.tenant,s.partition,s.generation,n,e.order,U(e.action)};
    if (!now) now=last_;
    // Keep the offending row in the attempted stream. The runtime rejects
    // it before writing and cannot seal a seemingly successful shorter run.
    rejected_=now<last_ || !CounterCodecV1::valid(e);
    last_=now;
    if (recorder_.record(envelope,now,now,e,v)) return !rejected_;
    // Subsequent rejections advance attempted, but never replace the first
    // owner row that failed to enter the queue. Do not copy native payloads.
    if (!missed_ && n && recorder_.cut().first_loss==n)
      missed_=FirstMiss{n,e.segment,e.route,e.order,e.action,e.origin,
                        writer_.progress().confirmed,recorder_.pending()};
    return false;
  }

  [[nodiscard]] runtime::ArchiveResultV1 finish() {
    if (runtime::HotPathIoScopeV1::active()) return {runtime::ArchiveStatusV1::Forbidden};
    stop();
    return result_;
  }
  // Read the diagnostic only after finish. Inspect cut on owner or after join.
  [[nodiscard]] const runtime::ArchiveDiagnosticV1& diagnostic() const noexcept { return diagnostic_; }
  [[nodiscard]] runtime::ReplayCutV1 cut() const noexcept { return recorder_.cut(); }
};
}
