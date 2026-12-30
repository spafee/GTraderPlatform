#pragma once
#include "policy_v2.hpp"
#include "supervisor_v1.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>
#include <variant>

namespace gtrader::continuous_sim {

// Single owner. The writer only receives value copies and has no reference
// to the controller, order slots, counters or settlement capability.
class TelemetryV2 final {
  using U=std::uint64_t;
  using Path=std::filesystem::path;
  using Config=execution_projection::BusinessGroupConfigV1;
  using Supervisor=execution_projection::SupervisorV1;
  using Session=execution_projection::ContinuousTradingV1;
  using Fact=execution_projection::MemoryRouteFactV1;
  using Kind=execution_projection::MemoryRouteKindV1;
  using Correction=execution::ExecutionCorrectionV2;
  using Clock=std::chrono::steady_clock;
  using QueueStatus=runtime::QueueStatusV1;
public:
  enum class Reject { Quote,Submit,Dispatch,Report,Pressure,Cancel };
  static constexpr U queue_capacity=16384,window_size=4096,file_limit=8ULL<<20;
private:
  struct Binding {
    U account,book,venue,instrument,limit,lots;
    std::int64_t threshold;
    contracts::DecimalV1 tick,lot_size,multiplier;
  };
  struct Route { Fact fact; U book,a,b,c,d; };
  struct Revision { Correction change; U book; };
  struct Funds { U account; std::optional<Session::Exposure> exposure; };
  struct Position { U account,venue,instrument; std::optional<std::int64_t> net; };
  struct Totals {
    U orders{},reports{},fills{},cancel_requests{},corrections{},venue_rejects{},invalid_times{},drops{};
    std::array<U,6> rejects{};
  };
  struct Observation {
    std::optional<Session::Monitor> monitor{};
    U switches{},failures{},warnings{},peak_backlog{},peak_pending{},peak_active{},peak_bytes{};
    U pending{},peak_queue{},elapsed_ns{};
    Totals totals{};
    Supervisor::Measurements alarms{};
    U sampled_drops{};
  };
  // A snapshot is much larger than an order. Keep the 100 ms observations
  // in a bounded FIFO and order them with the events via reserved markers.
  static constexpr U observation_capacity=1024;
  struct Snapshot {};
  using Payload=std::variant<Binding,Route,Revision,Funds,Position,Reject,Snapshot>;
  struct Record {
    U sequence,generation,day;
    Payload data;
  };
  static_assert(std::atomic<bool>::is_always_lock_free &&
                std::is_trivially_copyable_v<Record>);
  static_assert(queue_capacity*sizeof(std::optional<Record>)+
                observation_capacity*sizeof(std::optional<Observation>)+
                5*window_size*sizeof(U)<(12ULL<<20));
  const Path dir_;
  const PolicyV2 policy_;
  const U partition_;
  const Clock::time_point start_=Clock::now();
  Clock::time_point next_status_=start_;
  runtime::BoundedSpscQueueV1<Record> queue_{queue_capacity};
  runtime::BoundedSpscQueueV1<Observation> observations_{observation_capacity};
  U sequence_{},generation_{},day_{};
  Observation latest_{};
  bool finished_{}; // Read by the worker only after stop and the final drain.
  bool failed_{}; // Worker-owned until join.
  U written_{};
  runtime::ServiceThreadV1 writer_;

  void send(Payload data,U generation,U day) noexcept {
    if (queue_.try_emplace(Record{++sequence_,generation,day,std::move(data)})!=QueueStatus::Ok)
      ++latest_.totals.drops;
    latest_.peak_queue=std::max<U>(latest_.peak_queue,queue_.pending());
  }

