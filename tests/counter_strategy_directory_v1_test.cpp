#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Word=std::uint64_t;
using Directory=CounterStrategyDirectoryV1;
using Entry=CounterStrategyInstanceV1;
using Kind=MemoryRouteKindV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
// Two instances of the same strategy and a different strategy.
constexpr std::array roster{Entry{11,101,4},Entry{11,102,4},Entry{17,202,9}};
constexpr CounterReferenceRangeV1 range{scope,73,100000000000ULL,64,65,301,902,1,802,86,3};

MemoryRouteFactV1 submit(Word quote,Word slot) {
  return {0,Kind::Submit,{86+slot,99+quote,1,10,902+slot,1,802+slot,
          7,99,4,slot+1,contracts::Side::Buy,100,31},quote,0,301+slot,0,0,4};
}

void directory_is_bound_to_original_session_and_ordered_instances() {
  test::MemoryFixture f;
  auto input=roster;
  const auto make=[&] { return Directory::make(range,21,28,input,f.slots); };
  auto d=make();
  assert(d && *d==*make() && d->binding()==make()->binding());
  const auto issued=d->binding();
  ++input[1].revision;
  assert(d->binding()==issued && d->lookup(21,28,range.first_ref+1)==roster[1]);
  assert(*d!=*make() && issued!=make()->binding());
  input=roster;
  assert(issued!=Directory::make(range,21,29,input,f.slots)->binding());
  auto other=range;
  ++other.scope.account_id;
  assert(issued!=Directory::make(other,21,28,input,f.slots)->binding());
  assert(!Directory::make(range,0,28,input,f.slots));
  assert(!Directory::make(range,21,0,input,f.slots));
  assert(!Directory::make(range,21,28,std::span(input).first(2),f.slots));
  for (auto invalid:{Entry{0,101,4},Entry{11,0,4},Entry{11,101,0},Entry{17,102,9},roster[2]}) {
    input[0]=invalid;
    assert(!make());
  }
  input=roster;
  ++f.slots.back().plan_id;
  assert(!make());
}

void numbers_fit_twelve_digits_without_wrapping() {
  test::MemoryFixture f;
  auto r=range;
  r.first_ref=1000000000000ULL-r.max_quote*r.slots*r.strategy_count;
  const auto make=[&] { return Directory::make(r,21,28,roster,f.slots); };
  const auto d=make();
  assert(d && d->reference(submit(65,63),2,roster[2])==999999999999ULL);
  assert(d->lookup(21,28,999999999999ULL)==roster[2] && !d->lookup(21,28,1000000000000ULL));
  ++r.first_ref;
  assert(!make());
  r=range;
  for (Word count:{Word{0},UINT64_MAX}) {
    r.strategy_count=count;
    assert(!r.matches(scope,73,65,f.slots));
  }
  r=range;
  r.max_quote=UINT64_MAX/r.slots+1;
  assert(!r.matches(scope,73,r.max_quote,f.slots));
}

void ordered_references_and_cancels_require_no_allocation() {
  test::MemoryFixture f;
  const auto d=Directory::make(range,21,28,roster,f.slots);
  assert(d);
  runtime::HotPathIoScopeV1 hot;
  assert(!Directory::make(range,21,28,roster,f.slots) && d->binding().empty());
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  Word previous=0;
  for (Word quote=1;quote<=65;++quote) {
    for (Word slot=0;slot<64;++slot) {
      const auto order=submit(quote,slot);
      assert(!range.reference(order));
      for (Word i=0;i<roster.size();++i) {
        const auto ref=range.first_ref+((quote-1)*64+slot)*3+i;
        const auto id=d->reference(order,i,roster[i]);
        const auto entry=d->lookup(21,28,ref);
        if (slot>=quote) {
          assert(!id && !entry);
          continue;
        }
        assert(id==ref && ref>previous && entry==roster[i]);
        previous=ref;
        MemoryRouteFactV1 cancel{0,Kind::CancelRequest,order.plan,quote,0,991,0,991};
        assert(d->reference(cancel,i,roster[i])==id);
        ++cancel.event_id;
        assert(!d->reference(cancel,i,roster[i]));
      }
    }
  }
  auto order=submit(1,0);
  assert(!d->reference(order,0,roster[1]) && !d->reference(order,3,roster[0]));
  assert(!d->reference(order,0,Entry{11,101,5}));
  assert(!d->lookup(22,28,range.first_ref) && !d->lookup(21,29,range.first_ref));
  assert(!d->lookup(21,28,range.first_ref-1) && !d->lookup(21,28,UINT64_MAX));
  assert(!d->reference(submit(66,63),0,roster[0]));
  ++order.event_id;
  assert(!d->reference(order,0,roster[0]));
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
}
} // namespace

int main() {
  directory_is_bound_to_original_session_and_ordered_instances();
  numbers_fit_twelve_digits_without_wrapping();
  ordered_references_and_cancels_require_no_allocation();
}
