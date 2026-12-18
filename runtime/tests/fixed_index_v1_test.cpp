#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <cassert>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {
using Index=gtrader::runtime::FixedIndexV1<2>;
static_assert(std::is_nothrow_move_constructible_v<Index>);
static_assert(std::is_nothrow_move_assignable_v<Index>);
static_assert(std::is_nothrow_swappable_v<Index>);

void check_empty(Index& index) {
  assert(!index.size() && !index.capacity());
  assert(!index.find({0,0}) && !index.insert({0,0},0));
}

void transfer_slots() {
  Index source(3);
  assert(source.insert({0,0},SIZE_MAX));
  assert(source.insert({UINT64_MAX,0},0));
  assert(source.insert({0,UINT64_MAX},1));
  auto next=std::move(source);
  check_empty(source);
  Index receiver(1);
  assert(receiver.insert({3,7},8));
  receiver=std::move(next);
  check_empty(next);
  assert(!receiver.find({3,7}));
  auto& alias=receiver;
  receiver=std::move(alias);
  assert(receiver.find({0,0})==SIZE_MAX);
  auto original=receiver;
  auto a=std::tie(receiver),b=std::tie(source);
  a.swap(b);
  check_empty(receiver);
  assert(source.size()==3 && source.capacity()==3);
  assert(source.find({0,UINT64_MAX})==1 && source.find({UINT64_MAX,0})==0);
  next=original;
  assert(next.find({0,0})==SIZE_MAX);
}

void retained_keys() {
  constexpr std::size_t count=4096;
  for (const bool descending:{false,true}) {
    Index index(count);
    for (std::size_t i=0;i<count;++i) {
      const Index::Key key{17,descending ? count-i : i+1};
      assert(index.insert(key,i));
      assert(!index.insert(key,i+1));
      assert(index.size()==i+1);
    }
    assert(!index.insert({18,1},0) && !index.find({18,1}));
    for (std::size_t i=0;i<count;++i)
      assert(index.find({17,descending ? count-i : i+1})==i);
  }
}

// Exercise both installed headers together. A reservation must not be visible
// to the consumer, and inspecting a batch must not acknowledge any record.
void published_batch() {
  using Status=gtrader::runtime::QueueStatusV1;
  gtrader::runtime::BoundedSpscQueueV1<Index::Key> queue(2);
  assert(queue.bind_producer()==Status::Ok && queue.bind_consumer()==Status::Ok);
  assert(queue.try_emplace(Index::Key{7,1})==Status::Ok);
  assert(queue.try_reserve(Index::Key{7,2})==Status::Ok);
  assert(queue.peek(1).status==Status::Empty);
  assert(queue.publish_reserved()==Status::Ok);
  Index index(2);
  for (std::size_t i=0;i<2;++i) {
    const auto item=queue.peek(i);
    assert(item.status==Status::Ok && item.value && index.insert(*item.value,i));
  }
  assert(queue.pending()==2 && index.find({7,1})==0 && index.find({7,2})==1);
  assert(queue.discard_front()==Status::Ok && queue.pending()==1);
  assert(queue.front().value && index.find(*queue.front().value)==1);
}
} // namespace

int main() {
  transfer_slots();
  retained_keys();
  published_batch();
}