  // Exact nearest ranks over the last delivered, valid orders. Quantiles
  // are computed on the consumer only. Loss remains visible in every status.
  struct Timings {
    std::array<std::array<U,window_size>,4> windows{};
    U valid{};
    void add(const Route& r) noexcept {
      if (r.fact.kind!=Kind::Submit || r.b<r.a || r.c<r.b || r.d<r.c) return;
      const U index=valid++%window_size;
      windows[0][index]=r.b-r.a;
      windows[1][index]=r.c-r.b;
      windows[2][index]=r.c-r.a;
      windows[3][index]=r.d-r.a;
    }
    void write(std::ostream& out) const {
      const auto count=std::min(valid,window_size);
      out<<",\"timed\":"<<valid<<",\"window\":"<<count;
      constexpr std::array names{"a_b","b_c","a_c","a_d"};
      for (std::size_t i=0;i<names.size();++i) {
        out<<",\""<<names[i]<<"_ns\":";
        if (!count) { out<<"null"; continue; }
        auto sorted=windows[i];
        std::sort(sorted.begin(),sorted.begin()+count);
        auto rank=[&](U per_mille) { return sorted[(count*per_mille-1)/1000]; };
        out<<"{\"p50\":"<<rank(500)<<",\"p99\":"<<rank(990)
           <<",\"p999\":"<<rank(999)<<",\"max\":"<<sorted[count-1]<<'}';
      }
    }
  };
  // One buffer per writer, independent of record count. Format all numeric
  // fields without locales and rotate by the bytes actually emitted.
  struct Line {
    std::array<char,4096> bytes;
    std::size_t size{};
    Line& operator<<(std::string_view field) {
      if (field.size()>bytes.size()-size) throw std::length_error("projection line");
      std::copy(field.begin(),field.end(),bytes.data()+size);
      size+=field.size();
      return *this;
    }
    Line& operator<<(char value) { return *this<<std::string_view(&value,1); }
    template<class T> requires std::is_integral_v<T>
    Line& operator<<(T value) {
      auto r=std::to_chars(bytes.data()+size,bytes.data()+bytes.size(),value);
      if (r.ec!=std::errc{}) throw std::length_error("projection number");
      size=std::size_t(r.ptr-bytes.data());
      return *this;
    }
  };
  void header(auto& out,U seq,U gen,U day) const {
    out<<"{\"schema\":2,\"source\":\"offline\",\"version\":\""<<policy_.version
       <<"\",\"tenant\":\"1\",\"partition\":\""<<partition_<<"\",\"generation\":\""
       <<gen<<"\",\"day\":\""<<day<<"\",\"sequence\":\""<<seq<<"\"";
  }
  static void decimal(Line& out,contracts::DecimalV1 value) {
    out<<"{\"coefficient\":\""<<value.coefficient<<"\",\"scale\":"<<unsigned(value.scale)<<'}';
  }
  void emit(Line& out,const Binding& b) const {
    out<<",\"kind\":\"binding\",\"account\":\""<<b.account<<"\",\"book\":\""<<b.book
       <<"\",\"venue\":\""<<b.venue<<"\",\"instrument\":\""<<b.instrument
       <<"\",\"reference_version\":\""<<policy_.reference_version<<"\",\"tick\":";
    decimal(out,b.tick);
    out<<",\"lot_size\":";
    decimal(out,b.lot_size);
    out<<",\"multiplier\":";
    decimal(out,b.multiplier);
    out<<",\"currency\":\"USD\",\"minor_units\":2,\"margin_per_lot\":\""<<policy_.margin
       <<"\",\"fee_per_lot\":\""<<policy_.fee<<"\",\"buy_allowed\":true,\"order_lots\":\""
       <<b.lots<<"\",\"threshold_ticks\":\""<<b.threshold<<"\",\"account_limit_lots\":\""
       <<b.limit<<"\",\"max_order_lots\":\""<<policy_.max_order()<<"\",\"max_account_lots\":\""
       <<policy_.max_account()<<"\",\"valid_from\":\""<<policy_.first()
       <<"\",\"valid_through\":\""<<policy_.last()<<"\",\"policy_source\":\""
       <<(policy_.external() ? "file" : "builtin")<<'"';
  }
  static void emit(Line& out,const Funds& f) {
    out<<",\"kind\":\"funds\",\"account\":\""<<f.account<<"\",\"currency\":\"USD\",\"exposure\":";
    if (!f.exposure) { out<<"null"; return; }
    const auto& e=*f.exposure;
    out<<"{\"held_lots\":\""<<e.held<<"\",\"filled_lots\":\""<<e.filled
       <<"\",\"commission\":\""<<e.commission<<"\",\"used_margin\":\""<<e.used_margin
       <<"\",\"frozen_margin\":\""<<e.frozen_margin<<"\",\"frozen_fees\":\""<<e.frozen_fees
       <<"\",\"available\":\""<<e.available<<"\"}";
  }
  static void emit(Line& out,const Position& p) {
    out<<",\"kind\":\"position\",\"account\":\""<<p.account<<"\",\"venue\":\""<<p.venue
       <<"\",\"instrument\":\""<<p.instrument<<"\",\"net_lots\":";
    if (p.net) out<<'"'<<*p.net<<'"';
    else out<<"null";
  }
  static constexpr std::array reasons{"quote","submit","dispatch","report","pressure","cancel"};
  static void emit(Line& out,Reject cause) {
    out<<",\"kind\":\"refusal\",\"reason\":\""<<reasons[std::size_t(cause)]<<'"';
  }
  static void emit(Line& out,const Revision& revision) {
    const auto& c=revision.change;
    out<<",\"kind\":\"correction\",\"book\":\""<<revision.book<<"\",\"venue\":\""<<c.venue_id
       <<"\",\"venue_session\":\""<<c.target.venue_session_id<<"\",\"execution\":\""
       <<c.target.execution_id<<"\",\"producer\":\""<<c.producer_id<<"\",\"epoch\":\""
       <<c.source_epoch<<"\",\"source_sequence\":\""<<c.producer_sequence
       <<"\",\"correction\":\""<<c.correction_id<<"\",\"prior\":\""<<c.predecessor_revision
       <<"\",\"revision\":\""<<c.revision<<"\",\"change\":\""
       <<(c.kind==execution::CorrectionKindV2::Replace ? "replace" : "reverse")<<'"';
    if (c.replacement) {
      const auto& r=*c.replacement;
      out<<",\"account\":\""<<r.account_id<<"\",\"instrument\":\""<<r.instrument_id
         <<"\",\"order\":\""<<r.order_id<<"\",\"lots\":\""<<r.quantity_lots
         <<"\",\"price_ticks\":\""<<r.price_ticks<<'"';
    }
  }
  static void emit(Line& out,const Route& route) {
    const auto& f=route.fact;
    const auto& p=f.plan;
    constexpr std::array kinds{"invalid","submit","accepted","fill","cancel_request","cancelled","rejected"};
    const auto k=std::size_t(f.kind);
    out<<",\"kind\":\""<<kinds[k<kinds.size() ? k : 0]<<"\",\"account\":\""<<p.account_id
       <<"\",\"book\":\""<<route.book<<"\",\"venue\":\""<<p.venue_id
       <<"\",\"venue_session\":\""<<p.expected_venue_session_id<<"\",\"instrument\":\""
       <<p.instrument_id<<"\",\"order\":\""<<p.order_id<<"\",\"revision\":\""<<p.order_revision
       <<"\",\"reservation\":\""<<p.reservation_id<<"\",\"intent\":\""<<p.intent_id
       <<"\",\"side\":\""<<(p.side==contracts::Side::Buy ? "buy" : "sell")
       <<"\",\"order_lots\":\""<<p.lots<<"\",\"limit_ticks\":\""<<p.limit_price_ticks
       <<"\",\"quote_sequence\":\""<<f.quote_sequence<<"\",\"source_sequence\":\""
       <<f.source_sequence<<"\",\"event\":\""<<f.event_id<<"\",\"lots\":\""<<f.lots<<'"';
    if (f.kind==Kind::Fill)
      out<<",\"execution\":\""<<f.execution_id<<"\",\"price_ticks\":\""<<f.price_ticks<<'"';
    if (f.cancel_request_id) out<<",\"cancel_request\":\""<<f.cancel_request_id<<'"';
    if (f.kind==Kind::Submit)
      out<<",\"a_ns\":\""<<route.a<<"\",\"b_ns\":\""<<route.b<<"\",\"c_ns\":\""
         <<route.c<<"\",\"d_ns\":\""<<route.d<<'"';
  }

