#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <gtrader/runtime/fixed_index_v1.hpp>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace trading_sim;
using Side=contracts::Side;
using Word=std::uint64_t;

void dense_sparse_and_extreme_keys_survive_rebalancing() {
  runtime::FixedIndexV1<1> zero;
  assert(!zero.size() && !zero.capacity() && !zero.insert({0},1) && !zero.find({0}));
  runtime::FixedIndexV1<2> pairs(5);
  assert(pairs.insert({0,0},0) && pairs.insert({0,UINT64_MAX},11));
  assert(pairs.insert({UINT64_MAX,0},12) && !pairs.insert({0,0},14));
  assert(pairs.size()==3 && pairs.find({0,0})==0 && !pairs.find({1,1}));
  assert(pairs.insert({UINT64_MAX,UINT64_MAX},13) && pairs.insert({1,1},14));
  assert(!pairs.insert({1,2},15) && !pairs.insert({1,1},16));
  assert(pairs.find({0,UINT64_MAX})==11 && pairs.find({UINT64_MAX,0})==12 &&
         pairs.find({UINT64_MAX,UINT64_MAX})==13 && pairs.find({1,1})==14);
  constexpr std::size_t count=65536;
  runtime::FixedIndexV1<1> ascending(count),descending(count),mixed(count);
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  for (std::size_t i=0;i<count;++i) {
    assert(ascending.insert({i},i+1));
    assert(descending.insert({UINT64_MAX-i},i));
    const auto key=(i*40503)%count;
    assert(mixed.insert({key},key+7));
  }
  for (std::size_t i=0;i<count;++i) {
    assert(ascending.find({i})==i+1 && descending.find({UINT64_MAX-i})==i &&
           mixed.find({i})==i+7);
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(ascending.size()==count && !ascending.insert({count},5));
}

RiskOmsCommandV1 request(Word id,Word tenant=1) {
  return {id,id+20,{id,tenant,10,3,7,99,Side::Buy,100,4,0},id,1,id+40};
}

void preload(PreallocatedRiskOmsV1& state,Word tenant,Side side=Side::Buy) {
  assert(state.preload_limit({tenant,10,99},4));
  assert(state.preload_order({tenant,1,1,10,7,99,4,side}));
  assert(state.seal());
}

BoundTradeV1 fill(Word tenant,Side side=Side::Buy) {
  return {{{11,tenant,7,70,1,86,0,1},501,1,1,10,31,7,99,side,2,100},
          86,31,17,41,{tenant,70,7,42,11}};
}

execution::ExecutionCorrectionV2 reverse_fill(Word tenant) {
  execution::ExecutionCorrectionV2 reverse{};
  reverse.source_event_id=14;
  reverse.tenant_id=tenant;
  reverse.venue_id=7;
  reverse.producer_id=70;
  reverse.source_epoch=42;
  reverse.producer_sequence=2;
  reverse.correction_id=900;
  reverse.target_source_event_id=11;
  reverse.target={tenant,7,31,501};
  reverse.revision=1;
  reverse.kind=execution::CorrectionKindV2::Reverse;
  reverse.source_key={tenant,70,7,42,14};
  reverse.target_source_key=fill(tenant).source_key;
  return reverse;
}

void same_address_and_generation_cannot_reuse_a_prepared_result() {
  std::optional<PreallocatedRiskOmsV1> state;
  preload(state.emplace(1,1,1,1,1,17,1,1),1);
  const auto admission=state->prepare(request(1,1));
  assert(state->apply(admission).status==RiskOmsStatusV1::Applied);
  const auto trade=state->prepare_trade(fill(1));
  assert(state->apply_trade(trade)==TradeApplyStatusV1::Applied);
  const auto correction=state->prepare_correction(reverse_fill(1));
  assert(correction.status()==CorrectionApplyStatusV1::Ready);

  // The new tenant visits the same three generations in the same storage.
  preload(state.emplace(1,1,1,1,1,17,1,1),2);
  assert(state->apply(admission).status==RiskOmsStatusV1::StalePrepared);
  assert(state->pristine_for_replay() && !state->hold_view(1,41));
  assert(state->apply(state->prepare(request(1,2))).status==RiskOmsStatusV1::Applied);
  assert(state->apply_trade(trade)==TradeApplyStatusV1::StalePrepared);
  assert(state->grc1_compatible() && !state->has_position_record(1,10,99));
  assert(state->apply_trade(state->prepare_trade(fill(2)))==TradeApplyStatusV1::Applied);
  assert(state->apply_correction(correction)==CorrectionApplyStatusV1::StalePrepared);
  assert(state->position_lots(2,10,99)==2 && state->reserved_lots({2,10,99})==2);
  assert(state->apply_correction(state->prepare_correction(reverse_fill(2)))==
         CorrectionApplyStatusV1::Applied);
  assert(state->position_lots(2,10,99)==0 && state->reserved_lots({2,10,99})==4);
}

void a_fill_and_a_cancel_cannot_share_an_event() {
  for (const bool cancel_first:{false,true}) {
    PreallocatedRiskOmsV1 state(1,1,1,1,1,17,1,1);
    preload(state,1);
    assert(state.apply(state.prepare(request(1))).status==RiskOmsStatusV1::Applied);
    auto trade=fill(1);
    contracts::ExternalCancelConfirmedV1 cancel{
        {11,1,7,70,2,86,101,1},7,31,501,101,10,1,1,41,99,Side::Buy,cancel_first?4U:2U};
    if (cancel_first) {
      assert(state.apply_external_cancel_credential(cancel)==CancelApplyStatusV1::Applied);
      assert(state.prepare_trade(trade).status()==TradeApplyStatusV1::IdempotencyConflict);
      assert(!state.has_position_record(1,10,99) && state.hold_view(1,41)->cancelled_lots==4);
      trade.report.envelope.producer_id=trade.source_key.producer_id=71;
      assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::Applied);
    } else {
      assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::Applied);
      assert(state.apply_external_cancel_credential(cancel)==CancelApplyStatusV1::Conflict);
      assert(!state.hold_view(1,41)->cancel_pending && state.hold_view(1,41)->lots==2);
      assert(state.begin_external_cancel(1,41,101)==CancelRequestStatusV1::Accepted);
      assert(state.apply_external_cancel(cancel)==CancelApplyStatusV1::Conflict);
      cancel.envelope.producer_id=71;
      assert(state.apply_external_cancel(cancel)==CancelApplyStatusV1::Applied);
    }
    assert(state.prepare_trade(trade).status()==TradeApplyStatusV1::Replay);
    assert(state.apply_external_cancel(cancel)==CancelApplyStatusV1::Replay);
    assert(state.hold_view(1,41)->cancelled_lots==2 && state.position_lots(1,10,99)==2);
  }
}

