#pragma once

#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/execution_projection/counter_replay_v1.hpp>
#include <gtrader/execution_projection/counter_routes_v1.hpp>

namespace gtrader::execution_projection::counter {

// Cold join of two independently sealed histories. The caller must supply
// the published tips from outside BOTH files. A match is an observation,
// never a restoration of authority or a replacement for venue receipts.
class CounterAuditV1 final {
  using Replay=MemoryBusinessGroupV1::Replay;
  using Action=CounterActionV1;
  using Step=BusinessStepV1;
  using Key=std::array<U,3>;
public:
  struct Archive {
    std::filesystem::path path;
    runtime::ReplaySealV1 seal;
    U published{};
  };
  struct Segment {
    BusinessGroupConfigV1 config;
    Archive archive;
    // Independently approved day-bucket changes on the successor.
    std::span<const Offset> offsets{};
  };
  struct Retirement {
    // Independently retained keys of confirmed settlements in prefix order.
    std::span<const MemorySettlementDeliveryV1::Key> receipts;
    std::span<const RollingAccountsV1::Mark> marks;
  };
  struct Result {
    U ordinal{},segment{},published{},account{},venue{},instrument{},day{},order{},fills{};
    Id reference,system,execution;
    U still_reserved{};
    Text difference{"incomplete"};
    bool matched() const { return difference.empty(); }
  };
private:
  struct Cursor {
    const Segment* segment;
    std::unique_ptr<Replay> reader;
    U through{};
    std::vector<const CounterEventV1*> fills;
    std::map<Key,const CounterEventV1*> changes;
  };
  static bool valid(const Archive& a) {
    return a.published && a.published==a.seal.cut.attempted && !a.seal.cut.first_loss &&
           !a.seal.manifest.experiment && a.seal.cut.scope==a.seal.manifest.scope;
  }
  static std::optional<Step> expected(const Cursor& c,const CounterEventV1& e) {
    if (c.segment->config.amendment_capacity) {
      if (e.action==Action::Amend) return Step::AmendRequested;
      if (e.action==Action::AmendNotice) {
        if (e.state==U(AmendState::Accepted)) return Step::AmendAccepted;
        if (e.state==U(AmendState::Rejected)) return Step::AmendRejected;
      }
    }
    switch (e.action) {
      case Action::Reserve: return Step::Reserved;
      case Action::Withdraw: return Step::Withdrawn;
      case Action::Submit: return Step::Submitted;
      case Action::Cancel: return Step::CancelRequested;
      case Action::Accepted: case Action::Rejected: case Action::Cancelled:
      case Action::Fill: return Step::Reported;
      case Action::Correct: return Step::Corrected;
      default: return {};
    }
  }
  static Text economic(Cursor& c,const CounterRecordV1& row,const CounterReplayV1::State& state) {
    const auto& e=row.input;
    if (e.published<c.through || e.published>c.segment->archive.published) return "business_cut";
    const auto op=expected(c,e);
    bool matched=false;
    while (c.through<e.published) {
      auto turn=c.reader->step();
      if (!turn || turn->archive_ordinal!=++c.through) return "business_gap";
      if (turn->step==Step::Observed || turn->step==Step::Replay) continue;
      if (!op || turn->step!=*op || c.through!=e.published || !turn->primary ||
          turn->owner_ns!=row.owner_ns || turn->peer) return "business_step";
      const auto& p=*turn->primary;
      if (p.order!=e.order || p.account!=e.scope.account_id || p.venue!=e.scope.venue_id ||
          p.instrument!=e.scope.instrument_id || turn->trading_day!=e.scope.trading_day)
        return "order_identity";
      const auto& b=p.balance;
      const auto& order=state.orders.at({e.segment,e.order});
      if (b.internal || b.external!=order.filled || b.notional_ticks!=order.notional_ticks)
        return "order_economics";
      if (e.action==Action::Amend || e.action==Action::AmendNotice) {
        const auto& a=turn->amendment;
        // A rejected notice carries the previous terms (or none). The
        // corresponding request already pinned the proposed price and size.
        if (a.request!=e.request || a.revision!=e.revision || b.external!=e.cumulative ||
            (*op!=Step::AmendRejected && (a.lots!=e.lots || a.limit_ticks!=e.ticks)))
          return "order_amendment";
      }
      if ((e.action==Action::Withdraw && (b.withdrawn!=e.lots || b.reserved || b.sent)) ||
          (e.action==Action::Submit && !b.sent) || (e.action==Action::Accepted && !b.accepted) ||
          (e.action==Action::Rejected && !b.rejected) ||
          (e.action==Action::Cancelled && !b.cancelled) ||
          ((e.action==Action::Cancel || e.action==Action::Cancelled) && e.cancel!=b.cancel_id))
        return "order_status";
      matched=true;
    }
    if (op && !matched) return "missing_business_step";
    if (e.action==Action::Fill) c.fills.push_back(&e);
    if (e.action==Action::Correct)
      c.changes[{e.scope.venue_id,e.scope.venue_session_id,e.target}]=&e;
    return {};
  }
  static Text settlement(const Cursor& c) {
    const auto lines=c.reader->settlement_lines();
    if (!lines || lines->size()!=c.fills.size()) return "settlement_count";
    U revised=0;
    for (std::size_t i=0;i<lines->size();++i) {
      const auto& line=(*lines)[i];
      const auto& t=line.original;
      const auto& f=*c.fills[i];
      const auto& s=f.scope;
      if (t.account_id!=s.account_id || t.instrument_id!=s.instrument_id ||
          t.venue_id!=s.venue_id || t.venue_session_id!=s.venue_session_id ||
          t.envelope.producer_id!=s.producer_id || t.envelope.partition_key!=s.partition_key ||
          t.envelope.producer_sequence!=f.sequence || t.envelope.event_id!=f.event ||
          t.execution_id!=f.event || line.source_epoch!=s.epoch ||
          t.order_id!=f.order || t.side!=f.side || t.quantity_lots!=f.lots || t.price_ticks!=f.ticks)
        return "settlement_original";
      const auto change=c.changes.find({s.venue_id,s.venue_session_id,f.event});
      const auto* current=&f;
      if (change!=c.changes.end()) {
        current=change->second;
        ++revised;
        if (!line.correction || line.correction->source_event_id!=current->event ||
            line.correction->correction_id!=current->correction ||
            line.correction->revision!=current->revision || current->execution!=f.execution ||
            line.correction->producer_id!=current->producer || line.correction->source_epoch!=current->epoch ||
            line.correction->producer_sequence!=current->sequence) return "settlement_revision";
      } else if (line.correction) return "settlement_extra_revision";
      if (line.effective_lots!=current->lots ||
          line.effective_price_ticks!=(current->lots ? std::optional{current->ticks} : std::nullopt))
        return "settlement_effective";
    }
    return revised==c.changes.size() ? Text{} : "settlement_missing_revision";
  }
public:
  static Result inspect(runtime::ReplayManifestV1 manifest,const Archive& journal,
      std::span<const Segment> segments,std::span<const CounterRoutesV1::Route> routes,
      std::span<const Replay::Funding> funding,const Replay::BudgetPool& pool,U max_records,
      std::span<const Retirement> retirements={},
      const CounterReplayV1::State* candidate=nullptr) try {
    Result out;
    auto fail=[&](Text field) { out.difference=field; return out; };
    if (runtime::HotPathIoScopeV1::active() || !valid(journal) || journal.published>max_records ||
        manifest!=journal.seal.manifest || segments.empty() || routes.empty() ||
        segments.front().config.group!=manifest.scope) return fail("counter_cut");
    const auto rows=runtime::load_owner_archive_v1<CounterEventV1,CounterViewV1>(
        journal.path,manifest,journal.seal,CounterCodecV1{});
    if (!rows) return fail("counter_archive");
    runtime::OwnerReplayV1<CounterEventV1,CounterViewV1> session(
        manifest.scope,journal.seal.cut,*rows);
    CounterReplayV1 domain(manifest,{});
    std::map<U,Cursor> cursors;
    std::map<U,Replay::Funding> terms;
    for (const auto& f:funding)
      if (f.group!=manifest.scope || !terms.emplace(f.account,f).second) return fail("funding");
    std::set<std::pair<U,U>> bound;
    std::map<std::array<U,4>,Amount> positions;
    for (const auto& seg:segments) {
      const auto& a=seg.archive;
      const auto& c=seg.config;
      if ((!seg.offsets.empty() && seg.offsets.size()!=routes.size()) ||
          !valid(a) || a.seal.cut.scope!=c.group || c.partitions.size()!=routes.size() ||
          c.group.tenant!=manifest.scope.tenant || c.group.partition!=manifest.scope.partition ||
          c.group.revision!=manifest.scope.revision) return fail("owner_cut");
      if (c.group.generation==manifest.scope.generation)
        for (std::size_t i=0;i<routes.size();++i)
          if (c.partitions[i].scope!=routes[i].binding.scope) return fail("original_scope");
      auto reader=Replay::open(c,a.path,a.seal,&pool);
      if (!reader || !cursors.emplace(c.group.generation,Cursor{&seg,std::move(reader),0,{},{}}).second)
        return fail("owner_archive");
    }
    std::size_t retiring=0,receipt=0;
    for (const auto& row:*rows) {
      const auto& e=row.input;
      const auto& s=e.scope;
      out.ordinal=row.ordinal; out.segment=e.segment; out.published=e.published;
      out.account=s.account_id; out.venue=s.venue_id; out.instrument=s.instrument_id;
      out.day=s.trading_day; out.order=e.order;
      out.reference=e.reference; out.system=e.system; out.execution=e.execution;
      const auto it=cursors.find(e.segment);
      if (it==cursors.end() || e.route>=routes.size() || !terms.contains(s.account_id))
        return fail("scope");
      auto& cursor=it->second;
      const auto& p=cursor.segment->config.partitions[e.route];
      const auto& approved=routes[e.route];
      const auto& f=terms.at(s.account_id);
      const auto offsets=cursor.segment->offsets;
      const auto offset=offsets.empty()?approved.offset:offsets[e.route];
      if (p.scope!=s || p.reference!=approved.binding.reference || approved.binding.vendor!=e.vendor ||
          f.currency!=p.reference.currency) return fail("binding");
      if (e.action==Action::Reserve) {
        if (p.strategy.lots!=e.lots || p.strategy.side!=e.side) return fail("binding");
        // Replay independently checks the requested and native effects
        // against the pre-reservation book. Never consult today's preference.
        if (approved.trader) {
          if (!approved.trader->matches(approved.binding) || approved.trader->id()!=e.reference ||
              !CounterPositionRiskV1::compatible(approved.initial.close_rule,offset) ||
              (e.state==U(TapTraderModeV1::Mode::FollowProduct) && offset!=e.offset))
            return fail("trader");
        } else if (e.reference || offset!=e.offset) return fail("binding");
      }
      if (e.action==Action::Receipt || e.action==Action::Retire) {
        if (retiring>=retirements.size()) return fail("missing_retirement");
        const auto& proof=retirements[retiring];
        if (e.action==Action::Receipt) {
          if (receipt>=proof.receipts.size() || e.sequence!=proof.receipts.size() ||
              proof.receipts[receipt]!=MemorySettlementDeliveryV1::Key{
                  e.request,cursor.segment->config.group,e.published} ||
              e.published!=cursor.segment->archive.published) return fail("receipt_key");
          ++receipt;
        } else {
          if (receipt!=proof.receipts.size() || e.sequence!=routes.size())
            return fail("receipt_coverage");
          auto verified=e;
          counter_units_v1(verified,p.reference);
          if (e!=verified || std::ranges::count_if(proof.marks,[&](const auto& m) {
                return m.instrument==p.reference.instrument;
              })!=1 || std::ranges::none_of(proof.marks,[&](const auto& m) {
                return m.instrument==p.reference.instrument && m.price_ticks==e.ticks;
              })) return fail("settlement_mark");
          if (e.route+1==routes.size()) {
            ++retiring;
            receipt=0;
          }
        }
      }
      if (e.action==Action::Bind) {
        if (!bound.emplace(e.segment,e.route).second || e.initial!=approved.initial ||
            e.opening!=f.opening_balance || e.margin!=f.margin_per_lot || e.fee!=f.fee_per_lot ||
            e.producer!=p.correction_producer || e.epoch!=p.correction_epoch) return fail("initial");
        if (!cursor.through) cursor.through=e.published;
      }
      if (!bound.contains({e.segment,e.route})) return fail("missing_bind");
      const auto& h=row.event;
      if (h.event_id!=row.ordinal || h.producer_sequence!=row.ordinal ||
          h.producer_id!=manifest.scope.generation || h.correlation_id!=e.order ||
          h.causation_id!=U(e.action)) return fail("counter_envelope");
      if (!session.step(domain)) return fail(session.difference().field);
      if (auto field=economic(cursor,row,domain.state()); !field.empty()) return fail(field);
      if (e.action==Action::Fill) ++out.fills;
      if (!expected(cursor,e)) continue;
      const auto state=cursor.reader->current();
      if (!state || !state->primary) return fail("missing_leg");
      positions[{e.segment,s.account_id,s.venue_id,s.instrument_id}]=state->primary->instrument_position;
      U filled=0,held=0;
      Amount net=0;
      for (const auto& [id,c]:cursors) {
        if (!c.reader->current()) continue;
        // Retired cash has moved to the marked opening book. Contract
        // quantities still include all earlier executions, exactly once.
        if (id>domain.state().retired_through) {
          auto segment_terms=f;
          segment_terms.group=c.segment->config.group;
          auto cash=c.reader->funds(segment_terms);
          if (!cash || cash->filled_lots>UINT64_MAX-filled || cash->working_lots>UINT64_MAX-held)
            return fail("owner_funds");
          filled+=cash->filled_lots;
          held+=cash->working_lots;
        }
        const auto n=positions[{id,s.account_id,s.venue_id,s.instrument_id}];
        if ((n<0 && net<INT64_MIN-n) || (n>0 && net>INT64_MAX-n)) return fail("position_range");
        net+=n;
      }
      if (row.expected.filled!=filled || row.expected.held!=held) return fail("account_lots");
      if (row.expected.position!=net) return fail("net_position");
    }
    if (retiring!=retirements.size() || receipt) return fail("retirement_coverage");
    if (!domain.state().notices_matched()) return fail("unresolved_notice");
    if (!session.complete() || bound.size()!=segments.size()*routes.size()) return fail("coverage");
    for (auto& [id,c]:cursors) {
      out.segment=id;
      while (auto turn=c.reader->step()) {
        if (turn->step!=Step::Replay && turn->step!=Step::Observed) return fail("unpaired_owner");
      }
      if (!c.reader->complete() || c.reader->difference()) return fail("business_tail");
      if (auto field=settlement(c); !field.empty()) return fail(field);
    }
    for (const auto& [account,w]:domain.state().accounts) {
      if (w.filled>w.admitted || w.admitted-w.filled>UINT64_MAX-out.still_reserved)
        return fail("reservation_range");
      out.still_reserved+=w.admitted-w.filled;
    }
    if (candidate && domain.state()!=*candidate) return fail("checkpoint_difference");
    out.difference={};
    return out;
  } catch (...) { return {}; }
  enum class Decision { Freeze, Reconcile, AwaitFreshGrant };
  struct Review {
    Decision decision{Decision::Freeze};
    Result audit{};
    U missing_from{};
  };
  struct Recovery {
    Review review;
    CounterCheckpointV1::Result candidate;
  };
  // Cold recovery after owner quiescence. Both the final owner cutoff and
  // the independently sealed archive are external inputs. An old owner
  // observation never suffices, even when its queue was empty.
  static Review review(const CounterJournalV1::Review& owner,U independent_tip,
      const Archive& journal,std::span<const Segment> segments,
      std::span<const CounterRoutesV1::Route> routes,std::span<const Replay::Funding> funding,
      const Replay::BudgetPool& pool,U max_records,std::span<const Retirement> retirements={},
      const CounterReplayV1::State* candidate=nullptr) {
    Review result;
    const auto& x=owner.exposure;
    if (!independent_tip || owner.cut.scope!=owner.source.scope ||
        owner.source!=journal.seal.manifest || owner.cut.attempted!=independent_tip ||
        x.verified>x.confirmed || x.confirmed>independent_tip ||
        journal.published!=independent_tip || owner.cut.first_loss || x.rejected) {
      if (journal.published<independent_tip) result.missing_from=journal.published+1;
      return result;
    }
    result.audit=inspect(owner.source,journal,segments,routes,funding,pool,max_records,retirements,candidate);
    if (!result.audit.matched() || result.audit.still_reserved) {
      result.decision=Decision::Reconcile;
      return result;
    }
    // A replacement source may prove a failed writer's uncertain range.
    // Require independent coverage; never promote the failed file itself.
    if (owner.fault || x.verified!=independent_tip || x.queued || x.uncertain) {
      result.decision=Decision::Reconcile;
      result.missing_from=x.confirmed<independent_tip ? x.confirmed+1 : 0;
      return result;
    }
    result.decision=Decision::AwaitFreshGrant;
    return result;
  }
  // The controller must supply the separately retained, authenticated
  // receipt and sealed recovery source. The primary's failure never turns
  // an unsealed prefix into a trusted input. Compare the reconstructed
  // state to BOTH native and business evidence before requesting a grant.
  static Recovery recover(const CounterJournalV1::Review& owner,U independent_tip,
      const Archive& replacement,std::span<const Segment> segments,
      std::span<const CounterRoutesV1::Route> routes,std::span<const Replay::Funding> funding,
      const Replay::BudgetPool& pool,CounterCheckpointV1::Budget budget,
      std::span<const Retirement> retirements,const std::filesystem::path& checkpoint,
      const CounterCheckpointV1::Receipt& receipt,const std::filesystem::path& tail) try {
    Recovery result;
    auto restored=CounterCheckpointV1::recover(tail,owner.source,replacement.seal,
                                                budget,checkpoint,&receipt);
    if (!restored.complete || !restored.state.notices_matched()) return result;
    result.review=review(owner,independent_tip,replacement,segments,routes,funding,pool,
                         budget.records,retirements,&restored.state);
    if (result.review.decision!=Decision::Freeze && result.review.audit.matched() &&
        !result.review.audit.still_reserved) {
      result.candidate=std::move(restored);
      result.review.decision=Decision::AwaitFreshGrant;
      result.review.missing_from=0;
    }
    return result;
  } catch (...) {return {};}
};
}
