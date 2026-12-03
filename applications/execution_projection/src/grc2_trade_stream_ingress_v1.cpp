#include <gtrader/execution_projection/grc2_trade_stream_ingress_v1.hpp>

#include <algorithm>

namespace gtrader::execution_projection {

Grc2TradeStreamIngressV1::Grc2TradeStreamIngressV1(
    execution::IngressStreamV1 authorized_source,std::size_t capacity)
    :authorized_source_(authorized_source),
     queue_(authorized_source.tenant_id && authorized_source.producer_id &&
            authorized_source.partition_key && authorized_source.epoch ? capacity : 0) {}

runtime::QueueStatusV1 Grc2TradeStreamIngressV1::bind_worker() noexcept {
  return queue_.bind_producer();
}

runtime::QueueStatusV1 Grc2TradeStreamIngressV1::bind_owner() noexcept {
  return queue_.bind_consumer();
}

template<class Port>
Grc2TradeStreamPollStatusV1 Grc2TradeStreamIngressV1::poll_worker_port(
    Port& port) noexcept {
  using Poll=Grc2TradeStreamPollStatusV1;
  using Queue=runtime::QueueStatusV1;
  using Stream=runtime::StreamMessageStatusV1;

  const auto reservation=queue_.try_reserve();
  if (reservation==Queue::Full) return Poll::Backpressure;
  if (reservation!=Queue::Ok) return Poll::Unavailable;

  const auto incoming=port.poll_receive();
  if (incoming.status!=Stream::Message) {
    if (queue_.abort_reserved()!=Queue::Ok) return Poll::Unavailable;
    if (incoming.status==Stream::Pending || incoming.status==Stream::WouldBlock)
      return Poll::Pending;
    if (incoming.status==Stream::Closed) return Poll::Closed;
    if (incoming.status==Stream::WrongSource) return Poll::Rejected;
    if (incoming.status==Stream::Forbidden) return Poll::Unavailable;
    return Poll::StreamError;
  }

  const auto& envelope=incoming.message.envelope;
  const auto decoded=execution::decode_trade_report_message_v1(incoming.message);
  if (!decoded || envelope.tenant_id!=authorized_source_.tenant_id ||
      envelope.producer_id!=authorized_source_.producer_id ||
      envelope.partition_key!=authorized_source_.partition_key ||
      decoded->source_epoch!=authorized_source_.epoch) {
    const auto released=port.release_received();
    const auto aborted=queue_.abort_reserved();
    return released && aborted==Queue::Ok ? Poll::Rejected : Poll::Unavailable;
  }

  Frame frame;
  frame.envelope=envelope;
  std::ranges::copy(incoming.message.payload,frame.payload.begin());
  if (queue_.emplace_reserved(frame)!=Queue::Ok || !port.release_received() ||
      queue_.publish_reserved()!=Queue::Ok) {
    (void)queue_.abort_reserved();
    return Poll::Unavailable;
  }
  return Poll::Queued;
}

Grc2TradeStreamPollStatusV1 Grc2TradeStreamIngressV1::poll_worker(
    runtime::StreamMessagePortV1& port) noexcept {
  return poll_worker_port(port);
}

Grc2TradeStreamPollStatusV1 Grc2TradeStreamIngressV1::poll_worker(
    runtime::SourceBoundUnixReceiverV1& port) noexcept {
  return poll_worker_port(port);
}

Grc2TradeStreamPollStatusV1 Grc2TradeStreamIngressV1::poll_worker(
    runtime::AuthenticatedTcpReceiverV1& port) noexcept {
  return poll_worker_port(port);
}

Grc2TradeTransferStatusV1 Grc2TradeStreamIngressV1::transfer_one(
    AsyncPartitionStorageOwnerV1& owner) noexcept {
  using Transfer=Grc2TradeTransferStatusV1;
  using Queue=runtime::QueueStatusV1;
  using Submit=PartitionStorageSubmitStatusV1;

  const auto front=queue_.front();
  if (front.status==Queue::Empty) return Transfer::Idle;
  if (front.status!=Queue::Ok) return Transfer::Unavailable;
  const auto result=owner.try_submit_trade_message(
      {front.value->envelope,execution::kTradeReportMessageKindV1,front.value->payload});
  if (result==Submit::Backpressure) return Transfer::Backpressure;
  if (result==Submit::NotReady) return Transfer::NotReady;
  if (result==Submit::WrongThread) return Transfer::Unavailable;
  if (queue_.discard_front()!=Queue::Ok) return Transfer::Unavailable;
  return result==Submit::Accepted ? Transfer::Submitted : Transfer::Rejected;
}

} // namespace gtrader::execution_projection
