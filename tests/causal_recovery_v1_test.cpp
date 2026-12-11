#include <gtrader/settlement/durable_settlement_inbox_v1.hpp>
#include <gtrader/execution_projection/causal_recovery_v1.hpp>
#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace gtrader;

namespace {
std::optional<execution_projection::PartitionStorageCompletionV1>
wait_completion(execution_projection::AsyncPartitionStorageOwnerV1& storage) {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  std::optional<execution_projection::PartitionStorageCompletionV1> result;
  while (!result && std::chrono::steady_clock::now()<deadline) {
    result=storage.try_poll();
    if (!result) std::this_thread::yield();
  }
  return result;
}
void mark_verified_query(bool begin) {
  constexpr std::string_view begin_marker="GTRADER_RISK_BEGIN:verified_correction_query\n";
  constexpr std::string_view end_marker="GTRADER_RISK_END:verified_correction_query\n";
  const auto marker=begin ? begin_marker : end_marker;
  assert(::write(STDERR_FILENO,marker.data(),marker.size())==
         static_cast<ssize_t>(marker.size()));
}

void report_verified_query_latency(
    const execution_projection::Grc2CommitGateV1& gate) {
  using Clock=std::chrono::steady_clock;
  std::array<std::chrono::nanoseconds::rep,10000> samples{};
  for (auto& sample:samples) {
    const auto begin=Clock::now();
    const auto position=gate.query_position({1,10,40});
    sample=std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now()-begin).count();
    assert(position.status==execution_projection::Grc2PositionQueryStatusV1::Available &&
           position.snapshot && position.snapshot->position_lots==1);
  }
  if (std::getenv("GTRADER_REPORT_QUERY_SAMPLES")) {
    for (const auto sample:samples)
      std::fprintf(stderr,"verified_correction_query_sample_ns %lld\n",
                   static_cast<long long>(sample));
    return;
  }
  std::ranges::sort(samples);
  const auto percentile=[&](std::size_t permille) {
    return static_cast<long long>(samples[(samples.size()*permille+999)/1000-1]);
  };
  std::fprintf(stderr,
      "verified_correction_query_owner_ns samples=%zu p50=%lld p99=%lld p99_9=%lld\n",
      samples.size(),percentile(500),percentile(990),percentile(999));
}

}

