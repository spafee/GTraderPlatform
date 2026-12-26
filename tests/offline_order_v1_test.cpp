#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <cassert>

using namespace gtrader::execution_projection;
using namespace offline;
struct Probe:OfflineOrderV1 {
  ExecutionLedgerV1 ledger{40};
  MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  Fact command{0,Kind::Submit,{1,2,1,10,3,1,4,7,99,40,5,
      gtrader::contracts::Side::Sell,100,31},1,0,1,0,0,40};
  using OfflineOrderV1::begin;
  using OfflineOrderV1::fill;
  using OfflineOrderV1::working;
  using OfflineOrderV1::request_cancel;
  using OfflineOrderV1::cancelled;
  void start() {
    assert(begin(scope,command,0.25,ledger));
    assert(working(" 01",0,{2,11}).result==Result::Emit);
  }
};
int main() {
  Probe volume;
  volume.start();
  for (U i=0;i<40;++i) {
    char id[]{'t',char('A'+i),0};
    auto u=volume.fill(" 01",id,1,25.25,{3+i,12+i});
    assert(u.result==Result::Emit && u.fact.price_ticks==101 && u.fact.lots==1);
  }
  assert(volume.fill(" 01","tA",1,25.25,{43,52}).result==Result::Duplicate);
  assert(volume.fill(" 01","extra",1,25.25,{43,52}).result==Result::Frozen);
  assert(!volume.begin(volume.scope,volume.command,0.25,volume.ledger));
  Probe price;
  price.start();
  assert(price.fill(" 01","a",1,24.75,{3,12}).result==Result::Frozen);
  Probe all;
  all.start();
  assert(all.fill(" 01","a",40,25,{3,12}).result==Result::Emit);
  assert(all.working(" 01",40,{4,13}).result==Result::Duplicate);
  assert(all.fill(" 01","b",1,25,{4,13}).result==Result::Frozen);
  Probe cancel;
  cancel.start();
  Fact c{0,Kind::CancelRequest,cancel.command.plan,1,0,15,0,15};
  assert(cancel.request_cancel(c) && !cancel.request_cancel(c));
  assert(cancel.cancelled(" 01",1,{3,12}).result==Result::Frozen);
  Probe mismatch;
  mismatch.scope.account_id++;
  assert(!mismatch.begin(mismatch.scope,mismatch.command,0.25,mismatch.ledger));
}