void fills_and_replacements_respect_the_same_admission_price() {
  for (const auto side:{Side::Buy,Side::Sell}) {
    PreallocatedRiskOmsV1 state(1,1,1,1,1,17,2,1);
    preload(state,1,side);
    auto command=request(1);
    command.intent.side=side;
    assert(state.apply(state.prepare(command)).status==RiskOmsStatusV1::Applied);
    auto trade=fill(1,side);
    const auto worse=side==Side::Buy ? 101 : 99;
    const auto better=side==Side::Buy ? 99 : 101;
    trade.report.price_ticks=worse;
    assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::ScopeMismatch);
    assert(state.reserved_lots({1,10,99})==4 && !state.has_position_record(1,10,99));
    trade.report.price_ticks=100;
    assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::Applied);
    trade.report.price_ticks=worse;
    assert(state.prepare_trade(trade).status()==TradeApplyStatusV1::IdempotencyConflict);
    auto replace=reverse_fill(1);
    replace.kind=execution::CorrectionKindV2::Replace;
    replace.replacement=contracts::ReplacementTradeV2{10,99,side,1,1,2,worse};
    assert(state.prepare_correction(replace).status()==CorrectionApplyStatusV1::ScopeMismatch);
    replace.replacement->price_ticks=better;
    assert(state.apply_correction(state.prepare_correction(replace))==CorrectionApplyStatusV1::Applied);
    trade.report.price_ticks=better;
    trade.report.envelope.event_id=trade.source_key.event_id=15;
    trade.report.envelope.producer_sequence=3;
    ++trade.report.execution_id;
    assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::Applied);
    assert(state.position_lots(1,10,99)==(side==Side::Buy ? 4 : -4));
  }
}

