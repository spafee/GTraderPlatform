#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/strategy_sim/quote_intent_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>

namespace {
void flip_file_byte(const std::filesystem::path& path,
                    std::streamoff offset) {
  const auto length=std::filesystem::file_size(path);
  assert(offset>=0 && static_cast<std::uintmax_t>(offset)<length);
  std::fstream file(path,std::ios::in|std::ios::out|std::ios::binary);
  assert(file.is_open());
  file.seekg(offset);
  char before{};
  file.get(before);
  assert(file.good());
  const char after=static_cast<char>(static_cast<unsigned char>(before)^1U);
  assert(after!=before);
  file.seekp(offset);
  file.put(after);
  file.flush();
  assert(file.good());
  file.seekg(offset);
  char observed{};
  file.get(observed);
  assert(file.good() && observed==after);
  file.close();
  assert(!file.fail() && std::filesystem::file_size(path)==length);
}
std::string file_bytes(const std::filesystem::path& path) {
  std::ifstream file(path,std::ios::binary);
  assert(file.is_open());
  return {std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
}
}

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-route-outbox-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto x_byte=dir/"x-byte";
  { std::ofstream file(x_byte,std::ios::binary); file.put('X');
    assert(file.good()); }
  flip_file_byte(x_byte,0);
  { std::ifstream file(x_byte,std::ios::binary); char changed{};
    file.get(changed); assert(file.good() && changed!='X'); }
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"orders.omj";
  const auto outbox_path=dir/"route.gro";
  const execution::IngressStreamV1 stream{1,90,7,42};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  {
  risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
  oms::DurableReservationLedger oms(oms_path);
  assert(risk.healthy() && oms.healthy());
  auto sources=execution_flow::open_registered_sources(registry);
  assert(sources && sources->size()==1);
  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market_reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  strategy_sim::QuoteIntentEvaluatorV1 strategy({
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10},
      market_reference);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  const auto candidate=strategy.evaluate(quote,105);
  assert(candidate.intent);
  assert(risk.set_limit({1,10,99},5));
  const auto admission=risk.admit(1,*candidate.intent).admission;
  assert(admission);
  assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  assert(oms.reserve_external(11,1,901,1,801,4)==oms::Status::Ok);
  auto routed=*candidate.intent;
  routed.risk_admission_token=admission->token;
  {
    ems::DurableRouteOutboxV1 outbox(outbox_path);
    assert(outbox.healthy());
    ems::DurableRouteOutboxV1 competing(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(competing.status()==ems::OutboxStatusV1::WriterBusy);
    {
      gtrader::runtime::HotPathIoScopeV1 owner_scope;
      assert(outbox.enqueue(70,routed,*admission,risk,oms,*manifest,registry,
                            *sources,901,1,801)==
             ems::OutboxEnqueueStatusV1::HotPathForbidden);
    }
    assert(!outbox.state(70));
    assert(outbox.enqueue(70,routed,*admission,risk,oms,*manifest,registry,
                          *sources,901,1,801)==
           ems::OutboxEnqueueStatusV1::Ready);
    auto unregistered=stream;
    ++unregistered.epoch;
    assert(outbox.bind_expected_session(70,4001,unregistered,*manifest,
                                        registry)==
           ems::OutboxEnqueueStatusV1::Unavailable);
    assert(outbox.bind_expected_session(70,4001,stream,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.bind_expected_session(70,4001,stream,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Replay);
    assert(outbox.bind_expected_session(70,4002,stream,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Conflict);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    const auto before_claim=file_bytes(outbox_path);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
             ems::OutboxClaimStatusV1::HotPathForbidden);
    }
    assert(file_bytes(outbox_path)==before_claim);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    assert(outbox.enqueue(70,routed,*admission,risk,oms,*manifest,registry,
                          *sources,901,1,801)==
           ems::OutboxEnqueueStatusV1::Replay);
    assert(outbox.enqueue(71,routed,*admission,risk,oms,*manifest,registry,
                          *sources,901,1,801)==
           ems::OutboxEnqueueStatusV1::Conflict);
    auto changed=routed;
    ++changed.limit_price_ticks;
    assert(outbox.enqueue(70,changed,*admission,risk,oms,*manifest,registry,
                          *sources,901,1,801)==
           ems::OutboxEnqueueStatusV1::Conflict);
  }
  const auto reference_path=dir/"reference.grf";
  market_reference::DurableMarketReferenceV1 reference_journal(reference_path);
  assert(reference_journal.healthy());
  assert(reference_journal.publish(1,market_reference)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto cut1=reference_journal.current();
  assert(cut1);
  const strategy_sim::StrategyIntentConfigV1 decision_config{
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10};
  const auto decision_path=dir/"decision.gqd";
  strategy_sim::DurableCandidateReceiptV1 receipt;
  {
    strategy_sim::DurableQuoteDecisionV1 decisions(decision_path,
        decision_config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut1);
    assert(decisions.healthy());
    assert(decisions.evaluate(quote,105).intent);
    const auto issued=decisions.candidate_receipt(0);
    assert(issued);
    receipt=*issued;
    ems::DurableRouteOutboxV1 bound(dir/"decision-bound.gro");
    auto changed=routed;
    ++changed.limit_price_ticks;
    assert(bound.enqueue_decision_bound(75,changed,*admission,risk,oms,
        *manifest,registry,*sources,901,1,801,*cut1,decisions,receipt)==
        ems::OutboxEnqueueStatusV1::Unavailable);
    assert(!bound.state(75));
    assert(bound.enqueue_decision_bound(75,routed,*admission,risk,oms,
        *manifest,registry,*sources,901,1,801,*cut1,decisions,receipt)==
        ems::OutboxEnqueueStatusV1::Ready);
    assert(bound.claim(75,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(bound.claim_bound(75,risk,oms,*manifest,registry,*sources,*cut1)
               .status==ems::OutboxClaimStatusV1::Unavailable);
  }
  {
    strategy_sim::DurableQuoteDecisionV1 decisions(decision_path,
        decision_config,reference_path,
        strategy_sim::DecisionJournalOpenModeV1::RecoverExisting,cut1);
    ems::DurableRouteOutboxV1 bound(dir/"decision-bound.gro",
        ems::OutboxOpenModeV1::RecoverExisting);
    assert(decisions.healthy() && bound.healthy());
    assert(bound.enqueue_decision_bound(75,routed,*admission,risk,oms,
        *manifest,registry,*sources,901,1,801,*cut1,decisions,receipt)==
        ems::OutboxEnqueueStatusV1::Replay);
    auto wrong=receipt;
    ++wrong.record_index;
    assert(bound.enqueue_decision_bound(75,routed,*admission,risk,oms,
        *manifest,registry,*sources,901,1,801,*cut1,decisions,wrong)==
        ems::OutboxEnqueueStatusV1::Conflict);
    assert(bound.claim_decision_bound(75,risk,oms,*manifest,registry,*sources,
        *cut1,decisions,wrong).status==
        ems::OutboxClaimStatusV1::Unavailable);
    const auto decision_path_outbox=dir/"decision-bound.gro";
    const auto before_claim=file_bytes(decision_path_outbox);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(bound.claim_decision_bound(75,risk,oms,*manifest,registry,*sources,
          *cut1,decisions,receipt).status==
          ems::OutboxClaimStatusV1::HotPathForbidden);
    }
    assert(file_bytes(decision_path_outbox)==before_claim);
    assert(bound.state(75)==ems::RouteHandoffStateV1::Ready);
    assert(bound.claim_decision_bound(75,risk,oms,*manifest,registry,*sources,
        *cut1,decisions,receipt).status==
        ems::OutboxClaimStatusV1::Claimed);
    ems::DurableRouteOutboxV1 pending(dir/"pending-decision.gro");
    {
      gtrader::runtime::HotPathIoScopeV1 owner_scope;
      assert(pending.enqueue_decision_bound(76,routed,*admission,risk,oms,
          *manifest,registry,*sources,901,1,801,*cut1,decisions,receipt)==
          ems::OutboxEnqueueStatusV1::HotPathForbidden);
    }
    assert(!pending.state(76));
    assert(pending.enqueue_decision_bound(76,routed,*admission,risk,oms,
        *manifest,registry,*sources,901,1,801,*cut1,decisions,receipt)==
        ems::OutboxEnqueueStatusV1::Ready);
  }
  const auto bound_path=dir/"bound.gro";
  {
    ems::DurableRouteOutboxV1 bound(bound_path);
    assert(bound.healthy());
    {
      gtrader::runtime::HotPathIoScopeV1 owner_scope;
      assert(bound.enqueue_bound(80,routed,*admission,risk,oms,*manifest,
          registry,*sources,901,1,801,*cut1)==
          ems::OutboxEnqueueStatusV1::HotPathForbidden);
    }
    assert(!bound.state(80));
    assert(bound.enqueue_bound(80,routed,*admission,risk,oms,*manifest,registry,
                               *sources,901,1,801,*cut1)==
           ems::OutboxEnqueueStatusV1::Ready);
    const auto before_claim=file_bytes(bound_path);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(bound.claim_bound(80,risk,oms,*manifest,registry,*sources,*cut1)
                 .status==ems::OutboxClaimStatusV1::HotPathForbidden);
    }
    assert(file_bytes(bound_path)==before_claim);
    assert(bound.state(80)==ems::RouteHandoffStateV1::Ready);
    assert(bound.claim(80,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unavailable);
  }
  {
    ems::DurableRouteOutboxV1 recovered(
        bound_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.enqueue_bound(80,routed,*admission,risk,oms,*manifest,
                                   registry,*sources,901,1,801,*cut1)==
           ems::OutboxEnqueueStatusV1::Replay);
    auto revised=market_reference;
    revised.instrument.revision=2;
    assert(reference_journal.publish(2,revised)==
           market_reference::ReferencePublishStatusV1::Published);
    const auto cut2=reference_journal.current();
    assert(cut2);
    {
      strategy_sim::DurableQuoteDecisionV1 decisions(decision_path,
          decision_config,reference_path,
          strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
      ems::DurableRouteOutboxV1 pending(dir/"pending-decision.gro",
          ems::OutboxOpenModeV1::RecoverExisting);
      assert(decisions.healthy() && pending.healthy());
      assert(pending.claim_decision_bound(76,risk,oms,*manifest,registry,
          *sources,*cut1,decisions,receipt).status==
          ems::OutboxClaimStatusV1::Unavailable);
      assert(pending.claim_bound(76,risk,oms,*manifest,registry,*sources,
          *cut1).status==ems::OutboxClaimStatusV1::Unavailable);
      assert(pending.state(76)==ems::RouteHandoffStateV1::Ready);
    }
    const auto torn_type4=dir/"torn-decision.gro";
    std::filesystem::copy_file(dir/"pending-decision.gro",torn_type4);
    { std::ofstream file(torn_type4,std::ios::app|std::ios::binary);
      file.put('G'); }
    {
      ems::DurableRouteOutboxV1 recovered(torn_type4,
          ems::OutboxOpenModeV1::RecoverExisting);
      assert(recovered.healthy() &&
             recovered.state(76)==ems::RouteHandoffStateV1::Ready);
      assert(recovered.claim_bound(76,risk,oms,*manifest,registry,*sources,
          *cut1).status==ems::OutboxClaimStatusV1::Unavailable);
    }
    const auto corrupt_type4=dir/"corrupt-decision.gro";
    std::filesystem::copy_file(dir/"pending-decision.gro",corrupt_type4);
    // Offset 260 is inside the type-4 frame payload covered by its CRC.
    flip_file_byte(corrupt_type4,260);
    {
      ems::DurableRouteOutboxV1 corrupt(corrupt_type4,
          ems::OutboxOpenModeV1::RecoverExisting);
      assert(corrupt.status()==ems::OutboxStatusV1::Corrupt);
    }
    const auto changed_gqd=dir/"replaced-decision.gqd";
    {
      strategy_sim::DurableQuoteDecisionV1 decisions(changed_gqd,
          decision_config,reference_path,
          strategy_sim::DecisionJournalOpenModeV1::CreateNew,cut2);
      assert(decisions.evaluate(quote,105).intent);
      const auto proof=decisions.candidate_receipt(0);
      assert(proof);
      ems::DurableRouteOutboxV1 pending(dir/"replaced-decision.gro");
      assert(pending.enqueue_decision_bound(77,routed,*admission,risk,oms,
          *manifest,registry,*sources,901,1,801,*cut2,decisions,*proof)==
          ems::OutboxEnqueueStatusV1::Ready);
      const auto replacement=dir/"replacement-decision.gqd";
      std::filesystem::copy_file(changed_gqd,replacement);
      std::filesystem::rename(replacement,changed_gqd);
      assert(pending.claim_decision_bound(77,risk,oms,*manifest,registry,
          *sources,*cut2,decisions,*proof).status==
          ems::OutboxClaimStatusV1::Unavailable);
      assert(pending.state(77)==ems::RouteHandoffStateV1::Ready);
    }
    assert(recovered.claim_bound(80,risk,oms,*manifest,registry,*sources,
                                 *cut1).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(recovered.claim_bound(80,risk,oms,*manifest,registry,*sources,
                                 *cut2).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(recovered.state(80)==ems::RouteHandoffStateV1::Ready);
    assert(recovered.enqueue_bound(80,routed,*admission,risk,oms,*manifest,
                                   registry,*sources,901,1,801,*cut2)==
           ems::OutboxEnqueueStatusV1::Conflict);
    assert(recovered.enqueue_bound(81,routed,*admission,risk,oms,*manifest,
                                   registry,*sources,901,1,801,*cut1)==
           ems::OutboxEnqueueStatusV1::Unavailable);
  }
  const auto current_cut=reference_journal.current();
  assert(current_cut);
  auto other_book=market_reference;
  other_book.book.book_id=301;
  market_reference::DurableMarketReferenceV1 other_reference(
      dir/"other-reference.grf");
  assert(other_reference.publish(1,other_book)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto other_cut=other_reference.current();
  assert(other_cut);
  {
    ems::DurableRouteOutboxV1 bound(dir/"current-bound.gro");
    assert(bound.enqueue_bound(82,routed,*admission,risk,oms,*manifest,
                               registry,*sources,901,1,801,*other_cut)==
           ems::OutboxEnqueueStatusV1::Unavailable);
    assert(!bound.state(82));
    assert(bound.enqueue_bound(82,routed,*admission,risk,oms,*manifest,
                               registry,*sources,901,1,801,*current_cut)==
           ems::OutboxEnqueueStatusV1::Ready);
    assert(bound.claim_bound(82,risk,oms,*manifest,registry,*sources,
                             *current_cut).status==
           ems::OutboxClaimStatusV1::Claimed);
  }
  const auto recover_bound_path=dir/"recover-bound.gro";
  {
    ems::DurableRouteOutboxV1 bound(recover_bound_path);
    assert(bound.enqueue_bound(83,routed,*admission,risk,oms,*manifest,
                               registry,*sources,901,1,801,*current_cut)==
           ems::OutboxEnqueueStatusV1::Ready);
  }
  {
    ems::DurableRouteOutboxV1 bound(
        recover_bound_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(bound.healthy());
    assert(bound.claim_bound(83,risk,oms,*manifest,registry,*sources,
                             *current_cut).status==
           ems::OutboxClaimStatusV1::Claimed);
  }
  const auto truncated_unknown_path=dir/"truncated-unknown.gro";
  {
    bool truncate_unknown=false;
    off_t ready_size{};
    ems::DurableRouteOutboxV1 outbox(truncated_unknown_path,
        ems::OutboxOpenModeV1::CreateIfMissing,[&](int fd) {
          if (truncate_unknown) assert(::ftruncate(fd,ready_size)==0);
          return ::fsync(fd);
        });
    assert(outbox.enqueue(70,routed,*admission,risk,oms,*manifest,registry,
        *sources,901,1,801)==ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.bind_expected_session(70,4001,stream,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Ready);
    ready_size=static_cast<off_t>(std::filesystem::file_size(truncated_unknown_path));
    truncate_unknown=true;
    const auto failed=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(failed.status==ems::OutboxClaimStatusV1::IoError && !failed.plan);
    assert(!outbox.healthy());
  }
  {
    ems::DurableRouteOutboxV1 recovered(truncated_unknown_path,
        ems::OutboxOpenModeV1::RecoverExisting);
    assert(recovered.state(70)==ems::RouteHandoffStateV1::Ready);
    const auto claimed=recovered.claim(70,risk,oms,*manifest,registry,*sources);
    assert(claimed.status==ems::OutboxClaimStatusV1::Claimed && claimed.plan);
    assert(recovered.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
  }
  // A failed sync returns no plan, even if its complete frame is later found.
  const auto uncertain_path=dir/"uncertain.gro";
  {
    int sync_calls=0;
    ems::DurableRouteOutboxV1 uncertain(uncertain_path,
        ems::OutboxOpenModeV1::CreateIfMissing,
        [&](int fd) { return ++sync_calls==2 ? -1 : ::fsync(fd); });
    assert(uncertain.healthy());
    assert(uncertain.enqueue(70,routed,*admission,risk,oms,*manifest,registry,
                             *sources,901,1,801)==
           ems::OutboxEnqueueStatusV1::Ready);
    const auto failed=uncertain.claim(70,risk,oms,*manifest,registry,*sources);
    assert(failed.status==ems::OutboxClaimStatusV1::IoError && !failed.plan);
    assert(!uncertain.healthy());
  }
  {
    ems::DurableRouteOutboxV1 recovered(
        uncertain_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.state(70)==ems::RouteHandoffStateV1::HandoffUnknown);
    assert(recovered.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
  }
  const auto lost_marker_path=dir/"lost-marker.gro";
  std::filesystem::copy_file(uncertain_path,lost_marker_path);
  const auto two_frames=std::filesystem::file_size(lost_marker_path);
  assert(two_frames>0 && two_frames%2==0);
  std::filesystem::resize_file(lost_marker_path,two_frames/2);
  {
    ems::DurableRouteOutboxV1 recovered(
        lost_marker_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.state(70)==
           ems::RouteHandoffStateV1::Ready);
    const auto retry=recovered.claim(70,risk,oms,*manifest,registry,*sources);
    assert(retry.status==ems::OutboxClaimStatusV1::Claimed && retry.plan);
  }
  const auto failed_ready_path=dir/"failed-ready.gro";
  {
    ems::DurableRouteOutboxV1 failed_ready(failed_ready_path,
        ems::OutboxOpenModeV1::CreateIfMissing,
        [](int) { return -1; });
    assert(failed_ready.healthy());
    assert(failed_ready.enqueue(70,routed,*admission,risk,oms,*manifest,
        registry,*sources,901,1,801)==ems::OutboxEnqueueStatusV1::IoError);
    assert(!failed_ready.healthy());
  }
  {
    ems::DurableRouteOutboxV1 recovered(
        failed_ready_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.state(70)==
           ems::RouteHandoffStateV1::Ready);
  }
  std::optional<ems::RoutePlanV1> plan;
  {
    ems::DurableRouteOutboxV1 outbox(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy() && outbox.state(70)==
           ems::RouteHandoffStateV1::Ready);
    assert(outbox.bind_expected_session(70,4001,stream,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Replay);
    auto wrong_source=stream;
    ++wrong_source.epoch;
    assert(outbox.bind_expected_session(70,4001,wrong_source,*manifest,registry)==
           ems::OutboxEnqueueStatusV1::Conflict);
    const auto journal_before=risk.journal_position();
    assert(outbox.claim(70,risk,oms,*manifest,registry,{}).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    sources.reset();
    const auto original_path=dir/"original-fills.gtw";
    std::filesystem::rename(ingress_path,original_path);
    std::filesystem::copy_file(original_path,ingress_path);
    execution_flow::OpenedIngressSourcesV1 replaced;
    replaced.push_back(std::make_unique<execution::ExecutionIngressJournal>(
        ingress_path,stream,std::function<int(int)>{},
        execution::IngressOpenMode::RecoverExisting));
    assert(replaced[0]->healthy());
    assert(outbox.claim(70,risk,oms,*manifest,registry,replaced).status==
           ems::OutboxClaimStatusV1::Unavailable);
    replaced.clear();
    std::filesystem::remove(ingress_path);
    std::filesystem::rename(original_path,ingress_path);
    sources=execution_flow::open_registered_sources(registry);
    assert(sources && sources->size()==1);
    const auto claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(claim.status==ems::OutboxClaimStatusV1::Claimed && claim.plan);
    assert(claim.plan->expected_venue_session_id==4001);
    const auto accepted_report=gateway_sim::SimulatedGatewayV1::fill(
        *claim.plan,stream,10,700,500,4001,4,100);
    assert(accepted_report && outbox.verifies_report(70,*accepted_report,stream));
    auto wrong_session=*accepted_report;
    ++wrong_session.venue_session_id;
    assert(!outbox.verifies_report(70,wrong_session,stream));
    flip_file_byte(outbox_path,static_cast<std::streamoff>(
        std::filesystem::file_size(outbox_path)-12));
    assert(!outbox.verifies_report(70,*accepted_report,stream));
    flip_file_byte(outbox_path,static_cast<std::streamoff>(
        std::filesystem::file_size(outbox_path)-12));
    auto wrong_stream=stream;
    ++wrong_stream.epoch;
    assert(!outbox.verifies_report(70,*accepted_report,wrong_stream));
    auto wrong_route=*accepted_report;
    ++wrong_route.envelope.causation_id;
    assert(!outbox.verifies_report(70,wrong_route,stream));
    auto wrong_lots=*accepted_report;
    wrong_lots.quantity_lots=5;
    assert(!outbox.verifies_report(70,wrong_lots,stream));
    plan=claim.plan;
    assert(risk.journal_position()==journal_before);
    assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::HandoffUnknown);
  }
  {
    ems::DurableRouteOutboxV1 outbox(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy() && outbox.state(70)==
           ems::RouteHandoffStateV1::HandoffUnknown);
    const auto recovered_report=gateway_sim::SimulatedGatewayV1::fill(
        *plan,stream,10,700,500,4001,4,100);
    assert(recovered_report &&
           outbox.verifies_report(70,*recovered_report,stream));
    const auto admission=[&](const execution::TradeReportV1& report) {
      return outbox.verifies_report(70,report,stream);
    };
    {
      execution::ExecutionIngressJournal strict(
          dir/"route-strict.gtw",stream,{},
          execution::IngressOpenMode::CreateIfMissing,{},admission);
      assert(strict.healthy() && strict.enable_strict_trade_admission());
      assert(strict.commit_raw_trade(*recovered_report).status==
             execution::IngressAppendStatus::RawDurable);
      assert(strict.classify_raw_trade().ack==
             execution::AckLevel::BusinessApplied);
      assert(strict.ledger().size()==1);
    }
    {
      execution::ExecutionIngressJournal strict(
          dir/"route-strict.gtw",stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admission);
      assert(strict.healthy() && strict.ledger().size()==1);
    }
    {
      auto wrong=*recovered_report;
      ++wrong.venue_session_id;
      execution::ExecutionIngressJournal strict(
          dir/"route-wrong-session.gtw",stream,{},
          execution::IngressOpenMode::CreateIfMissing,{},admission);
      assert(strict.healthy() && strict.enable_strict_trade_admission());
      assert(strict.commit_raw_trade(wrong).status==
             execution::IngressAppendStatus::RawDurable);
      assert(strict.classify_raw_trade().status==
             execution::IngressAppendStatus::AdmissionUnavailable);
      assert(strict.ledger().size()==0);
    }
    assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
  }
  auto& ingress=*(*sources)[0];
  assert(!gateway_sim::SimulatedGatewayV1::fill(
      *plan,stream,10,700,500,4002,4,100));
  const auto fill=gateway_sim::SimulatedGatewayV1::fill(
      *plan,stream,10,700,500,4001,4,100);
  assert(fill);
  assert(ingress.append(*fill).ack==execution::AckLevel::BusinessApplied);
  assert(oms.apply_external_fill_v2(12,1,7,4001,801,500,4)==oms::Status::Ok);
  assert(risk.consume_fill(admission->token,*fill,ingress)==
         risk::ConsumeStatusV1::Applied);
  assert(risk.oms_consistent(oms));
  const auto positions=positions::PositionDeltaProjectionV1::rebuild(ingress);
  assert(positions && positions->delta_lots(1,10,99)==4);
  {
    ems::DurableRouteOutboxV1 outbox(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy());
    assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
  }
  sources.reset();
  }
  {
  risk::DurableQuantityRiskLedgerV1 risk(
      risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
  oms::DurableReservationLedger oms(oms_path);
  assert(risk.healthy() && oms.healthy());
  auto sources=execution_flow::open_registered_sources(registry);
  assert(sources && sources->size()==1);
  assert(risk.oms_consistent(oms));
  assert(risk.reserved_lots({1,10,99})==0);
  const auto recovered_order=oms.snapshot(1,901);
  assert(recovered_order && recovered_order->executed==4 &&
         recovered_order->external==0);
  const auto recovered_positions=positions::PositionDeltaProjectionV1::rebuild(
      *(*sources)[0]);
  assert(recovered_positions && recovered_positions->delta_lots(1,10,99)==4);
  {
    ems::DurableRouteOutboxV1 outbox(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy() && outbox.state(70)==
           ems::RouteHandoffStateV1::HandoffUnknown);
    assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unknown);
  }
  contracts::ExecutionIntentV1 second_intent{
      101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
  const auto second_admission=risk.admit(2,second_intent).admission;
  assert(second_admission);
  assert(oms.add({1,902,1,10,7,99,1,contracts::Side::Buy})==oms::Status::Ok);
  assert(oms.reserve_external(13,1,902,1,802,1)==oms::Status::Ok);
  second_intent.risk_admission_token=second_admission->token;
  {
    ems::DurableRouteOutboxV1 outbox(
        outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.enqueue(71,second_intent,*second_admission,risk,oms,
        *manifest,registry,*sources,902,1,802)==
        ems::OutboxEnqueueStatusV1::Ready);
    const ems::RoutePlanV1 second_plan{
        71,101,1,10,902,1,802,7,99,1,second_admission->token,
        contracts::Side::Buy,100};
    const auto unprocessed=gateway_sim::SimulatedGatewayV1::fill(
        second_plan,stream,11,701,500,4002,1,100);
    assert(unprocessed);
    assert((*sources)[0]->append(*unprocessed).ack==
           execution::AckLevel::BusinessApplied);
    assert(outbox.claim(71,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(outbox.state(71)==ems::RouteHandoffStateV1::Ready);
    assert(oms.release_external(14,1,802)==oms::Status::Ok);
    assert(!risk.oms_consistent(oms));
    assert(outbox.claim(71,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unavailable);
    assert(outbox.state(71)==ems::RouteHandoffStateV1::Ready);
  }
  sources.reset();
  }
  // A complete frame with invalid checksum must never be treated as a torn tail.
  const auto corrupt_path=dir/"corrupt.gro";
  std::filesystem::copy_file(outbox_path,corrupt_path);
  {
    const int fd=::open(corrupt_path.c_str(),O_RDWR);
    assert(fd>=0);
    const char bad='X';
    assert(::pwrite(fd,&bad,1,20)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
  }
  ems::DurableRouteOutboxV1 corrupt(
      corrupt_path,ems::OutboxOpenModeV1::RecoverExisting);
  assert(corrupt.status()==ems::OutboxStatusV1::Corrupt);
  const auto torn_path=dir/"torn.gro";
  std::filesystem::copy_file(outbox_path,torn_path);
  {
    const int fd=::open(torn_path.c_str(),O_WRONLY|O_APPEND);
    assert(fd>=0);
    assert(::write(fd,"GRO1",4)==4);
    assert(::fsync(fd)==0);
    ::close(fd);
  }
  {
    ems::DurableRouteOutboxV1 repaired(
        torn_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(repaired.healthy() && repaired.state(70)==
           ems::RouteHandoffStateV1::HandoffUnknown);
  }
  assert(std::filesystem::file_size(torn_path)==
         std::filesystem::file_size(outbox_path));
  const auto first_torn_path=dir/"first-torn.gro";
  {
    const int fd=::open(first_torn_path.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0);
    assert(::write(fd,"GRO1",4)==4);
    assert(::fsync(fd)==0);
    ::close(fd);
  }
  ems::DurableRouteOutboxV1 first_torn(
      first_torn_path,ems::OutboxOpenModeV1::RecoverExisting);
  assert(first_torn.status()==ems::OutboxStatusV1::Corrupt);
}