  static void write_monitor(std::ostream& out,const Session::Monitor& m) {
    constexpr std::array alarms{"healthy","lagging","failed","isolated","exhausted","protecting"};
    const auto& s=m.state;
    out<<"{\"term\":\""<<s.term<<"\",\"live_segments\":"<<s.live_segments
       <<",\"active_slots\":"<<s.active<<",\"free_slots\":"<<s.available_slots
       <<",\"planned_bytes\":"<<s.planned_bytes<<",\"free_bytes\":"<<m.free_bytes
       <<",\"next_bytes\":"<<m.next_bytes<<",\"free_segments\":"<<m.free_segments
       <<",\"denials\":"<<s.denials<<",\"draining\":"<<m.draining
       <<",\"published_rows\":"<<m.published<<",\"confirmed_rows\":"<<m.confirmed
       <<",\"backlog\":"<<m.backlog<<",\"pending_business\":"<<m.pending_business
       <<",\"high_rows\":"<<m.high_rows<<",\"resume_rows\":"<<m.resume_rows
       <<",\"failed_writers\":"<<m.failed_writers<<",\"protecting\":"<<std::boolalpha<<m.protecting
       <<",\"isolated\":"<<s.isolated<<",\"armed\":"<<s.armed<<",\"fits_next\":"<<m.fits_next
       <<",\"alarm\":\""<<alarms[std::size_t(m.alarm)]<<"\"}";
  }