int main(int argc,char** argv) {
  const bool position_query_mode=
      argc==2 && std::string_view(argv[1])=="position-query";
  if (position_query_mode) {
    assert(::setenv("GTRADER_TRACE_DURABLE_RISK","1",1)==0);
    assert(::setenv("GTRADER_REPORT_QUERY_SAMPLES","1",1)==0);
  }
  const bool cancel_already_converged=
      argc==2 && std::string_view(argv[1])=="correction-then-durable-cancel";
  const bool cancel_after_correction=cancel_already_converged ||
      (argc==2 && std::string_view(argv[1])=="correction-then-cancel");
  const bool recover_late_fill=
      argc==2 && std::string_view(argv[1])=="pending-cancel-fill";
  const bool pending_cancel=
      cancel_after_correction || recover_late_fill ||
      (argc==2 && std::string_view(argv[1])=="pending-cancel");
  assert(argc==1 || pending_cancel || position_query_mode);
  char name[]="/tmp/gtrader-causal-recovery-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  const auto grc1_path=dir/"old.grc1";
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto outbox_path=dir/"routes.gro2";
  const execution::IngressStreamV1 stream{1,90,70,42};
  trading_sim::PreallocatedRiskOmsV1 preload(1,1,3,3,5,1,2,1);
  assert(preload.preload_limit({1,10,40},2));
  assert(preload.preload_order(
      {1,401,1,10,30,40,4,contracts::Side::Buy}));
  assert(preload.seal());
  const auto fingerprint=preload.preload_fingerprint(7,11);
  assert(fingerprint);
  const trading_sim::RiskOmsCommandV1 admit_a{
      101,201,{301,1,10,20,30,40,contracts::Side::Buy,100,2,0},
      401,1,501};
  trading_sim::Grc1PredecessorCutV1 predecessor{};
  {
    trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    assert(grc1.start()==trading_sim::Grc1WorkerStartStatusV1::Ready);
    assert(grc1.bind_owner());
    trading_sim::CommitGateV1 gate(
        preload,trading_sim::make_grc1_worker_port(grc1),7,11);
    assert(gate.initialize()==trading_sim::CommitGateInitStatusV1::Ready);
    assert(gate.submit(admit_a).status==
           trading_sim::CommitGateSubmitStatusV1::TransportAccepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    trading_sim::CommitGatePollResultV1 done;
    do {
      done=gate.poll();
      if (done.status!=trading_sim::CommitGatePollStatusV1::Pending)
        break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now()<deadline);
    assert(done.status==
           trading_sim::CommitGatePollStatusV1::BusinessApplied &&
           preload.reserved_lots({1,10,40})==2);
    const auto frozen=gate.freeze_for_causal();
    assert(frozen && frozen->sequence==1);
    predecessor=*frozen;
    grc1.stop();
  }
  execution::IngressFileIdentityV1 ingress_file{};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy());
    ingress_file=*ingress.file_identity();
    assert(registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  const auto registry_cut=registry.capture_cut();
  assert(manifest && registry_cut && manifest->matches(registry));
  const auto manifest_file=manifest->file_identity();
  const trading_sim::Grc2SourceAuthorityV1 authority{
      manifest->generation(),manifest_file.first,manifest_file.second,
      manifest->checksum(),registry_cut->device,registry_cut->inode,
      registry_cut->byte_size,registry_cut->prefix_crc32,
      trading_sim::grc2_path_hash_v1(manifest_path),
      trading_sim::grc2_path_hash_v1(registry_path)};
  const trading_sim::Grc2JournalBindingV1 binding{
      {7,11,*fingerprint},predecessor,
      {stream,ingress_file,0,0,0},authority};
  execution_projection::PartitionStorageConfigV1 config{
      ingress_path,grc1_path,dir/"new.grc2",dir/"anchor.gra2",binding,
      3,3,5,execution_projection::PartitionStorageOpenModeV1::CreateNew};
  trading_sim::Grc2RecordV1 a{};
  a.identity=binding.identity;
  a.sequence=1;
  a.predecessor=binding.predecessor;
  a.ingress=binding.ingress_genesis;
  a.source_authority=binding.source_authority;
  a.command=admit_a;
  a.command.risk_command_id=102;
  a.command.oms_command_id=202;
  a.command.intent.intent_id=302;
  a.command.intent.open_quantity_lots=1;
  a.command.reservation_id=502;
  a.prepared_status=trading_sim::RiskOmsStatusV1::Ready;
  a.prospective_token=2;
  {
    ems::Gro2WalV1 wal(outbox_path);
    assert(wal.healthy());
    ems::Gro2RecordV1 ready{};
    ready.version=2;
    for (auto& field:ready.fields) field=1;
    ready.fields[0]=85; ready.fields[1]=301;
    ready.fields[2]=1; ready.fields[3]=10;
    ready.fields[4]=401; ready.fields[5]=1;
    ready.fields[6]=501; ready.fields[7]=30;
    ready.fields[8]=40; ready.fields[9]=2;
    ready.fields[10]=1; ready.fields[11]=1;
    ready.fields[12]=100;
    ready.fields[34]=manifest->generation();
    ready.fields[35]=manifest_file.first;
    ready.fields[36]=manifest_file.second;
    ready.fields[37]=registry_cut->device;
    ready.fields[38]=registry_cut->inode;
    ready.fields[39]=registry_cut->byte_size;
    ready.fields[40]=registry_cut->prefix_crc32;
    ready.fields[44]=trading_sim::grc2_path_hash_v1(manifest_path);
    ready.fields[45]=trading_sim::grc2_path_hash_v1(registry_path);
    ready.fields[46]=31;
    ready.fields[47]=0;
    assert(wal.append_ready(ready)==ems::Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(85)==ems::Gro2UnknownStatusV1::Appended);
  }
  {
    execution_projection::AsyncPartitionStorageOwnerV1 storage(
        config,registry,*manifest);
    assert(storage.start()==
           execution_projection::PartitionStorageStartStatusV1::Ready);
    assert(storage.bind_owner());
    assert(storage.try_submit_grc2(a)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    auto done=wait_completion(storage);
    assert(done && done->status==
           execution_projection::PartitionStorageCompletionStatusV1::CausalDurable);
    execution::TradeReportV1 fill{};
    fill.envelope={701,1,70,90,1,85,0,1};
    fill.execution_id=601;
    fill.order_id=401;
    fill.order_revision=1;
    fill.account_id=10;
    fill.venue_session_id=31;
    fill.venue_id=30;
    fill.instrument_id=40;
    fill.side=contracts::Side::Buy;
    fill.quantity_lots=2;
    fill.price_ticks=100;
    assert(storage.try_submit_trade(fill)==
           execution_projection::PartitionStorageSubmitStatusV1::Accepted);
    done=wait_completion(storage);
    assert(done && done->status==
           execution_projection::PartitionStorageCompletionStatusV1::IngressApplied);
    storage.stop();
  }
  const contracts::ExternalCancelConfirmedV1 recovered_cancel{
      {702,1,70,90,cancel_after_correction ? 3U : 2U,85,0,1},
      30,31,902,202,10,401,1,502,40,
      contracts::Side::Buy,1};
  if (!cancel_after_correction) {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(ingress.healthy());
    assert(ingress.append_cancel_confirmed(recovered_cancel).ack==
           execution::AckLevel::BusinessApplied);
  }
  const auto owner_thread=std::this_thread::get_id();
  std::thread::id verifier_thread{};
  config.make_recovered_cancel_verifier=[&](
      execution::ExecutionIngressJournal& source) {
    assert(std::this_thread::get_id()!=owner_thread && source.healthy());
    verifier_thread=std::this_thread::get_id();
    return execution_projection::CancelEvidenceVerifierV1{
      [&](const contracts::ExternalCancelConfirmedV1& fact,
          const execution::AsyncIngressSourceCutV1& cut) {
        return std::this_thread::get_id()==verifier_thread &&
            fact==recovered_cancel && cut.prefix.sequence==2 &&
            cut.file.device==ingress_file.device &&
            cut.file.inode==ingress_file.inode;
      }};
  };
  config.mode=execution_projection::PartitionStorageOpenModeV1::RecoverExisting;
  auto valid_record=a;
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(ingress.healthy());
    const auto cut=ingress.validated_classified_prefix_cut(1);
    assert(cut && ingress.validates_complete_prefix_cut(*cut));
    valid_record.ingress={stream,ingress_file,cut->sequence,
                          cut->byte_size,cut->crc32};
  }
  auto valid_config=config;
  if (!cancel_after_correction) {
    auto no_cancel_verifier=config;
    no_cancel_verifier.make_recovered_cancel_verifier={};
    execution_projection::AsyncPartitionStorageOwnerV1 rejected(
        no_cancel_verifier,registry,*manifest);
    assert(rejected.start()==
           execution_projection::PartitionStorageStartStatusV1::SourceUnavailable);
    rejected.stop();
  }
  valid_config.grc2_path=dir/"valid.grc2";
  valid_config.anchor_path=dir/"valid.gra2";
  {
    trading_sim::Grc2CausalJournalV1 journal(
        valid_config.grc2_path,binding,5);
    assert(journal.healthy() && journal.file_identity());
    trading_sim::Grc2TransitionAnchorV1 anchor(
        valid_config.anchor_path,valid_config.grc2_path,binding,
        trading_sim::Grc2AnchorOpenModeV1::PublishNew,
        *journal.file_identity());
    assert(anchor.healthy());
    const auto ack=journal.append(valid_record);
    assert(ack && anchor.witness_write(*ack));
  }
  if (!cancel_after_correction) {
    trading_sim::PreallocatedRiskOmsV1 valid_state(1,1,3,3,5,1,2,1);
    assert(valid_state.preload_limit({1,10,40},2));
    assert(valid_state.preload_order(
        {1,401,1,10,30,40,4,contracts::Side::Buy}));
    assert(valid_state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 valid_grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 valid_old_gate(
        valid_state,trading_sim::make_grc1_worker_port(valid_grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 valid_storage(
        valid_config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 valid_projection(
        valid_state,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 valid_gate(
        valid_state,valid_projection,valid_storage,binding,predecessor);
    execution_projection::CausalRecoveryV1 valid_recovery(
        valid_state,valid_old_gate,valid_grc1,valid_storage,
        valid_projection,valid_gate,binding,outbox_path,registry,*manifest);
    assert(valid_recovery.recover()==
           execution_projection::CausalRecoveryStatusV1::Ready);
    assert(valid_storage.owner_ready() && valid_state.healthy() &&
           valid_state.reserved_lots({1,10,40})==1 &&
           valid_state.position_lots(1,10,40)==2 &&
           valid_state.hold_view(1,502) &&
           valid_state.hold_view(1,502)->cancel_confirmed &&
           valid_state.hold_view(1,502)->cancelled_lots==1 &&
           valid_projection.applied_cut() &&
           valid_projection.applied_cut()->source.prefix.sequence==2);
    valid_storage.stop();
  }
  const auto expect_replay_mismatch=[&](
      const execution_projection::PartitionStorageConfigV1& replay_config) {
    trading_sim::PreallocatedRiskOmsV1 replay_state(1,1,3,3,5,1,2,1);
    assert(replay_state.preload_limit({1,10,40},2));
    assert(replay_state.preload_order(
        {1,401,1,10,30,40,4,contracts::Side::Buy}));
    assert(replay_state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 old_gate(
        replay_state,trading_sim::make_grc1_worker_port(grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 recovered(
        replay_config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 projection(
        replay_state,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 gate(
        replay_state,projection,recovered,binding,binding.predecessor);
    execution_projection::CausalRecoveryV1 runner(
        replay_state,old_gate,grc1,recovered,projection,gate,binding,
        outbox_path,registry,*manifest);
    assert(runner.recover()==
           execution_projection::CausalRecoveryStatusV1::ReplayMismatch);
    assert(!recovered.owner_ready() && !projection.applied_cut() &&
           !replay_state.healthy() &&
           !replay_state.reserved_lots({1,10,40}) &&
           !replay_state.position_lots(1,10,40));
  };
  expect_replay_mismatch(config);
  auto beyond_config=config;
  beyond_config.grc2_path=dir/"beyond.grc2";
  beyond_config.anchor_path=dir/"beyond.gra2";
  auto beyond_record=valid_record;
  beyond_record.ingress.sequence=2;
  beyond_record.ingress.byte_size+=1;
  {
    trading_sim::Grc2CausalJournalV1 journal(
        beyond_config.grc2_path,binding,5);
    assert(journal.healthy() && journal.file_identity());
    trading_sim::Grc2TransitionAnchorV1 anchor(
        beyond_config.anchor_path,beyond_config.grc2_path,binding,
        trading_sim::Grc2AnchorOpenModeV1::PublishNew,
        *journal.file_identity());
    assert(anchor.healthy());
    const auto ack=journal.append(beyond_record);
    assert(ack && anchor.witness_write(*ack));
  }
  expect_replay_mismatch(beyond_config);
  execution::ExecutionCorrectionV2 reverse{
      703,1,30,90,42,cancel_after_correction ? 2U : 3U,901,701,{1,30,31,601},0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key={1,90,70,42,703};
  reverse.target_source_key={1,90,70,42,701};
  const auto correction_path=dir/"correction.gtc";
  const auto correction_checkpoint_path=dir/"correction.gtr";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"orders.omj";
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::CreateIfMissing,
        std::vector<const execution::ExecutionIngressJournal*>{&ingress});
    assert(oms.healthy() && risk.healthy() && risk.set_limit({1,10,40},2));
    assert(oms.add({1,401,1,10,30,40,4,contracts::Side::Buy})==oms::Status::Ok);
    const auto first_admission=risk.admit(101,admit_a.intent);
    assert(first_admission.admission && first_admission.admission->token==1);
    assert(risk.bind_route(1,401,1,501));
    assert(oms.reserve_external(201,1,401,1,501,2)==oms::Status::Ok);
    const auto original=ingress.ledger().find({1,90,70,701});
    assert(original);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,ingress,1,501,204,*original)==
        risk::FillReconcileStatusV1::Applied);
    const auto second_admission=risk.admit(102,a.command.intent);
    assert(second_admission.admission && second_admission.admission->token==2);
    assert(risk.bind_route(2,401,1,502));
    assert(oms.reserve_external(211,1,401,1,502,1)==oms::Status::Ok);
    assert(oms.request_cancel_external(202,1,502)==oms::Status::Ok);
    const auto record_cancel_in_oms=[&] {
      assert(risk.register_cancel(2,205,recovered_cancel,oms,ingress));
      assert(oms.confirm_cancel_external_v2(205,recovered_cancel)==oms::Status::Ok);
      if (!pending_cancel || cancel_already_converged)
        assert(risk.transfer_cancel(2,recovered_cancel,ingress)==
               risk::CancelStatusV1::Applied);
    };
    if (!cancel_after_correction) record_cancel_in_oms();
    execution::DurableCorrectionJournalV2 corrections(correction_path);
    const auto correction_binding=execution_flow::bind_correction_file(
        {reverse.target,reverse.target_source_key,reverse.source_key,901,203},
        corrections);
    assert(correction_binding);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        correction_checkpoint_path,*correction_binding);
    assert(checkpoint.healthy() && !checkpoint.checkpointed());
    assert(ingress.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    if (cancel_after_correction) {
      assert(ingress.append_cancel_confirmed(recovered_cancel).ack==
             execution::AckLevel::BusinessApplied);
      record_cancel_in_oms();
    }
    auto late_fill=*original;
    late_fill.envelope.event_id=704;
    late_fill.envelope.producer_sequence=4;
    late_fill.execution_id=602;
    late_fill.quantity_lots=1;
    assert(ingress.append(late_fill).ack==execution::AckLevel::BusinessApplied);
    assert(ingress.append_non_economic({705,1,70,90,5,0,0,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(!ingress.validated_classified_prefix_cut(3));
    assert(!ingress.validated_classified_prefix_cut(4));
    assert(!ingress.validated_classified_prefix_cut(5));
  }
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    oms::DurableReservationLedger oms(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        std::vector<const execution::ExecutionIngressJournal*>{&ingress});
    assert(ingress.healthy() && oms.healthy() && risk.healthy());
    execution_flow::DurableCorrectionRecoveryV2 correction_checkpoint(
        correction_checkpoint_path);
    assert(correction_checkpoint.healthy() && !correction_checkpoint.checkpointed());
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverPrepared,
        correction_checkpoint.binding().correction_file);
    assert(corrections.healthy() && corrections.records().empty());
    const auto original=ingress.ledger().find({1,90,70,701});
    const auto late_fill=ingress.ledger().find({1,90,70,704});
    assert(original && late_fill && !ingress.validated_classified_prefix_cut(5));
    {
      const int fd=::open(correction_checkpoint_path.c_str(),O_RDWR|O_CLOEXEC);
      char original_byte{};
      assert(fd>=0 && ::pread(fd,&original_byte,1,12)==1);
      const char corrupt_byte=static_cast<char>(original_byte^1);
      assert(::pwrite(fd,&corrupt_byte,1,12)==1 && ::fsync(fd)==0);
      const auto risk_cut=risk.journal_position();
      const auto oms_cut=oms.validated_journal_cut();
      assert(risk::ExternalCorrectionReconcilerV1::resume_verified(
          risk,oms,ingress,ingress,corrections,correction_checkpoint,1,
          *original,reverse)==risk::CorrectionReconcileStatusV1::Conflict);
      assert(risk_cut && oms_cut && risk.journal_position()==risk_cut &&
             oms.validated_journal_cut()==oms_cut && corrections.records().empty());
      assert(::pwrite(fd,&original_byte,1,12)==1 && ::fsync(fd)==0 && ::close(fd)==0);
    }

  }
  using Recovery=execution_projection::CausalRecoveryStatusV1;
  std::optional<execution::IngressClassifiedPrefixCutV1> recovered_group_cut;
  std::optional<risk::DurableCorrectionPublicationEvidenceV1> copied_publication;
  bool verified_query_seen=false;
  const auto run_corrected=[&](bool authorize,std::uint64_t token,
                               unsigned revoke_after_checks,Recovery expected,
                               bool revoke_after_activation=false,
                               bool revoke_before_completion=false,
                               bool use_durable_verifier=false,
                               const execution_projection::PartitionStorageConfigV1*
                                   override_config=nullptr,
                               unsigned replace_authority_at_check=0,
                               std::filesystem::path replacement_target={},
                               bool replace_before_activation=false) {
    auto corrected_config=override_config ? *override_config : valid_config;
    corrected_config.recovery_capacity=6;
    std::atomic<bool> pause_activation{true},activation_entered{};
    if (replace_before_activation) {
      corrected_config.hooks.pause_before_recovery_validation=&pause_activation;
      corrected_config.hooks.recovery_validation_entered=&activation_entered;
    }
    unsigned verification_calls{};
    std::atomic<bool> revoked{false};
    if (replacement_target.empty()) replacement_target=grc1_path;
    const auto saved_authority=dir/"correction-replaced-authority";
    if (use_durable_verifier) {
      corrected_config.make_recovered_cancel_verifier={};
      if (!corrected_config.make_recovered_evidence_verifiers)
        corrected_config.make_recovered_evidence_verifiers=
            execution_projection::make_durable_recovery_verifiers_factory_v1(
                *manifest,registry,risk_path,oms_path,
                {{correction_path,correction_checkpoint_path}});
    } else if (authorize) {
      corrected_config.make_recovered_correction_verifier=
          [&](const execution::ExecutionIngressJournal& source) {
        assert(std::this_thread::get_id()!=owner_thread);
        return [&,source_ptr=&source](
            const execution::ExecutionCorrectionV2& event)
            -> std::optional<risk::VerifiedRiskCorrectionBindingV1> {
          assert(std::this_thread::get_id()!=owner_thread);
          ++verification_calls;
          if (verification_calls==replace_authority_at_check) {
            std::filesystem::rename(replacement_target,saved_authority);
            std::filesystem::copy_file(saved_authority,replacement_target);
          }
          const auto cut=source_ptr->validated_correction_visibility_cut(event);
          if (!cut || event.tie()!=reverse.tie() ||
              (revoke_after_checks && verification_calls>revoke_after_checks) ||
              (revoke_before_completion && verification_calls>4) ||
              revoked.load(std::memory_order_acquire)) return std::nullopt;
          return risk::VerifiedRiskCorrectionBindingV1{
              token,203,ingress_file,*cut,copied_publication};
        };
      };
    }
    trading_sim::PreallocatedRiskOmsV1 state(1,1,3,3,5,1,2,1);
    assert(state.preload_limit({1,10,40},2));
    assert(state.preload_order({1,401,1,10,30,40,4,contracts::Side::Buy}));
    assert(state.seal());
    trading_sim::AsyncRiskOmsJournalWorkerV1 grc1(
        grc1_path,{7,11,*fingerprint},2,2,4);
    trading_sim::CommitGateV1 old_gate(
        state,trading_sim::make_grc1_worker_port(grc1),7,11);
    execution_projection::AsyncPartitionStorageOwnerV1 storage(
        corrected_config,registry,*manifest);
    execution_projection::AppliedIngressProjectionV1 projection(
        state,stream,ingress_file);
    execution_projection::Grc2CommitGateV1 gate(
        state,projection,storage,binding,predecessor);
    execution_projection::CausalRecoveryV1 runner(
        state,old_gate,grc1,storage,projection,gate,binding,outbox_path,
        registry,*manifest);
    std::thread swap;
    if (replace_before_activation) {
      swap=std::thread([&] {
        const auto deadline=std::chrono::steady_clock::now()+
            std::chrono::seconds(5);
        while (!activation_entered.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now()<deadline)
          std::this_thread::yield();
        assert(activation_entered.load(std::memory_order_acquire));
        std::filesystem::rename(replacement_target,saved_authority);
        std::filesystem::copy_file(saved_authority,replacement_target);
        pause_activation.store(false,std::memory_order_release);
      });
    }
    const auto recovered=runner.recover();
    if (swap.joinable()) swap.join();
    assert(recovered==expected);
    if (expected==Recovery::Ready) {
      assert((use_durable_verifier || verification_calls==3) &&
             state.position_lots(1,10,40)==1 &&
             state.reserved_lots({1,10,40})==2 &&
             state.hold_view(1,501)->lots==1 &&
             state.order_view(1,401)->executed==1 &&
             projection.applied_cut()->source.prefix.sequence==
                 (replace_authority_at_check==5 ? 6 : 5));
      if (use_durable_verifier)
        recovered_group_cut=projection.applied_cut()->source.prefix;
      const bool first_verified_query=use_durable_verifier && !verified_query_seen;
      const bool trace_query=first_verified_query && std::getenv("GTRADER_TRACE_DURABLE_RISK");
      const bool inject=trace_query && std::getenv("GTRADER_TRACE_INJECT_RISK_IO");
      if (trace_query) mark_verified_query(true);
      const auto position=gate.query_position({1,10,40});
      if (inject) {
        const int descriptor=::open("/dev/null",O_RDONLY|O_CLOEXEC);
        assert(descriptor>=0 && ::close(descriptor)==0);
      }
      if (trace_query) mark_verified_query(false);
      if (first_verified_query) {
        verified_query_seen=true;
        if (position_query_mode ||
            std::getenv("GTRADER_REPORT_CORRECTED_QUERY_LATENCY"))
          report_verified_query_latency(gate);
      }
      using Query=execution_projection::Grc2PositionQueryStatusV1;
      if (use_durable_verifier) {
        assert(position.status==Query::Available && position.snapshot &&
               position.snapshot->position_lots==1 &&
               position.snapshot->scope==execution_projection::
                   Grc2PositionSnapshotScopeV1::SingleIngressGrc2WithVerifiedCorrections &&
               position.snapshot->corrections &&
               position.snapshot->corrections->size()==1);
        const auto& proof=position.snapshot->corrections->front();
        copied_publication=proof;
        assert(proof.event().tie()==reverse.tie() &&
               proof.risk_token()==1 && proof.oms_command_id()==203 &&
               proof.source_file().device==ingress_file.device &&
               proof.source_file().inode==ingress_file.inode &&
               proof.source_prefix().sequence==recovered_group_cut->sequence &&
               proof.source_prefix().byte_size==recovered_group_cut->byte_size &&
               proof.source_prefix().crc32==recovered_group_cut->crc32 &&
               proof.correction_prefix().byte_size && proof.checkpoint_prefix().byte_size &&
               proof.oms_prefix().byte_size && proof.risk_prefix().byte_size);
      } else {
        assert(position.status==Query::SourceUnavailable && !position.snapshot);
      }
      if (revoke_after_activation || revoke_before_completion ||
          replace_authority_at_check==5) {
        const auto replaced_journal=dir/"revoked-correction.gtc";
        if (use_durable_verifier) {
          assert(revoke_after_activation);
          std::filesystem::rename(correction_path,replaced_journal);
          std::filesystem::copy_file(replaced_journal,correction_path);
        }
        revoked.store(revoke_after_activation,std::memory_order_release);
        assert(storage.try_submit_non_economic({706,1,70,90,6,0,0,1})==
               execution_projection::PartitionStorageSubmitStatusV1::Accepted);
        const auto result=wait_completion(storage);
        assert(result && result->revocation &&
               result->status==
                   execution_projection::PartitionStorageCompletionStatusV1::
                       Unavailable);
        assert(gate.query_position({1,10,40}).status==Query::SourceUnavailable);
        if (use_durable_verifier) {
          storage.stop();
          std::filesystem::remove(correction_path);
          std::filesystem::rename(replaced_journal,correction_path);
        }
      }
    } else {
      assert(!storage.owner_ready() && !projection.applied_cut() &&
             !state.healthy());
    }
    storage.stop();
    if (replace_authority_at_check || replace_before_activation) {
      assert(std::filesystem::exists(saved_authority));
      std::filesystem::remove(replacement_target);
      std::filesystem::rename(saved_authority,replacement_target);
    }
  };
  auto resume_config=valid_config;
  const auto configure_resume=[&](const execution::ExecutionCorrectionV2& event,
      std::vector<execution_projection::DurableCancelAuthorizationV1> cancels={},
      std::vector<execution_projection::DurableFillAuthorizationV1> fills={}) {
    using Authorization=execution_projection::
        DurableCorrectionRecoveryLocationV1::ResumeAuthorization;
    resume_config.make_recovered_evidence_verifiers=
        execution_projection::make_durable_recovery_verifiers_factory_v1(
            *manifest,registry,risk_path,oms_path,
            {{correction_path,correction_checkpoint_path,Authorization{event,1,203}}},
            std::move(fills),std::move(cancels));
  };
  const bool tracing=std::getenv("GTRADER_TRACE_DURABLE_RISK");
  if (!tracing) {
    run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true);
    auto wrong=reverse;
    ++wrong.producer_sequence;
    configure_resume(wrong);
    run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true,
                  &resume_config);
    assert(std::filesystem::file_size(correction_path)==0);
  }
  configure_resume(reverse);
  if (pending_cancel) {
    const auto risk_size=std::filesystem::file_size(risk_path);
    const auto oms_size=std::filesystem::file_size(oms_path);
    const auto source_size=std::filesystem::file_size(ingress_path);
    const auto checkpoint_size=std::filesystem::file_size(correction_checkpoint_path);
    if (!cancel_already_converged) {
      run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true,
                    &resume_config);
      assert(std::filesystem::file_size(risk_path)==risk_size &&
             std::filesystem::file_size(oms_path)==oms_size &&
             std::filesystem::file_size(ingress_path)==source_size &&
             std::filesystem::file_size(correction_checkpoint_path)==checkpoint_size &&
             std::filesystem::file_size(correction_path)==0);
      configure_resume(reverse,{{recovered_cancel,stream.epoch,2,999}});
      run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true,
                    &resume_config);
      assert(std::filesystem::file_size(risk_path)==risk_size &&
             std::filesystem::file_size(oms_path)==oms_size &&
             std::filesystem::file_size(correction_path)==0);
      std::vector<execution_projection::DurableFillAuthorizationV1> fills;
      if (recover_late_fill) {
        fills.push_back({{1,90,70,42,701},1,85,30,31,601,204});
        fills.push_back({{1,90,70,42,704},4,85,30,31,602,206});
      }
      configure_resume(reverse,{{recovered_cancel,stream.epoch,2,205}},std::move(fills));
    }
    run_corrected(true,1,0,Recovery::Ready,false,false,true,&resume_config);
    assert(std::filesystem::file_size(risk_path)>risk_size &&
           std::filesystem::file_size(correction_path)>0);
    const auto recovered_risk_size=std::filesystem::file_size(risk_path);
    const auto recovered_oms_size=std::filesystem::file_size(oms_path);
    // OMJ adds the reverse and, when authorized, the late fill. No second cancel frame.
    constexpr std::uintmax_t command_frame_bytes=100;
    assert(recovered_oms_size==oms_size+(recover_late_fill ? 2 : 1)*command_frame_bytes);
    run_corrected(true,1,0,Recovery::Ready,false,false,true,&resume_config);
    assert(std::filesystem::file_size(risk_path)==recovered_risk_size &&
           std::filesystem::file_size(oms_path)==recovered_oms_size);
    std::filesystem::remove_all(dir);
    return 0;
  }
  if (!tracing) {
    const auto held_outbox=dir/"legacy-route-held.gro2";
    std::filesystem::rename(outbox_path,held_outbox);
    run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true,
                  &resume_config);
    std::filesystem::rename(held_outbox,outbox_path);
    assert(std::filesystem::file_size(correction_path)==0);
  }
  run_corrected(true,1,0,Recovery::Ready,false,false,true,&resume_config);
  if (tracing) {
    std::filesystem::remove_all(dir);
    return 0;
  }
  {
    trading_sim::Grc2SourceWitnessV1 witness(
        trading_sim::grc2_source_witness_path_v1(grc1_path),binding,
        trading_sim::Grc2SourceWitnessOpenModeV1::RecoverExisting);
    const auto witnessed=witness.high_water();
    assert(witnessed && recovered_group_cut &&
           witnessed->sequence==recovered_group_cut->sequence &&
           witnessed->byte_size==recovered_group_cut->byte_size &&
           witnessed->prefix_crc32==recovered_group_cut->crc32);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    oms::DurableReservationLedger oms(oms_path,
        oms::DurableReservationOpenMode::RecoverExisting);
    execution_flow::DurableCorrectionRecoveryV2 recovery(correction_checkpoint_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        recovery.binding().correction_file);
    const risk::RiskCorrectionEvidenceV1 evidence{&ingress,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        std::vector<const execution::ExecutionIngressJournal*>{&ingress},{evidence});
    assert(recovery.checkpointed() && corrections.records().size()==1);
    assert(!ingress.validated_classified_prefix_cut(3));
    assert(!ingress.validated_classified_prefix_cut(4));
    assert(ingress.validated_classified_prefix_cut(5));
    const auto original=ingress.ledger().find({1,90,70,701});
    const auto late_fill=ingress.ledger().find({1,90,70,704});
    assert(original && late_fill);
    const auto applied_cut=risk.journal_position();
    assert(applied_cut && risk::ExternalCorrectionReconcilerV1::resume_verified(
        risk,oms,ingress,ingress,corrections,recovery,1,
        *original,reverse)==risk::CorrectionReconcileStatusV1::Replay);
    assert(risk.journal_position()==applied_cut);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,ingress,1,501,206,*late_fill)==risk::FillReconcileStatusV1::Applied);
  }
  auto interior_config=valid_config;
  interior_config.grc2_path=dir/"interior.grc2";
  interior_config.anchor_path=dir/"interior.gra2";
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    const auto raw=ingress.validated_raw_correction_cut(reverse);
    assert(raw);
    auto interior_record=valid_record;
    interior_record.ingress={stream,ingress_file,3,raw->first,raw->second};
    trading_sim::Grc2CausalJournalV1 journal(interior_config.grc2_path,binding,5);
    assert(journal.healthy() && journal.file_identity());
    trading_sim::Grc2TransitionAnchorV1 anchor(
        interior_config.anchor_path,interior_config.grc2_path,binding,
        trading_sim::Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
    assert(anchor.healthy());
    const auto ack=journal.append(interior_record);
    assert(ack && anchor.witness_write(*ack));
  }
  run_corrected(true,1,0,Recovery::ReplayMismatch,false,false,true,
                &interior_config);
  run_corrected(false,1,0,Recovery::SourceUnavailable);
  run_corrected(true,999,0,Recovery::ReplayMismatch);
  run_corrected(true,1,1,Recovery::ActivationFailed);
  run_corrected(true,1,2,Recovery::ActivationFailed);
  run_corrected(true,1,0,Recovery::ActivationFailed,false,false,false,nullptr,3);
  run_corrected(true,1,0,Recovery::ActivationFailed,false,false,false,nullptr,3,
                valid_config.anchor_path);
  run_corrected(true,1,0,Recovery::ActivationFailed,false,false,false,nullptr,3,outbox_path);
  run_corrected(true,1,0,Recovery::ActivationFailed,false,false,false,nullptr,0,
                outbox_path,true);
  run_corrected(true,1,0,Recovery::Ready,false,false,true);
  const auto moved_checkpoint=dir/"unavailable-correction.gtr";
  std::filesystem::rename(correction_checkpoint_path,moved_checkpoint);
  run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true);
  assert(!std::filesystem::exists(correction_checkpoint_path));
  std::filesystem::rename(moved_checkpoint,correction_checkpoint_path);
  const auto moved_journal=dir/"original-correction.gtc";
  std::filesystem::rename(correction_path,moved_journal);
  std::filesystem::copy_file(moved_journal,correction_path);
  run_corrected(true,1,0,Recovery::SourceUnavailable,false,false,true);
  std::filesystem::remove(correction_path);
  std::filesystem::rename(moved_journal,correction_path);
  run_corrected(true,1,0,Recovery::Ready,false,false,true);
  {
    assert(recovered_group_cut);
    execution::ExecutionIngressJournal source(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(source.validates_complete_prefix_cut(*recovered_group_cut) &&
           source.last_durable_sequence()==recovered_group_cut->sequence);
    execution_flow::DurableCorrectionRecoveryV2 checkpoint(correction_checkpoint_path);
    execution::DurableCorrectionJournalV2 journal(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint.binding().correction_file);
    oms::DurableReservationLedger oms(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    const std::vector<positions::CorrectionSourceLocationV2> locations{
        {stream,correction_path,correction_checkpoint_path}};
    const std::vector<const execution::ExecutionIngressJournal*> sources{&source};
    const std::vector<positions::OpenedCorrectionSourceV2> opened{
        {stream,&journal,&checkpoint}};
    const auto projected=positions::PositionDeltaProjectionV2::rebuild_opened(
        *manifest,registry,oms,locations,sources,opened);
    assert(projected && projected->delta_lots(1,10,40)==1);
    const auto position_path=dir/"group.position";
    {
      positions::DurablePositionCheckpointV2 position(position_path,78);
      assert(position.capture(1,*manifest,registry,oms,locations,sources,opened));
    }
    positions::DurablePositionCheckpointV2 position(
        position_path,78,positions::PositionCheckpointOpenModeV2::RecoverExisting);
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,locations,sources,opened);
    assert(handoff && handoff->snapshot_token().sources.size()==1);
    const auto& settlement_source=handoff->snapshot_token().sources.front();
    assert(settlement_source.device==ingress_file.device &&
           settlement_source.inode==ingress_file.inode &&
           settlement_source.durable_sequence==recovered_group_cut->sequence &&
           settlement_source.classified_sequence==recovered_group_cut->sequence);
    const auto assert_lines=[&](const auto& lines) {
      assert(lines.size()==2 &&
             lines[0].original.execution_id==601 && lines[0].effective_lots==0 &&
             lines[0].correction && lines[0].correction->tie()==reverse.tie() &&
             lines[1].original.execution_id==602 && lines[1].effective_lots==1 &&
             !lines[1].correction);
    };
    assert_lines(handoff->lines());
    const auto inbox_path=dir/"group.gsi";
    const auto position_cut=handoff->checkpoint_cut();
    const std::array checkpoint_identity{position_cut[0],position_cut[1]};
    {
      settlement::DurableSettlementInboxV1 inbox(
          inbox_path,79,checkpoint_identity,
          settlement::SettlementInboxOpenModeV1::CreateNew);
      const auto delivered=inbox.deliver(*handoff);
      assert(delivered.status==settlement::SettlementInboxStatusV1::Committed &&
             delivered.checkpoint_cut==position_cut);
    }
    settlement::DurableSettlementInboxV1 inbox(inbox_path,79,checkpoint_identity);
    const auto latest=inbox.latest_lines();
    assert(latest);
    assert_lines(*latest);
    const auto replayed=inbox.deliver(*handoff);
    assert(replayed.status==settlement::SettlementInboxStatusV1::Replay &&
           replayed.checkpoint_cut==position_cut);
  }
  run_corrected(true,1,0,Recovery::Ready,true,false,true);
  run_corrected(true,1,0,Recovery::Ready,true);
  run_corrected(true,1,0,Recovery::Ready,false,true);
  run_corrected(true,1,0,Recovery::Ready,false,false,false,nullptr,5);
  {
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(ingress.healthy() && ingress.last_durable_sequence()==6);
  }
  std::filesystem::remove_all(dir);
}