void identical_external_ids_are_scoped_and_stale_work_cannot_claim_a_slot() {
  constexpr Word count=512;
  PreallocatedRiskOmsV1 state(count,count,count,count,2*count,17,2*count,count);
  for (Word t=1;t<=count;++t) {
    assert(state.preload_limit({t,10,99},4));
    assert(state.preload_order({t,1,1,10,7,99,4,Side::Buy}));
  }
  assert(state.seal());
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  for (Word t=1;t<=count;++t) {
    const auto stale=state.prepare(request(1,t));
    const auto rejected=request(2,t);
    assert(state.apply(state.prepare(rejected)).status==RiskOmsStatusV1::MissingOrder);
    assert(state.apply(stale).status==RiskOmsStatusV1::StalePrepared);
    const auto result=state.apply(state.prepare(request(1,t)));
    assert(result.admission && result.admission->token==16+t);
    assert(state.prepare(rejected).status()==RiskOmsStatusV1::MissingOrder);
    assert(state.prepare(request(1,t)).status()==RiskOmsStatusV1::Replay);
  }
  for (Word t=count;t>0;--t) {
    const BoundTradeV1 trade{
        {{11,t,7,70,1,86,0,1},501,1,1,10,31,7,99,Side::Buy,2,99},
        86,31,16+t,41,{t,70,7,42,11}};
    const auto stale=state.prepare_trade(trade);
    assert(state.begin_external_cancel(t,41,101)==CancelRequestStatusV1::Accepted);
    assert(state.apply_trade(stale)==TradeApplyStatusV1::StalePrepared);
    assert(state.apply_trade(state.prepare_trade(trade))==TradeApplyStatusV1::Applied);
    auto changed=trade;
    ++changed.source_key.epoch;
    assert(state.prepare_trade(changed).status()==TradeApplyStatusV1::IdempotencyConflict);
    const contracts::ExternalCancelConfirmedV1 cancel{
        {12,t,7,70,2,86,101,1},7,31,10,101,10,1,1,41,99,Side::Buy,2};
    assert(state.apply_external_cancel(cancel)==CancelApplyStatusV1::Applied);
    assert(state.apply_external_cancel_credential(cancel)==CancelApplyStatusV1::Replay);
    auto late=trade;
    late.report.envelope.event_id=late.source_key.event_id=13;
    late.report.envelope.producer_sequence=3;
    ++late.report.execution_id;
    late.report.quantity_lots=1;
    assert(state.apply_trade(state.prepare_trade(late))==TradeApplyStatusV1::Applied);
    assert(state.prepare_trade(trade).status()==TradeApplyStatusV1::Replay);
    execution::ExecutionCorrectionV2 reverse{};
    reverse.source_event_id=14;
    reverse.tenant_id=t;
    reverse.venue_id=7;
    reverse.producer_id=70;
    reverse.source_epoch=42;
    reverse.producer_sequence=4;
    reverse.correction_id=900;
    reverse.target_source_event_id=13;
    reverse.target={t,7,31,502};
    reverse.revision=1;
    reverse.kind=execution::CorrectionKindV2::Reverse;
    reverse.source_key={t,70,7,42,14};
    reverse.target_source_key=late.source_key;
    assert(state.apply_correction(state.prepare_correction(reverse,16+t))==
           CorrectionApplyStatusV1::Applied);
    assert(state.prepare_correction(reverse,16+t).status()==CorrectionApplyStatusV1::Replay);
    // A source position consumed by a correction cannot become a fresh
    // execution even under an unused venue execution ID.
    auto collision=late;
    collision.report.execution_id=503;
    collision.report.envelope.event_id=reverse.source_event_id;
    collision.report.envelope.producer_sequence=reverse.producer_sequence;
    collision.source_key=reverse.source_key;
    assert(state.prepare_trade(collision).status()==TradeApplyStatusV1::IdempotencyConflict);
    assert(state.prepare_correction(reverse,17+t).status()==CorrectionApplyStatusV1::IdempotencyConflict);
    reverse.target.execution_id=501;
    reverse.target_source_event_id=11;
    reverse.target_source_key=trade.source_key;
    ++reverse.correction_id;
    assert(state.prepare_correction(reverse).status()==CorrectionApplyStatusV1::IdempotencyConflict);
    assert(state.hold_view(t,41)->cancelled_lots==2 && state.order_view(t,1)->executed==2);
    assert(state.reserved_lots({t,10,99})==2 && state.position_lots(t,10,99)==2);
  }
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(state.healthy() && !state.order_view(count+1,1) && !state.hold_view(1,42));
}