  // Atomic latest view. A missing or stale view is unknown, never an ACK.
  void status(const Observation& o,U seq,const Timings& timings,const char* state) const {
    const auto temp=dir_/"status.tmp";
    std::ofstream out(temp);
    out.exceptions(std::ios::badbit|std::ios::failbit);
    const auto& t=o.totals;
    header(out,seq,o.monitor ? o.monitor->state.segment : generation_,
           o.monitor ? o.monitor->state.day : day_);
    out<<",\"kind\":\"runtime\",\"state\":\""<<state<<"\",\"orders\":"<<t.orders
       <<",\"elapsed_ns\":\""<<o.elapsed_ns<<"\",\"orders_per_second\":";
    if (o.elapsed_ns) out<<double(t.orders)*1e9/double(o.elapsed_ns);
    else out<<"null";
    out<<",\"corrections\":"<<t.corrections
       <<",\"reports\":"<<t.reports<<",\"fills\":"<<t.fills
       <<",\"cancel_requests\":"<<t.cancel_requests<<",\"venue_rejects\":"<<t.venue_rejects
       <<",\"invalid_times\":"<<t.invalid_times<<",\"dropped\":"<<t.drops
       <<",\"queue_depth\":"<<o.pending<<",\"queue_capacity\":"<<queue_capacity
       <<",\"queue_peak\":"<<o.peak_queue<<",\"peak_backlog\":"<<o.peak_backlog
       <<",\"peak_pending\":"<<o.peak_pending<<",\"peak_active\":"<<o.peak_active
       <<",\"peak_planned_bytes\":"<<o.peak_bytes<<",\"switches\":"<<o.switches
       <<",\"failures\":"<<o.failures<<",\"warnings\":"<<o.warnings<<",\"refusals\":{";
    for (std::size_t i=0;i<reasons.size();++i)
      out<<(i ? "," : "")<<'"'<<reasons[i]<<"\":"<<t.rejects[i];
    // A control tick may precede the first supervisor poll. The final
    // telemetry enqueue can also drop a record after the last poll.
    if (std::any_of(o.alarms.begin(),o.alarms.end(),[](const auto& a){return a.last!=0;})) {
      out<<"},\"alarm_dropped_through\":"<<o.sampled_drops<<",\"alarm_events\":{";
      for (std::size_t i=0;i<Supervisor::names.size();++i)
        out<<(i ? "," : "")<<'"'<<Supervisor::names[i]<<"\":"<<o.alarms[i].events;
      out<<"},\"alarm_details\":{";
      for (std::size_t i=0;i<Supervisor::names.size();++i) {
        const auto& a=o.alarms[i];
        out<<(i ? "," : "")<<'"'<<Supervisor::names[i]<<"\":{\"samples\":"<<a.samples
           <<",\"duration_ns\":"<<a.duration_ns<<",\"peak\":"<<a.peak
           <<",\"last_recovery_ns\":"<<a.last_recovery_ns
           <<",\"active\":"<<(a.active ? "true" : "false")<<'}';
      }
    }
    out<<"},\"monitor\":";
    if (o.monitor) write_monitor(out,*o.monitor);
    else out<<"null";
    timings.write(out);
    out<<"}\n";
    out.close();
    std::filesystem::rename(temp,dir_/"status.json");
  }

