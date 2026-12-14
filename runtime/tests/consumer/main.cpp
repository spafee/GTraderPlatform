#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/runtime/durable_plugin_approval_v1.hpp>
#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>
#include <gtrader/runtime/trading_application_host_group_v1.hpp>
#include <gtrader/runtime/in_process_message_bus_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>
#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/single_producer_admission_v1.hpp>
#include <gtrader/runtime/stream_message_port_v1.hpp>
#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>

#include <array>
#include <chrono>

template<class Group>
bool verify_host_group_lifecycle_sdk(Group& host_group) {
  if constexpr (requires(Group& candidate,std::chrono::steady_clock::time_point deadline) {
                  candidate.snapshot();
                  candidate.request_start();
                  candidate.finish_start_until(deadline);
                }) {
    const auto snapshot=host_group.snapshot();
    return snapshot &&
        snapshot->stage==gtrader::runtime::TradingApplicationHostGroupStageV1::Configuring &&
        snapshot->owner_count==0 &&
        host_group.request_start()==gtrader::runtime::TradingApplicationStatusV1::InvalidConfig &&
        host_group.finish_start_until(std::chrono::steady_clock::now())==
            gtrader::runtime::TradingApplicationStatusV1::WrongState;
  }
  return false;
}

int main() {
  using namespace gtrader::runtime;

  if (!verified_file_cut_v1(__FILE__)) return 13;

  TradingApplicationHostGroupV1 host_group;
  if (!verify_host_group_lifecycle_sdk(host_group)) return 12;

  PluginProcessV1 plugin_process;
  std::array<std::uint8_t,32> sample_digest{};
  const std::array<std::uint8_t,1> sample{1};
  const bool sha_available=plugin_sha256_bytes_v1(sample,sample_digest);
  if (!sha_available && sample_digest!=std::array<std::uint8_t,32>{}) return 10;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  Sha256PrefixV1 stream_sha;
  std::array<std::uint8_t,32> streamed{};
  if (stream_sha.append(sample)!=sha_available ||
      stream_sha.snapshot(sample.size(),streamed)!=sha_available ||
      streamed!=sample_digest) return 14;
#endif
  PluginApprovalRecordV1 approval{};
  const auto approval_bytes=encode_plugin_approval_record_v1(approval);
  if (decode_plugin_approval_record_v1(approval_bytes) ||
      DurablePluginApprovalV1::recover({},approval.manifest.scope_digest,
          approval.manifest.capability)) return 9;
  constexpr std::array<std::uint8_t,32> no_digest{};
  if (plugin_process.run("","",{},no_digest,{},0,
          std::chrono::milliseconds(0))) return 8;

  if (!journal_read_exact_v1(-1,0,nullptr,0) ||
      !journal_write_exact_v1(-1,nullptr,0) || journal_crc32_v1({})!=0)
    return 5;
  constexpr std::array<std::uint8_t,1> uncommitted{1};
  if (journal_commit_bytes_v1(-1,uncommitted)!=
      JournalCommitStatusV1::NotAttempted) return 13;

  BoundedSpscQueueV1<EventEnvelopeV1> queue(1);
  const EventEnvelopeV1 event{1,1,7,9,1};
  std::array<std::uint8_t,kRuntimeMessageHeaderSizeV1> frame{};
  const auto encoded=encode_runtime_message_v1({event,1,{}},frame);
  StreamMessagePortV1 invalid_port(-1);
  TcpAuthSourceV1 tcp_source{1,7,9,1,1,{}};
  tcp_source.key.fill(1);
  if (encoded.status!=MessageWireStatusV1::Ok ||
      decode_runtime_message_v1(frame).status!=MessageWireStatusV1::Ok ||
      invalid_port.poll_send()!=StreamMessageStatusV1::InvalidSocket ||
      authenticate_tcp_client_v1(-1,tcp_source,
          std::chrono::steady_clock::now()+std::chrono::seconds(1)))
    return 6;
  const std::array subscriptions{MessageBusSubscriptionV1{1,1,1}};
  InProcessMessageBusV1 bus(subscriptions);
  if (bus.bind_producer()!=QueueStatusV1::Ok ||
      bus.bind_consumer(0)!=QueueStatusV1::Ok ||
      bus.try_publish({event,1,{}})!=MessageBusPublishStatusV1::Published ||
      bus.front(0).status!=QueueStatusV1::Ok ||
      bus.discard_front(0)!=QueueStatusV1::Ok)
    return 7;
  if (queue.bind_producer()!=QueueStatusV1::Ok ||
      queue.bind_consumer()!=QueueStatusV1::Ok ||
      queue.try_emplace(event)!=QueueStatusV1::Ok)
    return 1;
  const auto next=queue.try_take();
  if (!next.value || next.status!=QueueStatusV1::Ok)
    return 2;

  unsigned committed=0;
  PartitionTransitionV2 transition{
      &committed,
      [](void*,const EventEnvelopeV1&) noexcept {
        return PartitionPrepareStatusV2::Ready;
      },
      [](void* context,const EventEnvelopeV1&) noexcept {
        ++*static_cast<unsigned*>(context);
      }};
  InMemoryPartitionExecutorV1 executor(1,7,9,1,2);
  const std::array ports{CompletionPortV1{
      nullptr,[](void*) noexcept { return CompletionPollStatusV1::Empty; }}};
  InMemoryPartitionEventLoopV1 loop(executor,transition,ports);
  if (!executor.bind_producer() || !loop.bind_owner()) return 3;
  SingleProducerAdmissionV1 admission;
  {
    const auto ticket=admission.try_enter();
    if (!ticket ||
        executor.try_submit(*next.value)!=PartitionSubmitStatusV1::Accepted)
      return 3;
  }
  admission.close();
  InMemoryPartitionSchedulerV1 scheduler(1);
  if (scheduler.register_loop(loop)!=PartitionSchedulerStatusV1::Ready) return 11;
  std::array<PartitionVisitV1,1> visits{};
  const auto result=scheduler.run(visits);
  return admission.close_complete() &&
      result.status==PartitionSchedulerStatusV1::Ready && result.visited==1 &&
      visits[0].key==PartitionKeyV1{1,7} &&
      visits[0].tick.status==EventLoopTickStatusV1::Progress && committed==1 ? 0 : 4;
}
