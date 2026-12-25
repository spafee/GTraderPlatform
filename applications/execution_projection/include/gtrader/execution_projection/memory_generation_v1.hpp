#pragma once

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/contracts/market_reference_v1.hpp>
#include <unistd.h>
#include <algorithm>
#include <optional>

namespace gtrader::execution_projection {

// Single-threaded cold simulation only. The caller supplies independently
// verified finality and isolation. Reopen the archive in the issued scope.
// A window is a quantity allocation, never an external send permit.
// Narrow offline model: a surviving sole issuer, one buy-to-open instrument,
// one lot per order, fixed prices, margin and commission. No outstanding orders
// or corrections can cross this cut. The account never becomes flat.
class MemoryGenerationV1 {
  using Word=std::uint64_t;
  using Fact=MemoryRouteFactV1;
  using Kind=MemoryRouteKindV1;
public:
  struct Window {
    MemoryScopeV1 scope;
    Word base,count;
    bool operator==(const Window&) const=default;
  };
  struct Cut {
    Window window;
    Word position,available,reserved;
    bool isolated,final;
  };
  struct Policy {
    MemoryScopeV1 scope;
    Word limit,slots,cash,margin,commission;
    Word first_plan,first_intent,first_order,first_reservation,first_submit,first_fill;
    std::int64_t limit_ticks,fill_ticks;
    // Cold coordinator identity for a reconciled overnight opening. The
    // window model tracks only incremental positions inside the new day.
    struct Opening {
      Word cut_id{},previous_day{},position{},reserved{},available{},cash_cap{},gross_limit{};
      bool operator==(const Opening&) const=default;
    };
    Opening opening{};
    Word working_capacity{default_daily_order_slots_v1};
    // Late adjustments must not move the already reserved event ID range.
    Word event_span() const {return opening.cut_id ? opening.gross_limit : limit;}
  };
private:
  const pid_t issuer_=::getpid();
  Policy policy_;
  const Word cost_;
  MemoryScopeV1 scope_;
  Word limit_;
  const Word size_;
  Word position_{},available_;
  bool issued_{};
public:
  explicit MemoryGenerationV1(Policy p):policy_(p),cost_(p.margin+p.commission),
      scope_(p.scope),limit_(p.limit),size_(p.slots),available_(p.cash) {}
  MemoryGenerationV1(const MemoryGenerationV1&)=delete;
  [[nodiscard]] std::optional<Window> issue() {
    const auto& p=policy_;
    if (::getpid()!=issuer_ || issued_ || !size_ || size_>maximum_daily_order_slots_v1 || !p.margin || !p.commission ||
        cost_<p.margin || limit_-position_<size_ || available_/cost_<size_ ||
        p.fill_ticks<=0 || p.fill_ticks>p.limit_ticks ||
        !scope_.epoch || !scope_.feed_epoch || scope_.epoch==UINT64_MAX ||
        scope_.feed_epoch==UINT64_MAX || !scope_.tenant_id || !scope_.account_id ||
        !scope_.instrument_id || !scope_.venue_id || !scope_.venue_session_id ||
        !scope_.producer_id || !scope_.partition_key || !scope_.trading_day ||
        scope_.trading_day>UINT32_MAX ||
        !contracts::TradingDayV1{1,1,static_cast<std::uint32_t>(scope_.trading_day)}.valid() ||
        !scope_.book_id || !scope_.feed_id || !scope_.feed_partition) return {};
    for (Word first:{p.first_plan,p.first_intent,p.first_order,p.first_reservation,
                     p.first_submit,p.first_fill})
      if (!first || first>UINT64_MAX-(position_+size_-1)) return {};
    issued_=true;
    return Window{scope_,position_,size_};
  }
  [[nodiscard]] bool matches(const Cut& c,std::span<const Fact> rows) const {
    return check(c,rows,false);
  }
private:
  friend class GenerationIssuerV1;
  // The issuer accounts for older holds separately. Only the final submit
  // may still be working. All preceding pairs must be complete.
  enum class Stream { Archive,Counter,Late };
  bool check(const Cut& c,std::span<const Fact> rows,bool working,
             Stream stream=Stream::Archive,bool interleaved=false) const {
    const bool archive=stream==Stream::Archive,late=stream==Stream::Late;
    const auto length=2*size_+late-(archive && working);
    if (::getpid()!=issuer_ || !issued_ || !c.isolated || !c.final || c.reserved!=Word(working) ||
        c.window!=Window{scope_,position_,size_} || rows.size()!=length ||
        c.position!=position_+size_-working || c.available!=available_-cost_*size_) return false;
    // Daily private facts may interleave the two ordered streams. Each
    // submit must precede its report. Exact length and per-row equality
    // still cover every fact, including acceptance before a late fill.
    if (interleaved && archive) return false;
    Word submit=0,report=0;
    for (Word i=0;i<size_;++i) {
      if (interleaved) {
        while (submit<length && rows[submit].kind!=Kind::Submit) ++submit;
        while (report<length && rows[report].kind==Kind::Submit) ++report;
        if (submit>=report || report>=length) return false;
      } else {
        submit=2*i;
        report=submit+1;
      }
      const auto k=position_+i;
      const auto& p=policy_;
      const ems::RoutePlanV1 plan{p.first_plan+k,p.first_intent+k,scope_.tenant_id,
          scope_.account_id,p.first_order+k,1,p.first_reservation+k,scope_.venue_id,
          scope_.instrument_id,1,i+1,contracts::Side::Buy,p.limit_ticks,scope_.venue_session_id};
      if (rows[submit++]!=Fact{archive ? 2*i+1 : 0,Kind::Submit,plan,i+1,0,p.first_submit+k,0,0,1})
        return false;
      if (i+1==size_ && (working || late)) {
        if (archive) continue;
        // The private stream must include positive acceptance. Reserve a
        // disjoint event range so the later fill retains its original ID.
        if (p.first_fill>UINT64_MAX-p.event_span() || p.first_fill+p.event_span()>UINT64_MAX-k ||
            rows[report++]!=Fact{0,Kind::Accepted,plan,i+1,i+2,p.first_fill+p.event_span()+k})
          return false;
        if (working) continue;
      }
      const bool delayed=late && i+1==size_;
      if (report>=length || rows[report++]!=Fact{archive ? 2*i+2 : 0,Kind::Fill,plan,i+1,
          i+2+delayed,p.first_fill+k,k+1,0,1,p.fill_ticks}) return false;
    }
    return true;
  }
public:
  // A span alone cannot prove which account, epoch or file was opened.
  // Failure leaves the outstanding window locked for reconciliation.
  [[nodiscard]] bool seal(const Cut& c,std::span<const Fact> venue,
                          const std::filesystem::path& path) {
    if (!matches(c,venue)) return false;
    MemorySidecarV1 archive(path,scope_,MemorySidecarOpenModeV1::RecoverExisting);
    if (!std::ranges::equal(venue,archive.facts()) || !archive.healthy()) return false;
    position_=c.position;
    available_=c.available;
    ++scope_.epoch;
    ++scope_.feed_epoch;
    issued_=false;
    return true;
  }
  Word position() const {return position_;}
  Word available() const {return available_;}
};

} // namespace gtrader::execution_projection
