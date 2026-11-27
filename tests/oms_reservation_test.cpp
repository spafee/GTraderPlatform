#include <gtrader/oms/reservation_ledger.hpp>
#include <gtrader/contracts/execution_v1.hpp>
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>
using namespace gtrader::oms;
int main() {
  static_assert(std::is_same_v<Side, gtrader::contracts::Side>);
  ReservationLedger ledger;
  assert(ledger.add({1,101,1,10,7,99,100,Side::Buy})==Status::Ok);
  assert(ledger.add({1,102,1,20,7,99,100,Side::Sell})==Status::Ok);
  assert(ledger.reserve_pair(1,1,101,1,102,1,500,501,60)==Status::Ok);
  assert(ledger.reserve_pair(1,1,101,1,102,1,500,501,60)==Status::Replay);
  assert(ledger.reserve_pair(1,1,101,1,102,1,502,503,60)==Status::IdempotencyConflict);
  assert(ledger.reserve_external(2,1,101,1,600,41)==Status::NoCapacity);
  assert(ledger.reserve_external(2,1,101,1,600,41)==Status::NoCapacity);
  assert(ledger.reserve_external(3,1,101,1,601,40)==Status::Ok);
  assert(ledger.cancel_available(4,1,101,1,1)==Status::NoCapacity);
  assert(ledger.reserve_external(5,1,101,2,602,1)==Status::StaleRevision);
  assert(ledger.snapshot(1,101)->available()==0);
  assert(ledger.release_pair(6,1,500,501)==Status::Ok);
  assert(ledger.release_pair(6,1,500,501)==Status::Replay);
  assert(ledger.reserve_external(2,1,101,1,600,41)==Status::NoCapacity);
  assert(ledger.release_pair(7,1,500,501)==Status::ReservationNotFound);
  assert(ledger.cancel_available(8,1,101,1,60)==Status::Ok);
  assert(ledger.reserve_external(9,1,101,1,603,1)==Status::NoCapacity);
  assert(ledger.release_external(10,1,601)==Status::Ok);
  assert(ledger.reserve_external(11,1,101,1,601,1)==Status::ReservationExists);
  assert(ledger.snapshot(1,101)->available()==40);

  // A rejected request keeps its first result when the business state changes.
  ReservationLedger rejected;
  assert(rejected.reserve_external(30,1,999,1,900,1)==Status::NotFound);
  assert(rejected.add({1,999,1,10,7,99,10,Side::Buy})==Status::Ok);
  assert(rejected.reserve_external(30,1,999,1,900,1)==Status::NotFound);
  assert(rejected.reserve_external(30,1,999,1,900,2)==Status::IdempotencyConflict);
  assert(rejected.snapshot(1,999)->available()==10);

  // Race external route and internal cross for the same 100-lot buy order.
  ReservationLedger concurrent;
  assert(concurrent.add({1,201,1,10,7,99,100,Side::Buy})==Status::Ok);
  assert(concurrent.add({1,202,1,20,7,99,100,Side::Sell})==Status::Ok);
  std::atomic<int> wins{0};
  std::thread external([&] {
    if(concurrent.reserve_external(20,1,201,1,700,100)==Status::Ok) ++wins;
  });
  std::thread crossing([&] {
    if(concurrent.reserve_pair(21,1,201,1,202,1,701,702,100)==Status::Ok) ++wins;
  });
  external.join(); crossing.join();
  assert(wins==1);
  auto buy=concurrent.snapshot(1,201).value();
  assert(buy.available()==0);
  assert(buy.external+buy.internal==100);
  assert(concurrent.snapshot(1,202)->internal<=100);
  assert(concurrent.reserve_pair(22,1,201,1,202,1,703,704,1)==Status::NoCapacity);
  assert(concurrent.snapshot(1,201)->available()==0);

  ReservationLedger pending_cancel;
  assert(pending_cancel.add({1,301,1,10,7,99,80,Side::Buy})==Status::Ok);
  assert(pending_cancel.add({1,302,1,20,7,99,60,Side::Sell})==Status::Ok);
  assert(pending_cancel.reserve_pair(40,1,301,1,302,1,801,802,60)==Status::Ok);
  assert(pending_cancel.request_cancel_pair(41,1,801,802)==Status::Ok);
  assert(pending_cancel.snapshot(1,301)->internal==60);
  assert(pending_cancel.reserve_external(42,1,301,1,803,21)==Status::NoCapacity);
  assert(pending_cancel.apply_pair_fill(43,1,801,802,901,902,10)==Status::Ok);
  assert(pending_cancel.snapshot(1,301)->internal==50);
  assert(pending_cancel.snapshot(1,301)->executed==10);
  assert(pending_cancel.confirm_cancel_pair(44,1,801,802)==Status::Ok);
  assert(pending_cancel.snapshot(1,301)->internal==0);
  assert(pending_cancel.snapshot(1,301)->cancelled==50);
  assert(pending_cancel.snapshot(1,301)->available()==20);
  assert(pending_cancel.apply_pair_fill(45,1,801,802,903,904,1)==
         Status::ReservationNotFound);

  ReservationLedger external_cancel;
  assert(external_cancel.add({1,401,1,10,7,99,80,Side::Buy})==Status::Ok);
  assert(external_cancel.reserve_external(50,1,401,1,901,60)==Status::Ok);
  assert(external_cancel.request_cancel_external(51,1,901)==Status::Ok);
  assert(external_cancel.snapshot(1,401)->external==60);
  assert(external_cancel.reserve_external(52,1,401,1,902,21)==Status::NoCapacity);
  assert(external_cancel.apply_external_fill(53,1,901,1001,10)==Status::Ok);
  assert(external_cancel.apply_external_fill(54,1,901,1001,10)==Status::Replay);
  assert(external_cancel.snapshot(1,401)->external==50);
  assert(external_cancel.snapshot(1,401)->executed==10);
  assert(external_cancel.confirm_cancel_external(55,1,901)==Status::Ok);
  assert(external_cancel.snapshot(1,401)->external==0);
  assert(external_cancel.snapshot(1,401)->cancelled==50);
  assert(external_cancel.apply_external_fill(56,1,901,1002,1)==Status::Ok);
  assert(external_cancel.snapshot(1,401)->cancelled==49);
  assert(external_cancel.snapshot(1,401)->executed==11);
  assert(external_cancel.apply_external_fill(57,1,901,1003,50)==
         Status::ReservationNotFound);
  assert(external_cancel.apply_external_fill(58,1,901,1002,2)==
         Status::IdempotencyConflict);

  for (std::uint64_t iteration=1;iteration<=32;++iteration) {
    ReservationLedger race;
    assert(race.add({1,500,1,10,7,99,80,Side::Buy})==Status::Ok);
    assert(race.reserve_external(1,1,500,1,600,60)==Status::Ok);
    assert(race.request_cancel_external(2,1,600)==Status::Ok);
    Status cancel_result{}, fill_result{};
    std::thread cancel([&] {
      cancel_result=race.confirm_cancel_external(3,1,600);
    });
    std::thread fill([&] {
      fill_result=race.apply_external_fill(4,1,600,700+iteration,10);
    });
    cancel.join(); fill.join();
    assert(cancel_result==Status::Ok && fill_result==Status::Ok);
    const auto view=race.snapshot(1,500);
    assert(view->external==0 && view->executed==10 &&
           view->cancelled==50 && view->available()==20);
  }
  std::cout<<"OMS reservation simulator tests passed\n";
}