  void consume(const std::atomic<bool>& stop) noexcept try {
    if (queue_.bind_consumer()!=QueueStatus::Ok || observations_.bind_consumer()!=QueueStatus::Ok ||
        !std::filesystem::create_directory(dir_)) {
      failed_=true;
      return;
    }
    Timings timings;
    std::ofstream bindings(dir_/"bindings.jsonl"),events;
    bindings.exceptions(std::ios::failbit|std::ios::badbit);
    events.exceptions(std::ios::failbit|std::ios::badbit);
    unsigned page=0;
    U event_bytes=0;
    Line line;
    events.open(dir_/"events-0.jsonl");
    for (;;) {
      const bool done=stop.load(std::memory_order_acquire);
      auto item=queue_.try_take();
      if (item.status==QueueStatus::Empty) {
        if (done) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      if (!item.value) { failed_=true; return; }
      const auto& r=*item.value;
      if (std::holds_alternative<Snapshot>(r.data)) {
        auto o=observations_.try_take();
        if (!o.value) { failed_=true; return; }
        events.flush();
        bindings.flush();
        status(*o.value,r.sequence,timings,"running");
      } else {
        const bool binding=std::holds_alternative<Binding>(r.data);
        line.size=0;
        header(line,r.sequence,r.generation,r.day);
        std::visit([&](const auto& v){
          using T=std::decay_t<decltype(v)>;
          if constexpr (!std::is_same_v<T,Snapshot>) emit(line,v);
          if constexpr (std::is_same_v<T,Route>) timings.add(v);
        },r.data);
        line<<"}\n";
        if (!binding && event_bytes+line.size>file_limit) {
          events.close();
          page^=1;
          events.open(dir_/(page ? "events-1.jsonl" : "events-0.jsonl"));
          event_bytes=0;
        }
        (binding ? bindings : events).write(line.bytes.data(),std::streamsize(line.size));
        if (!binding) event_bytes+=line.size;
      }
      ++written_;
    }
    bindings.close();
    events.close();
    // stop release/acquire transfers ownership of the final snapshot.
    // A full queue cannot hide drops in the final status.
    status(latest_,sequence_+1,timings,finished_ ? "closed" : "aborted");
  } catch (...) { failed_=true; }

  void finish(bool success) {
    if (!writer_.joinable()) return;
    finished_=success;
    latest_.elapsed_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start_).count();
    latest_.pending=0;
    writer_.request_stop();
    writer_.join();
  }

public:
  explicit TelemetryV2(const Path& dir,const Config& c,PolicyV2 policy={})
      :dir_(dir/"telemetry"),policy_(policy),partition_(c.group.partition) {
    if (!policy_.permits(c)) throw std::runtime_error("policy denies trading configuration");
    if (queue_.bind_producer()!=QueueStatus::Ok || observations_.bind_producer()!=QueueStatus::Ok)
      throw std::runtime_error("monitor producer");
    generation_=c.group.generation;
    day_=c.partitions.front().scope.trading_day;
    writer_.start([this](const auto& stop){ consume(stop); });
    for (const auto& p:c.partitions) {
      const auto& i=p.reference.instrument;
      send(Binding{p.scope.account_id,p.scope.book_id,i.venue_id,i.instrument_id,p.limit,
                   p.strategy.lots,p.strategy.threshold_ticks,i.price_tick,i.lot_size,
                   i.contract_multiplier},generation_,day_);
    }
  }
  ~TelemetryV2() { finish(false); }
  void begin(const Config& c) {
    if (!policy_.permits(c) || c.group.partition!=partition_)
      throw std::runtime_error("policy denies segment");
    generation_=c.group.generation;
    day_=c.partitions.front().scope.trading_day;
  }
  void order(const Fact& f,U a,U b,U c,U d,U book) noexcept {
    ++latest_.totals.orders;
    if (b<a || c<b || d<c) ++latest_.totals.invalid_times;
    send(Route{f,book,a,b,c,d},generation_,day_);
  }
  void report(const Fact& f,U generation,U day,U book) noexcept {
    auto& t=latest_.totals;
    if (f.kind==Kind::CancelRequest) ++t.cancel_requests;
    else ++t.reports;
    if (f.kind==Kind::Rejected) ++t.venue_rejects;
    if (f.kind==Kind::Fill) ++t.fills;
    send(Route{f,book,0,0,0,0},generation,day);
  }
  void report(const Correction& change,U generation,U day,U book) noexcept {
    ++latest_.totals.corrections;
    send(Revision{change,book},generation,day);
  }
  void reject(Reject cause,U generation,U day) noexcept {
    ++latest_.totals.rejects[std::size_t(cause)];
    send(cause,generation,day);
  }
  void reject(Reject cause) noexcept { reject(cause,generation_,day_); }
  void account(U id,std::optional<Session::Exposure> value) noexcept {
    send(Funds{id,value},generation_,day_);
  }
  void position(U account,U venue,U instrument,std::optional<std::int64_t> value) noexcept {
    send(Position{account,venue,instrument,value},generation_,day_);
  }
  void sample(const Session::Monitor& m,U switches,U failures,U warnings,
              const Supervisor::Measurements& alarms,U sampled_drops=0) noexcept {
    auto& o=latest_;
    o.monitor=m;
    o.alarms=alarms;
    o.sampled_drops=sampled_drops;
    o.switches=switches;
    o.failures=failures;
    o.warnings=warnings;
    o.peak_backlog=std::max(o.peak_backlog,m.backlog);
    o.peak_pending=std::max(o.peak_pending,m.pending_business);
    o.peak_active=std::max(o.peak_active,m.state.active);
    o.peak_bytes=std::max(o.peak_bytes,m.state.planned_bytes);
    o.pending=queue_.pending();
    const auto now=Clock::now();
    if (now<next_status_) return;
    o.elapsed_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start_).count();
    next_status_=now+std::chrono::milliseconds(100);
    if (queue_.try_reserve(Record{++sequence_,m.state.segment,m.state.day,Snapshot{}})!=QueueStatus::Ok) {
      ++o.totals.drops;
      return;
    }
    if (observations_.try_emplace(o)!=QueueStatus::Ok) {
      (void)queue_.abort_reserved();
      ++o.totals.drops;
      return;
    }
    // The same producer holds a populated reservation until publication.
    if (queue_.publish_reserved()!=QueueStatus::Ok) ++o.totals.drops;
    o.peak_queue=std::max<U>(o.peak_queue,queue_.pending());
  }
  U dropped() const noexcept { return latest_.totals.drops; }
  U written() const noexcept { return writer_.joinable() ? 0 : written_; }
  bool close() {
    if (runtime::HotPathIoScopeV1::active()) return false;
    finish(true);
    return !failed_ && !dropped() && written_==sequence_;
  }
};
} // namespace gtrader::continuous_sim
