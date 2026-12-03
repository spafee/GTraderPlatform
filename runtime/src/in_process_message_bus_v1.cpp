#include <gtrader/runtime/in_process_message_bus_v1.hpp>

#include <algorithm>
#include <array>
#include <cstring>

namespace gtrader::runtime {
namespace {
using PublishStatus=MessageBusPublishStatusV1;
constexpr auto kMaxFrameSize=kRuntimeMessageHeaderSizeV1+kRuntimeMessageMaxPayloadV1;

struct Frame {
  explicit Frame(std::span<const std::uint8_t> wire) noexcept :size(wire.size()) {
    std::memcpy(bytes.data(),wire.data(),size);
  }

  [[nodiscard]] std::span<const std::uint8_t> wire() const noexcept {
    return std::span{bytes}.first(size);
  }

  std::size_t size;
  std::array<std::uint8_t,kMaxFrameSize> bytes;
};

bool matches(const MessageBusSubscriptionV2& config,
             const RuntimeMessageViewV1& message) noexcept {
  return config.tenant==message.envelope.tenant_id &&
         config.kind==message.kind &&
         (config.partition_key==0 ||
          config.partition_key==message.envelope.partition_key) &&
         (config.producer_id==0 ||
          config.producer_id==message.envelope.producer_id);
}
} // namespace

struct InProcessMessageBusV1::Subscription {
  explicit Subscription(MessageBusSubscriptionV2 entry)
      :config(entry),queue(entry.capacity) {}

  MessageBusSubscriptionV2 config;
  BoundedSpscQueueV1<Frame> queue;
};

InProcessMessageBusV1::InProcessMessageBusV1(
    std::span<const MessageBusSubscriptionV1> config) {
  if (!std::ranges::all_of(config,[](const auto& entry) {
        return entry.tenant!=0 && entry.kind!=0 && entry.capacity!=0;
      })) return;
  subscriptions_.reserve(config.size());
  for (const auto& entry : config)
    subscriptions_.push_back(std::make_unique<Subscription>(
        MessageBusSubscriptionV2{entry.tenant,entry.kind,entry.capacity,0,0}));
}

InProcessMessageBusV1::InProcessMessageBusV1(
    std::span<const MessageBusSubscriptionV2> config) {
  if (!std::ranges::all_of(config,[](const auto& entry) {
        return entry.tenant!=0 && entry.kind!=0 && entry.capacity!=0;
      })) return;
  subscriptions_.reserve(config.size());
  for (const auto& entry : config)
    subscriptions_.push_back(std::make_unique<Subscription>(entry));
}

InProcessMessageBusV1::~InProcessMessageBusV1()=default;

QueueStatusV1 InProcessMessageBusV1::bind_producer() noexcept {
  if (!valid()) return QueueStatusV1::InvalidConfig;
  std::uint8_t unbound=0;
  if (!producer_state_.compare_exchange_strong(
          unbound,1,std::memory_order_acq_rel,std::memory_order_acquire))
    return unbound==2 && producer_==std::this_thread::get_id() ?
           QueueStatusV1::Ok : QueueStatusV1::WrongThread;
  producer_=std::this_thread::get_id();
  for (const auto& subscriber : subscriptions_)
    if (subscriber->queue.bind_producer()!=QueueStatusV1::Ok)
      return QueueStatusV1::InvalidConfig;
  producer_state_.store(2,std::memory_order_release);
  return QueueStatusV1::Ok;
}

QueueStatusV1 InProcessMessageBusV1::bind_consumer(std::size_t index) noexcept {
  if (index>=subscriptions_.size()) return QueueStatusV1::InvalidConfig;
  return subscriptions_[index]->queue.bind_consumer();
}

PublishStatus InProcessMessageBusV1::try_publish(
    const RuntimeMessageViewV1& message) noexcept {
  if (!valid()) return PublishStatus::Unavailable;
  if (producer_state_.load(std::memory_order_acquire)!=2 ||
      producer_!=std::this_thread::get_id()) return PublishStatus::WrongThread;
  if (faulted_) return PublishStatus::Unavailable;

  std::array<std::uint8_t,kMaxFrameSize> frame;
  const auto encoded=encode_runtime_message_v1(message,frame);
  if (encoded.status!=MessageWireStatusV1::Ok) return PublishStatus::InvalidFrame;
  const auto wire=std::span<const std::uint8_t>{frame}.first(encoded.size);
  bool matched=false;
  for (auto it=subscriptions_.begin();it!=subscriptions_.end();++it) {
    auto& subscriber=**it;
    if (!matches(subscriber.config,message)) continue;
    const auto result=subscriber.queue.try_reserve(wire);
    if (result!=QueueStatusV1::Ok) {
      for (auto previous=subscriptions_.begin();previous!=it;++previous)
        if (matches((*previous)->config,message) &&
            (*previous)->queue.abort_reserved()!=QueueStatusV1::Ok)
          faulted_=true;
      return !faulted_ && result==QueueStatusV1::Full ?
             PublishStatus::Backpressure : PublishStatus::Unavailable;
    }
    matched=true;
  }
  for (const auto& subscriber : subscriptions_)
    if (matches(subscriber->config,message) &&
        subscriber->queue.publish_reserved()!=QueueStatusV1::Ok)
      faulted_=true;
  if (faulted_) return PublishStatus::Unavailable;
  return matched ? PublishStatus::Published : PublishStatus::NoSubscriber;
}

MessageBusFrontV1 InProcessMessageBusV1::front(std::size_t index) noexcept {
  if (index>=subscriptions_.size()) return {};
  const auto frame=subscriptions_[index]->queue.front();
  if (frame.status!=QueueStatusV1::Ok) return {frame.status,{}};
  const auto decoded=decode_runtime_message_v1(frame.value->wire());
  if (decoded.status!=MessageWireStatusV1::Ok) return {};
  return {QueueStatusV1::Ok,decoded.message};
}

QueueStatusV1 InProcessMessageBusV1::discard_front(std::size_t index) noexcept {
  if (index>=subscriptions_.size()) return QueueStatusV1::InvalidConfig;
  return subscriptions_[index]->queue.discard_front();
}

} // namespace gtrader::runtime
