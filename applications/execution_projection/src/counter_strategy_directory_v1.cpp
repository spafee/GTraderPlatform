#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::execution_projection {
using Directory=CounterStrategyDirectoryV1;

Directory::CounterStrategyDirectoryV1(CounterReferenceRangeV1 range,Word front,Word session,
                                     std::span<const Entry> entries)
    :range_(range),front_(front),session_(session),entries_(entries.begin(),entries.end()) {}

std::shared_ptr<const Directory> Directory::make(const CounterReferenceRangeV1& range,
    Word front,Word session,std::span<const Entry> entries,
    std::span<const InMemoryExecutionSlotV1> layout) {
  if (runtime::HotPathIoScopeV1::active() || !front || !session ||
      entries.size()!=range.strategy_count ||
      !range.matches(range.scope,range.config_version,range.max_quote,layout)) return {};
  // The issuer assigns increasing instance numbers. Never sort a changed
  // directory into a superficially equivalent one during recovery.
  Word last=0;
  for (const auto& entry:entries) {
    if (!entry.strategy || !entry.revision || entry.instance<=last) return {};
    last=entry.instance;
  }
  return std::shared_ptr<const Directory>(new const Directory(range,front,session,entries));
}

std::string Directory::binding() const {
  if (runtime::HotPathIoScopeV1::active()) return {};
  std::string bytes="STR1";
  const auto put=[&](Word x) {
    for (int n=56;n>=0;n-=8) bytes.push_back(static_cast<char>((x>>n)&255));
  };
  const auto& r=range_;
  const auto& s=r.scope;
  for (auto x:{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,
               s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,
               s.feed_partition,s.feed_epoch,r.config_version,r.first_ref,r.slots,r.max_quote,
               r.first_event,r.first_order,r.revision,r.first_reservation,r.first_plan,
               r.strategy_count,front_,session_}) put(x);
  for (const auto& e:entries_) { put(e.strategy); put(e.instance); put(e.revision); }
  return bytes;
}

std::optional<std::uint64_t> Directory::reference(const MemoryRouteFactV1& order,
    std::size_t index,Entry expected) const noexcept {
  if (index>=entries_.size() || entries_[index]!=expected) return {};
  if (order.kind==MemoryRouteKindV1::CancelRequest) {
    if (!valid_memory_route_fact_v1(order,range_.scope,0,0)) return {};
    const auto slot=order.plan.order_id-range_.first_order;
    if (slot>=range_.slots) return {};
    const MemoryRouteFactV1 submit{0,MemoryRouteKindV1::Submit,order.plan,order.quote_sequence,
                                   0,range_.first_event+slot,0,0,order.plan.lots};
    return range_.encode(submit,index);
  }
  return range_.encode(order,index);
}

bool Directory::matches(const MemoryRouteFactV1& command,Word ref) const noexcept {
  if (ref<range_.first_ref) return false;
  const auto index=(ref-range_.first_ref)%range_.strategy_count;
  return reference(command,index,entries_[index])==ref;
}

std::optional<CounterStrategyInstanceV1> Directory::lookup(
    Word front,Word session_id,Word ref) const noexcept {
  if (!session(front,session_id) || ref<range_.first_ref) return {};
  const auto delta=ref-range_.first_ref;
  const auto ordinal=delta/range_.strategy_count;
  const auto quote=ordinal/range_.slots;
  if (quote>=range_.max_quote || ordinal%range_.slots>quote) return {};
  return entries_[delta%range_.strategy_count];
}
} // namespace gtrader::execution_projection
