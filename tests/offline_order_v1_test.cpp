#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <cassert>
#include <string>

using namespace gtrader::execution_projection;
using namespace offline;

static void native_identity() {
  const auto ref=native_id_key<7>("000001");
  assert(ref.front()==(U{6}<<56) && ref.back()==1);
  auto next=ref;
  ++next.back();
  assert(next==native_id_key<7>("000002"));
  assert(ref!=native_id_key<7>("1"));
  assert(native_id_key<7>(std::string(50,'9'))!=native_id_key<7>(std::string(49,'9')+"8"));

  const std::string ids[]{"000001","000002","000003","000005","1","01","0","00",
    "00000A"," 00001","00001 ","999999999999999999","0999999999999999999",
    std::string(80,'9'),std::string(79,'9')+"8",std::string(80,char(0xff))};
  constexpr auto count=std::size(ids);
  assert(native_id_key<11>("0")!=native_id_key<11>({}));
  assert(native_id_key<11>("999999999999999999").back()==999999999999999999ULL);
  assert((native_id_key<11>("0999999999999999999").front()&255)=='0');
  gtrader::runtime::FixedIndexV1<11> index{256*count};
  for (U server=0;server<256;++server) {
    auto k=native_id_key<11>("000001",char(server));
    assert(k.front()==((U{6}<<56)|(server<<48)) && k.back()==1);
    for (std::size_t i=0;i<count;++i)
      assert(index.insert(native_id_key<11>(ids[i],char(server)),server*count+i));
  }
  for (U server=0;server<256;++server)
    for (std::size_t i=0;i<count;++i)
      assert(index.find(native_id_key<11>(ids[i],char(server)))==server*count+i);

  ExecutionLedgerV1 ledger{count+1,1};
  assert(ledger.reserve(count+1));
  for (std::size_t i=0;i<count;++i)
    assert(ledger.append(ids[i],{i+1,1,1,i+10,100}));
  for (std::size_t i=0;i<count;++i) {
    const auto* trade=ledger.find(ids[i]);
    assert(trade && trade->order==i+1);
    assert(!ledger.status(ids[i],0));
  }
  assert(ledger.status("001",0) && !ledger.find("001"));
  assert(!ledger.append("001",{1,1,1,10,100}));
  assert(!ledger.append({},{}));
  assert(!ledger.append(Text("1\0",2),{}));
  assert(!ledger.append(std::string(81,'9'),{}));
}

static void mixed_execution_ids() {
  // FIX status and fill IDs share a namespace, including bytes past the first word.
  const std::string prefix(79,'R');
  const std::string reports[]{"A1","R000001","R1","R0000001","R00000011","R00000012","1",prefix+"1"};
  const std::string fills[]{"000001","01",prefix+"2"};
  ExecutionLedgerV1 ledger{std::size(fills),std::size(reports)};
  ledger.warm_status_writer();
  assert(ledger.reserve(1));
  for (std::size_t i=0;i<std::size(reports);++i) {
    assert(ledger.status(reports[i],i));
    ledger.warm_status_writer();
    assert(ledger.status_room()==std::size(reports)-i-1);
    assert(ledger.status(reports[i],i) && !ledger.status(reports[i],i+1));
    assert(!ledger.find(reports[i]));
    if (i==1) {
      assert(!ledger.append(reports[i],{1,1,1,10,100}));
      assert(ledger.append(fills[0],{1,1,1,10,100}));
      ledger.warm_status_writer();
      assert(!ledger.status(fills[0],i));
    }
  }
  // Exhausting the status budget cannot consume the remaining fill reservations.
  assert(!ledger.status("R2",2) && ledger.remaining()==2 && ledger.reserve(2));
  assert(!ledger.append(reports[std::size(reports)-1],{2,1,1,11,100}));
  assert(ledger.append(fills[1],{2,1,1,11,100}));
  assert(ledger.append(fills[2],{3,1,1,12,100}));
  ledger.warm_status_writer();
  for (std::size_t i=0;i<std::size(reports);++i)
    assert(ledger.status(reports[i],i) && !ledger.status(reports[i],i+1));
  for (std::size_t i=0;i<std::size(fills);++i) {
    const auto* fill=ledger.find(fills[i]);
    assert(fill && fill->order==i+1 && !ledger.status(fills[i],i));
  }
}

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
  native_identity();
  mixed_execution_ids();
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
  Probe echo;
  echo.start();
  assert(echo.working("01",0,{3,12}).result==Result::Frozen);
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