void a_late_execution_cannot_consume_a_sibling_reservation() {
  PreallocatedRiskOmsV1 state(1,1,2,2,2,17,2,1);
  assert(state.preload_limit({1,10,99},8));
  assert(state.preload_order({1,1,1,10,7,99,8,Side::Buy}));
  assert(state.seal());
  auto other=request(2);
  other.order_id=1;
  assert(state.apply(state.prepare(request(1))).status==RiskOmsStatusV1::Applied);
  assert(state.apply(state.prepare(other)).status==RiskOmsStatusV1::Applied);
  const contracts::ExternalCancelConfirmedV1 cancel{
      {9,1,7,70,1,86,101,1},7,31,10,101,10,1,1,41,99,Side::Buy,4};
  assert(state.apply_external_cancel_credential(cancel)==CancelApplyStatusV1::Applied);
  const BoundTradeV1 late{
      {{11,1,7,70,2,86,0,1},501,1,1,10,31,7,99,Side::Buy,1,99},
      86,31,17,41,{1,70,7,42,11}};
  assert(state.apply_trade(state.prepare_trade(late))==TradeApplyStatusV1::Applied);
  const auto view=state.order_view(1,1);
  assert(view && view->executed==1 && view->external==4 && view->cancelled==3);
  assert(state.hold_view(1,41)->cancelled_lots==3 && state.hold_view(1,42)->lots==4);
  assert(state.position_lots(1,10,99)==1 && state.reserved_lots({1,10,99})==7);
}

void a_later_reservation_cannot_lose_its_cancel_identity() {
  PreallocatedRiskOmsV1 state(1,2,2,2,2);
  assert(state.preload_limit({1,10,99},8));
  assert(state.preload_order({1,1,1,10,7,99,4,Side::Buy}));
  assert(state.preload_order({1,2,1,10,7,99,4,Side::Buy}));
  assert(state.seal());
  assert(state.apply(state.prepare(request(1))).status==RiskOmsStatusV1::Applied);
  assert(state.apply(state.prepare(request(2))).status==RiskOmsStatusV1::Applied);
  assert(state.begin_external_cancel(1,42,101)==CancelRequestStatusV1::Accepted);
  assert(state.begin_external_cancel(1,41,101)==CancelRequestStatusV1::Conflict);
  assert(!state.hold_view(1,41)->cancel_pending);
  assert(state.begin_external_cancel(1,42,101)==CancelRequestStatusV1::Replay);
  assert(state.begin_external_cancel(1,41,102)==CancelRequestStatusV1::Accepted);
}
} // namespace

int main() {
  same_address_and_generation_cannot_reuse_a_prepared_result();
  a_fill_and_a_cancel_cannot_share_an_event();
  fills_and_replacements_respect_the_same_admission_price();
  dense_sparse_and_extreme_keys_survive_rebalancing();
  identical_external_ids_are_scoped_and_stale_work_cannot_claim_a_slot();
  a_late_execution_cannot_consume_a_sibling_reservation();
  a_later_reservation_cannot_lose_its_cancel_identity();
}
