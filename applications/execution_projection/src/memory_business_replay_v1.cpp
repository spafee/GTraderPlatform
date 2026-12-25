#include "memory_business_internal.hpp"
#include "counter_cash_v1.hpp"

namespace gtrader::execution_projection {
using namespace business;
using Group=MemoryBusinessGroupV1;
using Replay=Group::Replay;

// Indices refer only to our immutable, independently verified input image.
// No historical Fact can be retrieved via the public cursor.
struct Replay::Domain {
  std::vector<Row> image;
  std::unique_ptr<Group> owner;
  std::unique_ptr<runtime::OwnerReplayV1<Word,Word>> timeline;
  std::optional<SettlementEvent> observation;
  Word pins{};
  std::vector<Word> filled;

  bool apply(const runtime::EventEnvelopeV1& envelope,Word index,runtime::BusinessClockV1 clock) {
    observation.reset();
    const auto& saved=image[index];
    const auto event=Event::decode(saved.input);
    if (event.now!=clock.now_ns() || envelope.event_id!=pins+index+1 ||
        owner->history_->rows.size()!=index) return false;
    // Inputs have passed private replay and exact byte comparison at open.
    const auto executed=[&](Word lane) {
      const auto& view=owner->lanes_[lane]->view;
      return view.internal+view.external;
    };
    const auto first_before=executed(event.lane);
    const auto peer_before=event.op==Op::Pair ? executed(event.peer) : 0;
    const auto result=owner->turn(event);
    if (owner->history_->rows.size()!=index+1) return false;
    SettlementEvent next{owner->history_->config.group,envelope.event_id,event.now,
        owner->generation_,owner->day_,result,{},{}};
    const auto leg=[&](Word lane)->std::optional<SettlementLeg> {
      const auto& p=*owner->lanes_[lane];
      const auto& s=p.cfg.scope;
      const auto balance=owner->balance(lane);
      const auto held=owner->account_reserved(s.account_id);
      const auto position=owner->position(s.account_id,s.venue_id,s.instrument_id);
      if (!balance || !held || *held>p.cfg.limit || !position) return {};
      return SettlementLeg{s.account_id,s.venue_id,s.instrument_id,p.order,p.reservation,
          *held,p.cfg.limit-*held,*position,*balance};
    };
    // Control events and no-signal observations do not book an order.
    if (event.op!=Op::Close && event.op!=Op::Revoke && result!=Step::Observed) {
      next.primary=leg(event.lane);
      if (!next.primary) return false;
    }
    if (event.op==Op::Pair) {
      next.peer=leg(event.peer);
      if (!next.peer) return false;
    }
    const auto update=[&](Word lane,Word before) {
      auto& gross=filled[owner->lanes_[lane]->account];
      const auto after=executed(lane);
      if (gross<before || after>UINT64_MAX-(gross-before)) return false;
      gross=gross-before+after;
      return true;
    };
    if (!update(event.lane,first_before) || (event.op==Op::Pair && !update(event.peer,peer_before)))
      return false;
    observation=next;
    return true;
  }

