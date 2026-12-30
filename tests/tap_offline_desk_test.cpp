#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../applications/tap_terminal/offline_desk.hpp"
#include <cassert>
#include <cstdlib>
#include <unistd.h>

using namespace gtrader::execution_projection::counter;

int main() {
  using Trader=TapTraderModeV1;
  using Mode=Trader::Mode;
  using Reason=Trader::Reason;
  char tmp[]="/tmp/tap-desk-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path dir(tmp);
  const Id alice("Alice");
  const auto choice=std::make_shared<Trader>(17,alice);
  {
    TapOfflineDeskV1 invalid({},dir/"empty");
    assert(!invalid.ready() && !invalid.submit('C',Side::Buy,Offset::Open));
    assert(invalid.preview('N',Side::Buy,Offset::Net).reason==Reason::NotReady);
  }
  {
    TapOfflineDeskV1 desk(choice,dir/"native");
    assert(desk.ready());
    const auto buy=Side::Buy,sell=Side::Sell;
    assert(!desk.submit('X',buy,Offset::Unknown) && !desk.submit('N',Side{},Offset::Unknown));
    assert(desk.preview('N',buy,Offset::Unknown).native==Offset::Net);
    assert(desk.preview('C',buy,Offset::Unknown).native==Offset::Open);
    assert(desk.preview('T',sell,Offset::Unknown).native==Offset::Open);
    assert(desk.submit('N',buy,Offset::Unknown)=='N');
    assert(desk.submit('T',sell,Offset::Unknown)=='O');
    assert(choice->select(17,alice,Mode::OpenClose));
    assert(desk.preview('C',buy,Offset::CloseToday).reason==Reason::Unsupported);
    assert(!desk.submit('C',buy,Offset::CloseToday));
    assert(desk.preview('C',buy,Offset::Close).native==Offset::Close);
    for (int i=0;i<4;++i) assert(desk.submit('C',buy,Offset::Close)=='C');
    assert(desk.preview('C',buy,Offset::Close).reason==Reason::Insufficient);
    assert(!desk.submit('C',buy,Offset::Close));
    assert(desk.submit('T',buy,Offset::CloseToday)=='T');
    assert(!desk.submit('T',sell,Offset::CloseToday));
    assert(desk.submit('C',sell,Offset::Open)=='O');
    assert(desk.preview('N',buy,Offset::Close).reason==Reason::Busy);
  }
  {
    // Fresh synthetic inventory for a new session. No history is replayed as authority.
    TapOfflineDeskV1 desk(choice,dir/"converted");
    assert(desk.ready() && !desk.submit('N',Side::Buy,Offset::Open));
    assert(!desk.submit('N',Side::Buy,Offset::CloseToday));
    auto mapped=desk.preview('N',Side::Buy,Offset::Close);
    assert(mapped.converted() && mapped.native==Offset::Net);
    assert(desk.submit('N',Side::Buy,Offset::Close)=='N');
    assert(choice->select(17,alice,Mode::Net));
    assert(desk.preview('N',Side::Sell,Offset::Net).reason==Reason::Busy);
    assert(!desk.submit('N',Side::Sell,Offset::Net));
    assert(desk.preview('C',Side::Buy,Offset::Net).native==Offset::Close);
    assert(desk.submit('C',Side::Buy,Offset::Net)=='C');
    assert(desk.preview('T',Side::Buy,Offset::Net).native==Offset::CloseToday);
    assert(desk.submit('T',Side::Buy,Offset::Net)=='T');
    assert(choice->select(17,alice,Mode::FollowProduct));
    assert(!desk.submit('C',Side::Sell,Offset::Unknown));
    assert(!desk.submit('T',Side::Buy,Offset::Unknown));
  }
  {
    TapOfflineDeskV1 repeat(choice,dir/"converted");
    assert(!repeat.ready());
  }
  std::filesystem::remove_all(dir);
}
