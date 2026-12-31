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
  assert(!index.find_recent({0,0}));
}

void conditional_insert() {
  Index index(5);
  unsigned calls=0;
  bool accept=false;
  auto commit=[&]() noexcept { ++calls; return accept; };
  for (auto key:{1u,2u,10u,8u,7u}) {
    const auto size=index.size();
    accept=false;
    assert(!index.insert_if({1,key},key,commit));
    assert(!index.find({1,key}) && index.size()==size);
    accept=true;
    assert(index.insert_if({1,key},key,commit));
    assert(!index.insert_if({1,key},999,commit));
    assert(index.find({1,key})==key && calls==2*(size+1));
  }
  assert(!index.insert_if({1,6},6,commit) && calls==10);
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

void dense_then_sparse() {
  Index index(1024);
  for (std::size_t i=0;i<256;++i) assert(index.insert({17,i+1},2000-i));
  assert(index.insert({18,1},0) && index.insert({17,258},42));
  auto copy=index;
  for (auto* x:{&index,&copy}) {
    assert(!x->insert({17,200},42));
    assert(!x->insert({18,1},99));
    for (std::size_t i=0;i<765;++i) assert(x->insert({19,765-i},i));
    assert(x->insert({17,257},77) && x->size()==1024);
    for (std::size_t i=0;i<256;++i) assert(x->find({17,i+1})==2000-i);
    assert(x->find({17,257})==77 && x->find({17,258})==42 && x->find({18,1})==0);
    assert(!x->find({17,0}) && !x->find({18,257}));
  }
  Index generated(35);
  assert(generated.insert({9,200},200) && !generated.insert({9,200},0));
  for (std::size_t i=0;i<32;++i) assert(generated.insert({9,i},i+50));
  assert(generated.insert({9,UINT64_MAX},5) && generated.insert({7,0},7));
  assert(generated.find({9,200})==200 && generated.find({9,UINT64_MAX})==5);
  for (std::size_t i=0;i<32;++i) assert(generated.find({9,i})==i+50);
  assert(!generated.find({9,32}) && generated.find({7,0})==7);
  Index edge(4);
  assert(edge.insert({1,UINT64_MAX-1},1) && edge.insert({1,UINT64_MAX},2));
  assert(edge.insert({1,0},3) && edge.find({1,0})==3 && edge.find({1,UINT64_MAX})==2);
}

void strided_native_ids() {
  using Strided=gtrader::runtime::FixedIndexV1<2,true>;
  static_assert(sizeof(Strided)==sizeof(Index));
  // Each account hands eight interleaved bindings one sequence of IDs.
  // A different leading word denotes another width or server.
  for (std::uint64_t stride:{1ULL,3ULL,8ULL,17ULL}) {
    Strided ids(1024);
    assert(ids.insert({91,UINT64_MAX},SIZE_MAX));
    const auto first=UINT64_MAX-510*stride;
    for (std::size_t i=0;i<=510;++i) {
      Strided::Key key{6,first+i*stride};
      ids.warm_next();
      assert(!ids.find(key) && ids.insert(key,i) && !ids.insert(key,99));
      assert(!ids.find({7,key.back()}));
      if (stride>1 && i) assert(!ids.find({6,key.back()-1}));
    }
    // Wrapping or filling a gap must not disturb the immutable prefix.
    assert(ids.insert({6,0},700) && ids.insert({7,UINT64_MAX},701));
    if (stride>1) assert(ids.insert({6,UINT64_MAX-1},702));
    auto copy=ids;
    auto moved=std::move(copy);
    assert(!copy.size() && !copy.capacity());
    for (auto* x:{&ids,&moved}) {
      for (std::size_t i=0;i<=510;++i)
        assert(x->find({6,first+i*stride})==i);
      assert(x->find({91,UINT64_MAX})==SIZE_MAX && x->find({6,0})==700);
      if (stride>1) assert(x->find({6,UINT64_MAX-1})==702);
      assert(x->find({7,UINT64_MAX})==701 && !x->insert({6,UINT64_MAX},0));
    }
  }
  Strided wide(4);
  assert(wide.insert({3,6},1) && wide.insert({4,0},2) &&
         wide.insert({4,UINT64_MAX},3) && wide.insert({4,1},4));
  assert(wide.find({4,0})==2 && wide.find({4,UINT64_MAX})==3 && wide.find({4,1})==4);
  Strided width(6);
  assert(width.insert({1,1},1) && width.insert({1,9},2) && width.insert({2,17},3) &&
         width.insert({2,25},4) && !width.find({1,17}) && !width.find({3,25}));
  assert(width.insert({3,17},5) && width.insert({2,33},6));
  assert(width.find({1,9})==2 && width.find({2,17})==3 && width.find({2,25})==4 &&
         width.find({3,17})==5 && width.find({2,33})==6);
}

void interleaved_reservations() {
  Index index(1024);
  for (std::size_t i=0;i<1024;++i) {
    // Independent strategies issue from disjoint ranges in the same segment.
    const Index::Key key{7,1+(i%4)*10000+i/4};
    assert(!index.find_recent(key));
    assert(index.insert(key,1023-i));
    assert(index.find_recent(key)==1023-i);
    assert(!index.find_recent({8,key.back()}));
    assert(!index.insert(key,42) && index.find_recent(key)==1023-i);
    assert(index.find_recent({7,1})==1023);
  }
  auto moved=std::move(index);
  check_empty(index);
  for (std::size_t i=0;i<1024;++i)
    assert(moved.find_recent({7,1+(i%4)*10000+i/4})==1023-i);
}

void retained_keys() {
  constexpr std::size_t count=4096;
  for (const bool descending:{false,true}) {
    Index index(count);
    for (std::size_t i=0;i<count;++i) {
      const Index::Key key{17,descending ? count-i : i+1};
      index.warm_next();
      assert(index.size()==i && !index.find(key));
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
  conditional_insert();
  transfer_slots();
  dense_then_sparse();
  strided_native_ids();
  interleaved_reservations();
  retained_keys();
  published_batch();
}