  std::string_view compare(Word index) const {
    const auto& got=owner->history_->rows.back();
    const auto& expected=image[index];
    if (got.input!=expected.input) return "input";
    if (got.result[0]!=expected.result[0]) return "step";
    if (got.result!=expected.result) return "balance_or_request";
    return {};
  }
};

Replay::Replay():domain_(std::make_unique<Domain>()) {}
Replay::~Replay()=default;

std::unique_ptr<Replay> Replay::open(const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,const runtime::ReplaySealV1& seal) try {
  if (runtime::HotPathIoScopeV1::active()) return {};
  Budget budget;
  if (!budget.compute(config) || seal.manifest!=manifest(config.group)) return {};
  // Bound the second immutable image, cursor records and validation maps.
  // The two reconstructed owners are never alive together.
  if (seal.cut.attempted>(budget.ceiling-budget.bytes)/(sizeof(Row)+640)) return {};
  auto original=std::unique_ptr<Group>(new Group(config));
  if (!original->restore(path,seal,nullptr) || original->history_->rows.empty()) return {};
  auto result=std::unique_ptr<Replay>(new Replay);
  auto& d=*result->domain_;
  d.pins=original->writer_->pins.size();
  d.image.reserve(original->history_->rows.size());
  for (Word i=0;i<original->history_->rows.size();++i)
    d.image.push_back(original->history_->rows[i]);
  original.reset();
  std::vector<runtime::OwnerRecordV1<Word,Word>> records;
  records.reserve(d.image.size());
  const auto scope=config.group;
  for (Word i=0;i<d.image.size();++i) {
    const auto& input=d.image[i].input;
    const auto id=d.pins+i+1;
    runtime::EventEnvelopeV1 envelope{id,scope.tenant,scope.partition,scope.generation,
                                     id,input[1]+1,input[0],1};
    records.push_back({scope,envelope,i+1,input[2],input[2],i,i});
  }
  d.timeline=std::make_unique<runtime::OwnerReplayV1<Word,Word>>(
      scope,runtime::ReplayCutV1{scope,d.image.size(),0},records);
  if (d.timeline->difference()) return {};
  d.owner.reset(new Group(config));
  if (!d.owner->initialize()) return {};
  d.filled.resize(d.owner->reserved_.size());
  return result;
} catch (...) { return {}; }

std::unique_ptr<Group> Replay::resume_reports(std::unique_ptr<Replay> snapshot,
    const std::filesystem::path& final_archive,const runtime::ReplaySealV1& final_seal,
    const std::filesystem::path& next) try {
  if (runtime::HotPathIoScopeV1::active() || !snapshot || !snapshot->complete() || next.empty())
    return {};
  auto owner=std::move(snapshot->domain_->owner);
  snapshot.reset();
  if (!owner->restore(final_archive,final_seal,nullptr)) return {};
  owner->reports_only_=true;
  if (!owner->start_writer(next,{})) return {};
  return owner;
} catch (...) { return {}; }

std::optional<Group::SettlementEvent> Replay::step() {
  auto& d=*domain_;
  if (!d.owner->on_owner() || !d.timeline->step(d)) return {};
  return d.observation;
}
bool Replay::warm_to(Word ordinal) {
  auto& d=*domain_;
  return d.owner->on_owner() && d.timeline->warm_to(d,ordinal);
}
void Replay::advance(Word elapsed,std::uint32_t speed) {
  auto& d=*domain_;
  if (d.owner->on_owner()) d.timeline->advance(d,elapsed,speed);
}
std::optional<Group::SettlementEvent> Replay::current() const {
  const auto& d=*domain_;
  if (!d.owner->on_owner() || d.timeline->difference()) return {};
  return d.observation;
}
std::optional<Replay::Cash> Replay::funds(const Funding& terms) const {
  const auto& d=*domain_;
  if (!d.owner->on_owner() || !d.observation || d.timeline->difference() ||
      terms.group!=d.observation->group || !terms.currency.valid()) return {};
  const auto account=d.owner->accounts_.find({terms.account});
  if (!account) return {};
  for (const auto& route:d.owner->history_->config.partitions)
    if (route.scope.account_id==terms.account && route.reference.currency!=terms.currency)
      return {};
  const auto lots=d.filled[*account],working=d.owner->reserved_[*account];
  const auto result=detail::counter_cash({terms.opening_balance,terms.margin_per_lot,terms.fee_per_lot},
                                       lots,working,detail::PendingFees::ReserveWorking);
  if (!result) return {};
  return Cash{d.observation->archive_ordinal,lots,working,result->balance,result->available,
              result->used,result->frozen,result->commission,result->frozen_commission};
}

runtime::ReplayDifferenceV1 Replay::difference() const {
  if (!domain_->owner->on_owner()) return {0,"thread"};
  return domain_->timeline->difference();
}
bool Replay::complete() const {
  return domain_->owner->on_owner() && domain_->timeline->complete();
}
} // namespace gtrader::execution_projection
