#include <gtrader/legacy_archive/oms_archive_v1.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>
#include <gtrader/execution_flow/confirmed_pair.hpp>

#include <cassert>
#include <atomic>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace gtrader::oms;

int main() {
  const auto missing_recovery_path=std::filesystem::temp_directory_path()/
      ("gtrader-oms-missing-recovery-"+std::to_string(::getpid())+".wal");
  std::filesystem::remove(missing_recovery_path);
  {
    DurableReservationLedger missing(
        missing_recovery_path,DurableReservationOpenMode::RecoverExisting);
    assert(!missing.healthy() &&
           missing.recovery_status()==OmsRecoveryStatus::Missing);
    assert(!std::filesystem::exists(missing_recovery_path));
  }
  const auto crossing_path=std::filesystem::temp_directory_path()/
      ("gtrader-oms-crossing-"+std::to_string(::getpid())+".wal");
  std::filesystem::remove(crossing_path);
  // 9eca44f4, tenant 1, reservation 6002, route 1, plan 9001.
  constexpr unsigned char route1[]={
    0x4f,0x4d,0x4a,0x31,0x00,0x00,0x00,0x64,0x00,0x05,0x01,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,
    0x00,0x00,0x02,0xbd,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x0a,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x07,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x63,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x14,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x97,0xef,0x5d,0x05,
    0x43,0x4f,0x4d,0x54,0x4f,0x4d,0x4a,0x31,0x00,0x00,0x00,0x64,
    0x00,0x09,0x13,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x46,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,
    0x00,0x00,0x02,0xbd,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x72,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x14,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x23,0x29,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x48,0x39,0xab,0x4a,0x43,0x4f,0x4d,0x54,
  };
  // 2429cd91, tenant 1, reservation 6002, route 2, plan 9001.
  constexpr unsigned char route2[]={
    0x4f,0x4d,0x4a,0x31,0x00,0x00,0x00,0x64,0x00,0x05,0x01,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,
    0x00,0x00,0x02,0xbd,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x0a,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x07,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x63,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x14,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x97,0xef,0x5d,0x05,
    0x43,0x4f,0x4d,0x54,0x4f,0x4d,0x4a,0x31,0x00,0x00,0x00,0x64,
    0x00,0x09,0x13,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x46,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,
    0x00,0x00,0x02,0xbd,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x72,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x14,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x02,
    0x00,0x00,0x00,0x00,0x00,0x00,0x23,0x29,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x7d,0xd4,0x1d,0x19,0x43,0x4f,0x4d,0x54,
  };
  static_assert(sizeof route1==sizeof route2);
  for (auto kind:OmsArchiveV1::kinds) {
    const auto bytes=kind==OmsArchiveV1::kinds[0] ? route1 : route2;
    std::ofstream out(crossing_path,std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes),sizeof route1);
    out.close();
    assert(out);
    for (auto mode:{DurableReservationOpenMode::RecoverExisting,
                    DurableReservationOpenMode::CreateIfMissing,
                    DurableReservationOpenMode::InspectArchive}) {
      DurableReservationLedger oms(crossing_path,mode);
      assert(oms.healthy() && oms.read_only());
      const auto choice=OmsArchiveV1::external_route_choice(oms,1,6002);
      assert(choice && choice->kind==kind && choice->plan_id==9001);
      const auto choices=OmsArchiveV1::crossing_external_choices(oms);
      assert((choices && choices->size()==1 &&
             (*choices)[0]==ScopedExternalRouteChoiceV1{1,6002,*choice}));
      assert(oms.crossing_route_progress_matches(1,6002,701,1,10,7,99,Side::Buy,20));
      for (auto request:OmsArchiveV1::kinds)
        assert(OmsArchiveV1::reserve_crossing_external(oms,71,1,701,1,6002,20,request,9002)==Status::Invalid);
      assert(oms.release_external(72,1,6002)==Status::Invalid);
      assert(oms.request_cancel_external(73,1,6002)==Status::Invalid);
      assert(oms.confirm_cancel_external(74,1,6002)==Status::Invalid);
      assert(oms.apply_external_fill(75,1,6002,901,4)==Status::Invalid);
      assert(oms.reserve_external(76,1,701,1,6003,20)==Status::Invalid);
      assert(!oms.snapshot_hold(1,6003));
      assert(OmsArchiveV1::external_route_choice(oms,1,6002)==choice && oms.snapshot(1,701)->external==20);
    }
    std::ifstream in(crossing_path,std::ios::binary);
    const std::vector<unsigned char> actual(std::istreambuf_iterator<char>{in},{});
    assert(actual==std::vector<unsigned char>(bytes,bytes+sizeof route1));
    in.close();
    for (auto length:{110u,111u,199u,201u}) {
      std::vector<unsigned char> damaged(bytes,bytes+sizeof route1);
      damaged.resize(length,0x4f);
      std::ofstream torn(crossing_path,std::ios::binary);
      torn.write(reinterpret_cast<const char*>(damaged.data()),damaged.size());
      torn.close();
      assert(torn);
      for (auto mode:{DurableReservationOpenMode::RecoverExisting,
                      DurableReservationOpenMode::CreateIfMissing,
                      DurableReservationOpenMode::InspectArchive}) {
        DurableReservationLedger rejected(crossing_path,mode);
        assert(!rejected.healthy() && !rejected.snapshot(1,701));
        assert(!OmsArchiveV1::external_route_choice(rejected,1,6002));
        assert(!OmsArchiveV1::crossing_external_choices(rejected));
        std::ifstream check(crossing_path,std::ios::binary);
        const std::vector<unsigned char> after(std::istreambuf_iterator<char>{check},{});
        assert(after==damaged);
      }
    }
    std::filesystem::remove(crossing_path);
  }
  const auto race_path=std::filesystem::temp_directory_path()/
      ("gtrader-oms-crossing-race-"+std::to_string(::getpid())+".wal");
  std::filesystem::remove(race_path);
  {
    DurableReservationLedger oms(race_path);
    assert(oms.add({1,801,1,10,7,99,20,Side::Buy})==Status::Ok);
    const auto before=oms.journal_position();
    assert(before);
    assert(OmsArchiveV1::reserve_crossing_external(oms,82,1,801,1,7001,20,
        OmsArchiveV1::kinds[1],9102)==Status::Invalid);
    assert(oms.snapshot(1,801)->external==0);
    std::atomic<bool> go{false};
    Status first_result=Status::IoError,competing=Status::IoError;
    std::thread first([&] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      first_result=OmsArchiveV1::reserve_crossing_external(oms,80,1,801,1,7001,20,
          OmsArchiveV1::kinds[0],9101);
    });
    std::thread second([&] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      competing=OmsArchiveV1::reserve_crossing_external(oms,81,1,801,1,7001,20,
          OmsArchiveV1::kinds[1],9102);
    });
    go.store(true,std::memory_order_release);
    first.join(); second.join();
    assert(first_result==Status::Invalid && competing==Status::Invalid);
    assert(oms.journal_position()==before);
    const auto choices=OmsArchiveV1::crossing_external_choices(oms);
    assert(choices && choices->empty());
    assert(!OmsArchiveV1::external_route_choice(oms,1,7001) && oms.snapshot(1,801)->external==0);
  }
  std::filesystem::remove(race_path);
  const auto path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-durable-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(path);
    assert(oms.healthy());
    DurableReservationLedger competing(path);
    assert(!competing.healthy());
    assert(competing.recovery_status()==OmsRecoveryStatus::WriterBusy);
    assert(oms.add({1,101,1,10,7,99,100,Side::Buy})==Status::Ok);
    assert(oms.add({1,102,1,20,7,99,100,Side::Sell})==Status::Ok);
    assert(oms.reserve_pair(1,1,101,1,102,1,500,501,60)==Status::Ok);
    assert(oms.reserve_external(2,1,101,1,600,41)==Status::NoCapacity);
    assert(oms.apply_pair_fill(3,1,500,501,700,701,20)==Status::Ok);
    assert(oms.snapshot(1,101)->internal==40);
    assert(oms.snapshot(1,101)->executed==20);
  }
  {
    DurableReservationLedger oms(path);
    assert(oms.healthy());
    assert(oms.snapshot(1,101)->internal==40);
    assert(oms.snapshot(1,101)->executed==20);
    assert(oms.reserve_pair(1,1,101,1,102,1,500,501,60)==Status::Replay);
    assert(oms.reserve_external(2,1,101,1,600,41)==Status::NoCapacity);
    assert(oms.reserve_external(2,1,101,1,600,40)==Status::IdempotencyConflict);
    assert(oms.apply_pair_fill(4,1,500,501,700,701,20)==Status::Replay);
    assert(oms.snapshot(1,101)->executed==20);
  }
  std::filesystem::remove(path);

  const auto rejected_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-rejected-replay-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(rejected_path);
    assert(oms.healthy());
    assert(oms.reserve_external(31,1,401,1,901,1)==Status::NotFound);
    assert(oms.add({1,401,1,10,7,99,10,Side::Buy})==Status::Ok);
  }
  {
    DurableReservationLedger recovered(rejected_path);
    assert(recovered.healthy());
    assert(recovered.reserve_external(31,1,401,1,901,1)==Status::NotFound);
    assert(recovered.reserve_external(31,1,401,1,901,2)==
           Status::IdempotencyConflict);
    assert(recovered.snapshot(1,401)->available()==10);
  }
  std::filesystem::remove(rejected_path);

  const auto replaced_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-replaced-" + std::to_string(::getpid()) + ".wal");
  const auto detached_path = replaced_path.string() + ".detached";
  {
    DurableReservationLedger oms(replaced_path);
    assert(oms.healthy());
    std::filesystem::rename(replaced_path,detached_path);
    std::ofstream replacement(replaced_path);
    replacement.close();
    assert(oms.add({1,103,1,10,7,99,10,Side::Buy})==Status::IoError);
    assert(!oms.healthy());
  }
  std::filesystem::remove(replaced_path);
  std::filesystem::remove(detached_path);

  const auto external_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-external-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(external_path);
    assert(oms.add({1,601,1,10,7,99,80,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(61,1,601,1,611,60)==Status::Ok);
    assert(oms.request_cancel_external(62,1,611)==Status::Ok);
    assert(oms.apply_external_fill(63,1,611,621,10)==Status::Ok);
    assert(oms.request_cancel_external(64,1,611)==Status::Replay);
  }
  {
    DurableReservationLedger recovered(external_path);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,601)->external==50);
    assert(recovered.snapshot(1,601)->executed==10);
    assert(recovered.apply_external_fill(65,1,611,621,10)==Status::Replay);
    assert(recovered.confirm_cancel_external(66,1,611)==Status::Ok);
    assert(recovered.snapshot(1,601)->cancelled==50);
    assert(recovered.confirm_cancel_external(66,1,611)==Status::Replay);
    const auto final=recovered.snapshot(1,601);
    assert(final->external==0 && final->cancelled==50 &&
           final->executed==10 && final->available()==20);
    assert(recovered.apply_external_fill(67,1,611,622,1)==Status::Ok);
    const auto after_late=recovered.snapshot(1,601);
    assert(after_late->external==0 && after_late->cancelled==49 &&
           after_late->executed==11 && after_late->available()==20);
  }
  std::filesystem::remove(external_path);

  const auto checked_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-checked-cancel-" + std::to_string(::getpid()) + ".wal");
  const gtrader::contracts::ExternalCancelConfirmedV1 stale_cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,72,
      10,701,1,711,99,Side::Buy,5};
  {
    DurableReservationLedger oms(checked_path);
    assert(oms.add({1,701,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(71,1,701,1,711,5)==Status::Ok);
    assert(oms.request_cancel_external(72,1,711)==Status::Ok);
    assert(oms.snapshot_hold(1,711)->lots==5);
    assert(oms.apply_external_fill_v2(73,1,7,5001,711,9001,1)==Status::Ok);
    assert(oms.confirm_cancel_external_v2(74,stale_cancel)==
           Status::StaleRevision);
    assert(oms.confirm_cancel_external_v2(74,stale_cancel)==
           Status::StaleRevision);
    assert(oms.snapshot(1,701)->external==4);
    assert(oms.snapshot(1,701)->cancelled==0);
    auto confirmed=stale_cancel;
    confirmed.cancelled_lots=4;
    confirmed.cancel_ack_id=8002;
    confirmed.envelope.event_id=902;
    confirmed.envelope.producer_sequence=2;
    assert(oms.confirm_cancel_external_v2(75,confirmed)==Status::Ok);
    assert(oms.confirm_cancel_external_v2(75,confirmed)==Status::Replay);
    assert(oms.command_matches_external_cancel(75,confirmed));
    assert(oms.command_id_used(1,75));
    auto conflicting=confirmed;
    conflicting.cancelled_lots=3;
    assert(oms.confirm_cancel_external_v2(75,conflicting)==
           Status::IdempotencyConflict);
    assert(oms.snapshot(1,701)->cancelled==4);
    assert(oms.add({1,702,1,10,7,99,2,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(77,1,702,1,712,2)==Status::Ok);
    assert(oms.request_cancel_external(78,1,712)==Status::Ok);
    auto reused_ack=confirmed;
    reused_ack.envelope.event_id=903;
    reused_ack.envelope.producer_sequence=3;
    reused_ack.cancel_request_id=78;
    reused_ack.order_id=702;
    reused_ack.reservation_id=712;
    reused_ack.cancelled_lots=2;
    assert(oms.confirm_cancel_external_v2(79,reused_ack)==
           Status::IdempotencyConflict);
    assert(oms.snapshot(1,702)->external==2 &&
           oms.snapshot(1,702)->cancelled==0);
  }
  {
    DurableReservationLedger recovered(checked_path);
    assert(recovered.healthy());
    assert(recovered.confirm_cancel_external_v2(74,stale_cancel)==
           Status::StaleRevision);
    auto confirmed=stale_cancel;
    confirmed.cancelled_lots=4;
    confirmed.cancel_ack_id=8002;
    confirmed.envelope.event_id=902;
    confirmed.envelope.producer_sequence=2;
    assert(recovered.confirm_cancel_external_v2(75,confirmed)==Status::Replay);
    assert(recovered.command_matches_external_cancel(75,confirmed));
    assert(recovered.command_id_used(1,75));
    assert(recovered.snapshot(1,701)->cancelled==4);
    assert(recovered.confirm_cancel_external_v2(80,confirmed)==Status::Replay);
    auto reused_ack=confirmed;
    reused_ack.envelope.event_id=903;
    reused_ack.envelope.producer_sequence=3;
    reused_ack.cancel_request_id=78;
    reused_ack.order_id=702;
    reused_ack.reservation_id=712;
    reused_ack.cancelled_lots=2;
    assert(recovered.confirm_cancel_external_v2(79,reused_ack)==
           Status::IdempotencyConflict);
    reused_ack.cancel_ack_id=8003;
    reused_ack.envelope.event_id=902;
    assert(recovered.confirm_cancel_external_v2(81,reused_ack)==
           Status::IdempotencyConflict);
    assert(recovered.snapshot(1,702)->external==2);
    assert(recovered.apply_external_fill_v2(76,1,7,5001,711,9002,1)==
           Status::Ok);
    assert(recovered.snapshot(1,701)->cancelled==3);
  }
  std::filesystem::remove(checked_path);

  const auto scoped_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-scoped-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(scoped_path);
    assert(oms.add({1,603,1,10,7,99,4,Side::Buy})==Status::Ok);
    assert(oms.add({1,604,1,20,7,99,4,Side::Sell})==Status::Ok);
    assert(oms.reserve_external(201,1,603,1,613,4)==Status::Ok);
    assert(oms.reserve_external(202,1,604,1,614,4)==Status::Ok);
    assert(oms.apply_external_fill_v2(208,1,8,4001,613,700,4)==
           Status::IdempotencyConflict);
    assert(oms.apply_external_fill_v2(203,1,7,4001,613,700,4)==Status::Ok);
    assert(oms.crossing_route_progress_matches(1,613,603,1,10,7,99,
        Side::Buy,4));
    assert(oms.apply_external_fill_v2(204,1,7,4002,614,700,4)==Status::Ok);
    assert(oms.reverse_external_fill_v2(205,1,7,4001,700,800,4)==Status::Ok);
    assert(oms.crossing_route_progress_matches(1,613,603,1,10,7,99,
        Side::Buy,4));
    assert(oms.reverse_external_fill_v2(206,1,7,4002,700,800,4)==Status::Ok);
    assert(oms.snapshot(1,603)->executed==0);
    assert(oms.snapshot(1,604)->executed==0);
  }
  {
    DurableReservationLedger recovered(scoped_path);
    assert(recovered.healthy());
    assert(recovered.reverse_external_fill_v2(207,1,7,4002,700,800,4)==
           Status::Replay);
    assert(recovered.snapshot(1,603)->executed==0);
    assert(recovered.snapshot(1,604)->executed==0);
  }
  std::filesystem::remove(scoped_path);

  const auto concurrent_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-concurrent-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(concurrent_path);
    assert(oms.add({1,201,1,10,7,99,100,Side::Buy})==Status::Ok);
    Status first{}, second{};
    std::thread a([&] { first=oms.reserve_external(20,1,201,1,801,60); });
    std::thread b([&] { second=oms.reserve_external(21,1,201,1,802,60); });
    a.join(); b.join();
    assert((first==Status::Ok && second==Status::NoCapacity) ||
           (first==Status::NoCapacity && second==Status::Ok));
  }
  {
    DurableReservationLedger recovered(concurrent_path);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,201)->external==60);
  }
  std::filesystem::remove(concurrent_path);

  const auto crash_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-crash-" + std::to_string(::getpid()) + ".wal");
  const auto child = ::fork();
  assert(child >= 0);
  if (child == 0) {
    DurableReservationLedger oms(crash_path);
    if (oms.add({1,301,1,10,7,99,50,Side::Buy})!=Status::Ok ||
        oms.reserve_external(30,1,301,1,901,20)!=Status::Ok) ::_exit(1);
    ::raise(SIGKILL);
    ::_exit(2);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child);
  assert(WIFSIGNALED(child_status) && WTERMSIG(child_status)==SIGKILL);
  {
    DurableReservationLedger recovered(crash_path);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,301)->external==20);
    assert(recovered.reserve_external(30,1,301,1,901,20)==Status::Replay);
  }
  std::filesystem::remove(crash_path);

  const auto torn_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-torn-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(torn_path);
    assert(oms.add({1,401,1,10,7,99,50,Side::Buy})==Status::Ok);
  }
  const auto committed_size = std::filesystem::file_size(torn_path);
  {
    std::ofstream tail(torn_path,std::ios::binary|std::ios::app);
    tail.write("OMJ",3);
  }
  {
    DurableReservationLedger archive(torn_path,DurableReservationOpenMode::InspectArchive);
    assert(!archive.healthy() && std::filesystem::file_size(torn_path)==committed_size+3);
    DurableReservationLedger recovered(torn_path);
    assert(recovered.healthy());
    assert(recovered.recovery_status()==OmsRecoveryStatus::RecoveredTornTail);
    assert(recovered.snapshot(1,401)->available()==50);
    assert(std::filesystem::file_size(torn_path)==committed_size);
  }
  std::filesystem::remove(torn_path);

  const auto limited_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-limited-" + std::to_string(::getpid()) + ".wal");
  const auto limited_child = ::fork();
  assert(limited_child >= 0);
  if (limited_child == 0) {
    ::signal(SIGXFSZ,SIG_IGN);
    const rlimit limit{32,32};
    if (::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(1);
    DurableReservationLedger oms(limited_path);
    if (oms.add({1,501,1,10,7,99,50,Side::Buy})!=Status::IoError ||
        oms.healthy() || oms.snapshot(1,501).has_value()) ::_exit(2);
    ::_exit(0);
  }
  int limit_status{};
  assert(::waitpid(limited_child,&limit_status,0)==limited_child);
  assert(WIFEXITED(limit_status) && WEXITSTATUS(limit_status)==0);
  {
    DurableReservationLedger recovered(limited_path);
    assert(recovered.healthy());
    assert(!recovered.snapshot(1,501));
  }
  std::filesystem::remove(limited_path);

  const auto flow_oms_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-flow-" + std::to_string(::getpid()) + ".wal");
  const auto flow_ingress_path = std::filesystem::temp_directory_path() /
      ("gtrader-ingress-flow-" + std::to_string(::getpid()) + ".wal");
  const gtrader::execution::IngressStreamV1 stream{1,90,7,42};
  const gtrader::crossing::ProposalV1 proposal{
      {90,1,99,45,1,5,6,1},1,10,20,7,99,101,102,30,100,11,5};
  const gtrader::execution_flow::AdmittedPairV1 admitted{
      proposal,601,1,602,1,701,702};
  const gtrader::execution::TradeReportV1 buy_report{
      {1,1,7,90,10,800,700,1},801,601,1,10,4001,7,99,Side::Buy,30,100};
  const gtrader::execution::TradeReportV1 sell_report{
      {2,1,7,90,11,800,700,1},802,602,1,20,4001,7,99,Side::Sell,30,100};
  {
    DurableReservationLedger oms(flow_oms_path);
    gtrader::execution::ExecutionIngressJournal ingress(flow_ingress_path,stream);
    assert(oms.add({1,601,1,10,7,99,30,Side::Buy})==Status::Ok);
    assert(oms.add({1,602,1,20,7,99,30,Side::Sell})==Status::Ok);
    assert(oms.reserve_pair(60,1,601,1,602,1,701,702,30)==Status::Ok);
    assert(oms.reserve_external(61,1,601,1,703,1)==Status::NoCapacity);
    assert(ingress.append(buy_report).ack==gtrader::execution::AckLevel::BusinessApplied);
    assert(ingress.append(sell_report).ack==gtrader::execution::AckLevel::BusinessApplied);
    assert(gtrader::execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        gtrader::runtime::identity_of(buy_report.envelope),
        gtrader::runtime::identity_of(sell_report.envelope),62)==
        gtrader::execution_flow::FlowStatus::Applied);
  }
  {
    DurableReservationLedger oms(flow_oms_path);
    gtrader::execution::ExecutionIngressJournal ingress(flow_ingress_path,stream);
    assert(oms.healthy() && ingress.healthy());
    assert(ingress.ledger().size()==2);
    assert(oms.snapshot(1,601)->executed==30);
    assert(oms.snapshot(1,601)->internal==0);
    assert(oms.reserve_external(61,1,601,1,703,1)==Status::NoCapacity);
    assert(gtrader::execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        gtrader::runtime::identity_of(buy_report.envelope),
        gtrader::runtime::identity_of(sell_report.envelope),62)==
        gtrader::execution_flow::FlowStatus::Replay);
    assert(oms.snapshot(1,601)->executed==30);
  }
  std::filesystem::remove(flow_oms_path);
  std::filesystem::remove(flow_ingress_path);

  const auto version_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-version-" + std::to_string(::getpid()) + ".wal");
  {
    DurableReservationLedger oms(version_path);
    assert(oms.add({1,701,1,10,7,99,50,Side::Buy})==Status::Ok);
  }
  std::ifstream input(version_path,std::ios::binary);
  std::vector<std::uint8_t> first((std::istreambuf_iterator<char>(input)),
                                  std::istreambuf_iterator<char>());
  assert(first.size()==100 && first[9]==5);
  first[9]=1;
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<92;++i) {
    crc^=first[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  crc=~crc;
  for (int i=0;i<4;++i) first[92+i]=static_cast<std::uint8_t>(crc>>(24-i*8));
  {
    std::ofstream output(version_path,std::ios::binary|std::ios::trunc);
    output.write(reinterpret_cast<const char*>(first.data()),100);
  }
  {
    DurableReservationLedger oms(version_path);
    assert(oms.healthy());
    assert(oms.reserve_external(70,1,701,1,801,20)==Status::Ok);
  }
  {
    DurableReservationLedger oms(version_path);
    assert(oms.healthy());
    assert(oms.snapshot(1,701)->external==20);
  }
  std::ifstream mixed(version_path,std::ios::binary);
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(mixed)),
                                  std::istreambuf_iterator<char>());
  assert(bytes.size()==200 && bytes[9]==1 && bytes[109]==5);
  std::filesystem::remove(version_path);

  const auto legacy4_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-legacy4-" + std::to_string(::getpid()) + ".wal");
  auto legacy4=first;
  legacy4[9]=4;
  crc=0xffffffffU;
  for (std::size_t i=0;i<92;++i) {
    crc^=legacy4[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  crc=~crc;
  for (int i=0;i<4;++i)
    legacy4[92+i]=static_cast<std::uint8_t>(crc>>(24-i*8));
  {
    std::ofstream output(legacy4_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(legacy4.data()),100);
  }
  {
    DurableReservationLedger recovered(legacy4_path);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,701)->order.id==701);
  }
  std::filesystem::remove(legacy4_path);

  const auto unknown_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-unknown-" + std::to_string(::getpid()) + ".wal");
  bytes.resize(100);
  bytes[9]=10;
  {
    std::ofstream output(unknown_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()),100);
  }
  {
    DurableReservationLedger rejected(unknown_path);
    assert(!rejected.healthy());
    assert(rejected.recovery_status()==OmsRecoveryStatus::UnsupportedVersion);
  }
  std::filesystem::remove(unknown_path);

  const auto corrupt_path = std::filesystem::temp_directory_path() /
      ("gtrader-oms-corrupt-" + std::to_string(::getpid()) + ".wal");
  bytes[9]=1;
  bytes[96]^=1;
  {
    std::ofstream output(corrupt_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()),100);
  }
  {
    DurableReservationLedger rejected(corrupt_path);
    assert(!rejected.healthy());
    assert(rejected.recovery_status()==OmsRecoveryStatus::CorruptJournal);
  }
  std::filesystem::remove(corrupt_path);

  const auto reverse_path=std::filesystem::temp_directory_path() /
      ("gtrader-oms-reverse-"+std::to_string(::getpid())+".wal");
  {
    DurableReservationLedger oms(reverse_path);
    assert(oms.add({1,901,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,10)==Status::Ok);
    assert(oms.apply_external_fill(92,1,801,500,4)==Status::Ok);
    assert(oms.reverse_external_fill(93,1,500,900,4)==Status::Ok);
    assert(oms.snapshot(1,901)->executed==0);
    assert(oms.snapshot(1,901)->external==10);
    assert(oms.reverse_external_fill(93,1,500,900,4)==Status::Replay);
    assert(oms.reverse_external_fill(94,1,500,900,4)==Status::Replay);
    assert(oms.reverse_external_fill(96,1,500,901,4)==
           Status::IdempotencyConflict);
    assert(oms.reverse_external_fill(97,1,501,900,4)==
           Status::IdempotencyConflict);
  }
  {
    DurableReservationLedger oms(reverse_path);
    assert(oms.healthy());
    assert(oms.snapshot(1,901)->executed==0);
    assert(oms.snapshot(1,901)->external==10);
    assert(oms.reverse_external_fill(93,1,500,900,4)==Status::Replay);
    assert(oms.reverse_external_fill(95,1,500,900,4)==Status::Replay);
  }
  std::filesystem::remove(reverse_path);
  const auto replace_path=std::filesystem::temp_directory_path() /
      ("gtrader-oms-replace-"+std::to_string(::getpid())+".wal");
  const gtrader::contracts::ReplacementTradeV2 smaller{
      10,99,Side::Buy,904,1,3,101};
  {
    DurableReservationLedger oms(replace_path);
    assert(oms.add({1,904,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(201,1,904,1,804,10)==Status::Ok);
    assert(oms.apply_external_fill_v2(202,1,7,4001,804,504,4)==Status::Ok);
    assert(oms.replace_external_fill_v2(203,1,7,4001,504,904,4,100,
                                        smaller)==Status::Ok);
    const auto view=oms.snapshot(1,904);
    assert(view && view->executed==3 && view->external==7 &&
           view->available()==0);
    assert(oms.replace_external_fill_v2(203,1,7,4001,504,904,4,100,
                                        smaller)==Status::Replay);
    assert(oms.external_replacement_recorded(203,1,7,4001,504,904,4,100,
                                             smaller));
    auto changed=smaller;
    changed.price_ticks=102;
    assert(oms.replace_external_fill_v2(206,1,7,4001,504,904,4,100,
                                        changed)==Status::IdempotencyConflict);
    assert(oms.add({1,905,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(207,1,905,1,805,10)==Status::Ok);
    assert(oms.apply_external_fill_v2(208,1,7,4001,805,505,4)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 larger{
        10,99,Side::Buy,905,1,5,101};
    assert(oms.replace_external_fill_v2(209,1,7,4001,505,905,4,100,
                                        larger)==Status::Ok);
    const auto increased=oms.snapshot(1,905);
    assert(increased && increased->executed==5 && increased->external==5 &&
           increased->available()==0);
    assert(oms.add({1,906,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(210,1,906,1,806,10)==Status::Ok);
    assert(oms.apply_external_fill_v2(211,1,7,4001,806,506,4)==Status::Ok);
    assert(oms.request_cancel_external(212,1,806)==Status::Ok);
    assert(oms.confirm_cancel_external(213,1,806)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 after_cancel{
        10,99,Side::Buy,906,1,3,101};
    assert(oms.replace_external_fill_v2(214,1,7,4001,506,906,4,100,
                                        after_cancel)==Status::Ok);
    const auto cancelled=oms.snapshot(1,906);
    assert(cancelled && cancelled->executed==3 && cancelled->cancelled==7 &&
           cancelled->external==0 && cancelled->available()==0);
    assert(oms.add({1,907,1,10,7,99,4,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(215,1,907,1,807,4)==Status::Ok);
    assert(oms.apply_external_fill_v2(216,1,7,4001,807,507,4)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 over_capacity{
        10,99,Side::Buy,907,1,5,101};
    assert(oms.replace_external_fill_v2(217,1,7,4001,507,907,4,100,
                                        over_capacity)==Status::NoCapacity);
    assert(oms.replace_external_fill_v2(217,1,7,4001,507,907,4,100,
                                        over_capacity)==Status::NoCapacity);
    auto changed_rejected=over_capacity;
    changed_rejected.quantity_lots=4;
    assert(oms.replace_external_fill_v2(228,1,7,4001,507,907,4,100,
                                        changed_rejected)==
           Status::IdempotencyConflict);
    assert(oms.snapshot(1,907)->executed==4);
    assert(oms.add({1,908,1,10,7,99,4,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(218,1,908,1,808,4)==Status::Ok);
    assert(oms.apply_external_fill_v2(219,1,7,4001,808,508,4)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 price_only{
        10,99,Side::Buy,908,1,4,101};
    assert(oms.replace_external_fill_v2(220,1,7,4001,508,908,4,100,
                                        price_only)==Status::Ok);
    assert(oms.snapshot(1,908)->executed==4);
    assert(oms.external_replacement_recorded(220,1,7,4001,508,908,4,100,
                                             price_only));
    assert(oms.add({1,909,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(221,1,909,1,809,10)==Status::Ok);
    assert(oms.apply_external_fill_v2(222,1,7,4001,809,509,4)==Status::Ok);
    assert(oms.request_cancel_external(223,1,809)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 pending_cancel{
        10,99,Side::Buy,909,1,3,101};
    assert(oms.replace_external_fill_v2(224,1,7,4001,509,909,4,100,
                                        pending_cancel)==Status::Ok);
    const auto pending=oms.snapshot(1,909);
    assert(pending && pending->executed==3 && pending->external==7 &&
           pending->cancelled==0 && pending->available()==0);
    assert(oms.add({1,910,1,10,7,99,4,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(225,1,910,1,810,4)==Status::Ok);
    assert(oms.apply_external_fill_v2(226,1,7,4001,810,510,4)==Status::Ok);
    auto wrong_account=price_only;
    wrong_account.order_id=910;
    wrong_account.account_id=20;
    assert(oms.replace_external_fill_v2(227,1,7,4001,510,910,4,100,
                                        wrong_account)==
           Status::IdempotencyConflict);
    assert(oms.snapshot(1,910)->executed==4);
    assert(oms.add({1,911,1,10,7,99,4,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(231,1,911,1,811,4)==Status::Ok);
    assert(oms.apply_external_fill_v2(232,1,7,4001,811,511,4)==Status::Ok);
    const gtrader::contracts::ReplacementTradeV2 after_invalid_command{
        10,99,Side::Buy,911,1,3,101};
    assert(oms.replace_external_fill_v2(0,1,7,4001,511,911,4,100,
                                        after_invalid_command)==Status::Invalid);
    assert(oms.replace_external_fill_v2(233,1,7,4001,511,911,4,100,
                                        after_invalid_command)==Status::Ok);
    assert(oms.snapshot(1,911)->executed==3);
  }
  {
    DurableReservationLedger recovered(replace_path);
    assert(recovered.healthy());
    const auto view=recovered.snapshot(1,904);
    assert(view && view->executed==3 && view->external==7);
    assert(recovered.replace_external_fill_v2(205,1,7,4001,504,904,4,100,
                                              smaller)==Status::Replay);
    auto changed_success=smaller;
    changed_success.quantity_lots=2;
    assert(recovered.replace_external_fill_v2(234,1,7,4001,504,904,4,100,
                                              changed_success)==
           Status::IdempotencyConflict);
    assert(recovered.snapshot(1,904)->executed==3);
    assert(recovered.snapshot(1,905)->executed==5);
    assert(recovered.snapshot(1,906)->cancelled==7);
    assert(recovered.snapshot(1,907)->executed==4);
    const gtrader::contracts::ReplacementTradeV2 changed_rejected{
        10,99,Side::Buy,907,1,4,101};
    const auto rejected_again=gtrader::contracts::ReplacementTradeV2{
        10,99,Side::Buy,907,1,5,101};
    assert(recovered.replace_external_fill_v2(230,1,7,4001,507,907,4,100,
                                              rejected_again)==
           Status::NoCapacity);
    assert(recovered.replace_external_fill_v2(229,1,7,4001,507,907,4,100,
                                              changed_rejected)==
           Status::IdempotencyConflict);
    assert(recovered.snapshot(1,908)->executed==4);
    assert(recovered.snapshot(1,909)->external==7);
    assert(recovered.snapshot(1,910)->executed==4);
    assert(recovered.snapshot(1,911)->executed==3);
  }
  const auto torn_replace_path=replace_path.string()+".torn";
  std::filesystem::copy_file(replace_path,torn_replace_path);
  const auto replace_bytes=std::filesystem::file_size(torn_replace_path);
  std::filesystem::resize_file(torn_replace_path,replace_bytes-4);
  {
    DurableReservationLedger recovered(torn_replace_path);
    assert(recovered.healthy());
    assert(recovered.recovery_status()==OmsRecoveryStatus::RecoveredTornTail);
    assert(std::filesystem::file_size(torn_replace_path)==replace_bytes-140);
    assert(recovered.snapshot(1,904)->executed==3);
  }
  std::filesystem::remove(torn_replace_path);
  const auto corrupt_replace_path=replace_path.string()+".corrupt";
  std::filesystem::copy_file(replace_path,corrupt_replace_path);
  {
    std::fstream corrupt(corrupt_replace_path,std::ios::in|std::ios::out|
                                            std::ios::binary);
    corrupt.seekp(-1,std::ios::end);
    corrupt.put('x');
  }
  {
    DurableReservationLedger recovered(corrupt_replace_path);
    assert(!recovered.healthy());
    assert(recovered.recovery_status()==OmsRecoveryStatus::CorruptJournal);
  }
  std::filesystem::remove(corrupt_replace_path);
  std::filesystem::remove(replace_path);
  const auto cancelled_reverse_path=std::filesystem::temp_directory_path() /
      ("gtrader-oms-cancel-reverse-"+std::to_string(::getpid())+".wal");
  {
    DurableReservationLedger oms(cancelled_reverse_path);
    assert(oms.add({1,902,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(101,1,902,1,802,10)==Status::Ok);
    assert(oms.apply_external_fill(102,1,802,501,4)==Status::Ok);
    assert(oms.request_cancel_external(103,1,802)==Status::Ok);
    assert(oms.confirm_cancel_external(104,1,802)==Status::Ok);
    assert(oms.reverse_external_fill(105,1,501,901,4)==Status::Ok);
    const auto view=oms.snapshot(1,902);
    assert(view && view->executed==0 && view->cancelled==10 &&
           view->external==0 && view->available()==0);
  }
  {
    DurableReservationLedger oms(cancelled_reverse_path);
    const auto view=oms.snapshot(1,902);
    assert(view && view->executed==0 && view->cancelled==10 &&
           view->external==0 && view->available()==0);
    assert(oms.reverse_external_fill(106,1,501,901,4)==Status::Replay);
  }
  std::filesystem::remove(cancelled_reverse_path);

  const auto exhausted_cancel_path=std::filesystem::temp_directory_path() /
      ("gtrader-oms-exhausted-cancel-"+std::to_string(::getpid())+".wal");
  {
    DurableReservationLedger oms(exhausted_cancel_path);
    assert(oms.add({1,903,1,10,7,99,5,Side::Buy})==Status::Ok);
    assert(oms.reserve_external(111,1,903,1,803,5)==Status::Ok);
    assert(oms.request_cancel_external(112,1,803)==Status::Ok);
    assert(oms.confirm_cancel_external(113,1,803)==Status::Ok);
    assert(oms.apply_external_fill_v2(114,1,7,4003,803,502,5)==Status::Ok);
    assert(oms.reverse_external_fill_v2(115,1,7,4003,502,902,5)==Status::Ok);
    const auto view=oms.snapshot(1,903);
    assert(view && view->external==0 && view->cancelled==5 &&
           view->executed==0 && view->available()==0);
  }
  {
    DurableReservationLedger recovered(exhausted_cancel_path);
    assert(recovered.healthy());
    const auto view=recovered.snapshot(1,903);
    assert(view && view->external==0 && view->cancelled==5 &&
           view->executed==0 && view->available()==0);
  }
  std::filesystem::remove(exhausted_cancel_path);
}
