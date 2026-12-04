#include <gtrader/contracts/external_cancel_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <cassert>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-cancel-ingress-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const auto path=std::filesystem::path(pattern)/"cancel.gtw";
  const execution::IngressStreamV1 stream{1,94,11,46};
  const contracts::ExternalCancelConfirmedV1 confirmed{
      {901,1,11,94,1,301,1001,1},7,5001,8001,41,
      10,1001,1,1101,99,contracts::Side::Buy,2};
  {
    execution::ExecutionIngressJournal ingress(path,stream);
    assert(ingress.healthy());
    const auto first=ingress.append_cancel_confirmed(confirmed);
    assert(first.ack==execution::AckLevel::BusinessApplied);
    const auto first_cut=ingress.validated_complete_prefix_cut();
    assert(first_cut && first_cut->sequence==1);
    const auto cancel_cut=ingress.validated_classified_prefix_cut(1);
    assert(cancel_cut && cancel_cut->sequence==first_cut->sequence &&
           cancel_cut->byte_size==first_cut->byte_size &&
           cancel_cut->crc32==first_cut->crc32);
    assert(ingress.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::Replay);
    auto changed=confirmed;
    changed.cancelled_lots=1;
    assert(ingress.append_cancel_confirmed(changed).status==
           execution::IngressAppendStatus::IdentityConflict);
    const auto facts=ingress.cancel_facts_snapshot();
    assert(facts.size()==1 && facts.front()==confirmed);
  }
  {
    execution::ExecutionIngressJournal recovered(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.cancel_facts_snapshot().size()==1);
    assert(recovered.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::Replay);
    auto gap=confirmed;
    gap.envelope.event_id=902;
    gap.envelope.producer_sequence=3;
    gap.cancel_ack_id=8002;
    assert(recovered.append_cancel_confirmed(gap).status==
           execution::IngressAppendStatus::SequenceGap);
    auto second=gap;
    second.envelope.producer_sequence=2;
    assert(recovered.append_cancel_confirmed(second).ack==
           execution::AckLevel::BusinessApplied);
    const auto second_cut=recovered.validated_classified_prefix_cut(2);
    assert(second_cut && second_cut->sequence==2);
    auto reused_ack=gap;
    reused_ack.envelope.event_id=903;
    reused_ack.cancel_request_id=42;
    assert(recovered.append_cancel_confirmed(reused_ack).status==
           execution::IngressAppendStatus::ExecutionConflict);
    gap.envelope.event_id=903;
    gap.cancel_ack_id=8003;
    assert(recovered.append_cancel_confirmed(gap).ack==
           execution::AckLevel::BusinessApplied);
    const auto final_cut=recovered.validated_complete_prefix_cut();
    assert(final_cut && final_cut->sequence==3);
  }
  const auto complete_size=std::filesystem::file_size(path);
  const int descriptor=::open(path.c_str(),O_WRONLY|O_APPEND);
  assert(descriptor>=0);
  const char torn[3]={'G','T','W'};
  assert(::write(descriptor,torn,sizeof(torn))==sizeof(torn));
  assert(::close(descriptor)==0);
  {
    execution::ExecutionIngressJournal recovered(
        path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy() &&
           recovered.recovery_status()==
               execution::JournalRecoveryStatus::RecoveredTornTail);
    assert(std::filesystem::file_size(path)==complete_size);
    assert(recovered.cancel_facts_snapshot().size()==3);
  }
  const auto failed_path=std::filesystem::path(pattern)/"failed-cancel.gtw";
  {
    execution::ExecutionIngressJournal failed(failed_path,stream,
        [](int) { errno=EIO; return -1; });
    assert(failed.healthy());
    assert(failed.append_cancel_confirmed(confirmed).status==
           execution::IngressAppendStatus::IoError);
    assert(!failed.healthy());
  }
  {
    execution::ExecutionIngressJournal recovered(
        failed_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy());
    const auto facts=recovered.cancel_facts_snapshot();
    assert(facts.size()<=1);
    if (facts.empty())
      assert(recovered.append_cancel_confirmed(confirmed).ack==
             execution::AckLevel::BusinessApplied);
    else
      assert(recovered.append_cancel_confirmed(confirmed).status==
             execution::IngressAppendStatus::Replay);
    assert(recovered.cancel_facts_snapshot().size()==1);
  }
  std::filesystem::remove_all(std::filesystem::path(pattern));
}
