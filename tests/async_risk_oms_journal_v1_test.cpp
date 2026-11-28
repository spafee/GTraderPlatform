#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <unistd.h>

using namespace gtrader;
using namespace gtrader::trading_sim;

namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
}
void* operator new(std::size_t size) {
  if (count_allocation) ++allocation_count;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }

int main() {
  const Grc1IdentityV1 identity{7,11,13};
  RiskOmsCommandV1 command;
  command.risk_command_id=17;
  command.oms_command_id=19;
  command.intent={23,29,31,37,41,43,contracts::Side::Sell,-47,53,0};
  command.order_id=59;
  command.order_revision=61;
  command.reservation_id=67;
  const Grc1RecordV1 record{identity,71,command,RiskOmsStatusV1::Ready,73};
  auto frame=encode_grc1(record);
  assert(frame && frame->size()==188);
  const auto decoded=decode_grc1(*frame,identity,71);
  assert(decoded && decoded->command.risk_command_id==17 &&
         decoded->command.oms_command_id==19 &&
         decoded->command.intent.intent_id==23 &&
         decoded->command.intent.tenant_id==29 &&
         decoded->command.intent.account_id==31 &&
         decoded->command.intent.book_id==37 &&
         decoded->command.intent.venue_id==41 &&
         decoded->command.intent.instrument_id==43 &&
         decoded->command.intent.side==contracts::Side::Sell &&
         decoded->command.intent.limit_price_ticks==-47 &&
         decoded->command.intent.open_quantity_lots==53 &&
         decoded->command.intent.risk_admission_token==0 &&
         decoded->command.order_id==59 &&
         decoded->command.order_revision==61 &&
         decoded->command.reservation_id==67 &&
         decoded->prepared_status==RiskOmsStatusV1::Ready &&
         decoded->prospective_token==73);
  assert(!decode_grc1(*frame,{7,12,13},71));
  assert(!decode_grc1(*frame,identity,72));
  assert(!decode_grc1(std::span(frame->data(),frame->size()-1),identity,71));
  auto changed=*frame;
  changed[8]=0;
  changed[9]=2;
  assert(!decode_grc1(changed,identity,71));
  changed=*frame;
  changed[80]^=1;
  assert(!decode_grc1(changed,identity,71));
  changed=*frame;
  changed[187]^=1;
  assert(!decode_grc1(changed,identity,71));
  changed=*frame;
  changed[7]^=1;
  assert(!decode_grc1(changed,identity,71));
  assert(!encode_grc1({identity,72,command,RiskOmsStatusV1::Ready,0}));
  assert(!encode_grc1({identity,72,command,RiskOmsStatusV1::Applied,73}));
  const Grc1RecordV1 rejection{
      identity,72,command,RiskOmsStatusV1::Invalid,0};
  assert(encode_grc1(rejection));
  auto bad_side=rejection;
  bad_side.command.intent.side=static_cast<contracts::Side>(99);
  const auto bad_side_frame=encode_grc1(bad_side);
  assert(bad_side_frame);
  const auto bad_side_decoded=decode_grc1(*bad_side_frame,identity,72);
  assert(bad_side_decoded &&
         static_cast<std::uint8_t>(bad_side_decoded->command.intent.side)==99);

  char directory[]="/tmp/gtrader-grc1-worker-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"commands.grc1";
  const Grc1RecordV1 worker_record{
      identity,1,command,RiskOmsStatusV1::Ready,73};
  Grc1AckV1 first_ack{};
  {
    AsyncRiskOmsJournalWorkerV1 worker(path,identity,2,2,16);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    std::atomic<Grc1SubmitStatusV1> wrong_thread{};
    std::thread outsider([&] {
      wrong_thread.store(worker.try_submit(worker_record));
      assert(!worker.try_poll());
    });
    outsider.join();
    assert(wrong_thread.load()==Grc1SubmitStatusV1::WrongThread);
    count_allocation=true;
    const auto submitted=worker.try_submit(worker_record);
    count_allocation=false;
    assert(submitted==Grc1SubmitStatusV1::Accepted &&
           allocation_count==0);
    std::optional<Grc1AckV1> ack;
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!ack && std::chrono::steady_clock::now()<deadline) {
      count_allocation=true;
      ack=worker.try_poll();
      count_allocation=false;
      if (!ack) std::this_thread::yield();
    }
    assert(ack && ack->identity==identity && ack->sequence==1 &&
           ack->prepared_status==RiskOmsStatusV1::Ready &&
           ack->prospective_token==73 && ack->byte_cut==188 &&
           ack->device && ack->inode && ack->frame_crc &&
           ack->prefix_crc && allocation_count==0);
    assert(verify_grc1_durable_cut(path,*ack,command));
    first_ack=*ack;
    auto wrong_command=command;
    wrong_command.intent.open_quantity_lots++;
    assert(!verify_grc1_durable_cut(path,*ack,wrong_command));
    auto wrong_cut=*ack;
    wrong_cut.prefix_crc^=1;
    assert(!verify_grc1_durable_cut(path,wrong_cut,command));
    wrong_cut=*ack;
    wrong_cut.inode++;
    assert(!verify_grc1_durable_cut(path,wrong_cut,command));
    assert(std::filesystem::file_size(path)==188);
    worker.stop();
    assert(worker.start()==Grc1WorkerStartStatusV1::InvalidConfig);
  }
  {
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    assert(file);
    file.seekg(80);
    char original{};
    file.get(original);
    assert(file);
    file.seekp(80);
    const char changed_byte=static_cast<char>(original^1);
    file.put(changed_byte);
    file.flush();
    assert(file && !verify_grc1_durable_cut(path,first_ack,command));
    file.seekp(80);
    file.put(original);
    file.flush();
    assert(file && verify_grc1_durable_cut(path,first_ack,command));
  }
  {
    const auto moved=path.string()+".moved";
    std::filesystem::rename(path,moved);
    std::filesystem::create_symlink(moved,path);
    assert(!verify_grc1_durable_cut(path,first_ack,command));
    std::filesystem::remove(path);
    std::filesystem::rename(moved,path);
    assert(verify_grc1_durable_cut(path,first_ack,command));
  }
  {
    AsyncRiskOmsJournalWorkerV1 recovered(path,identity,2,2,16);
    assert(recovered.start()==Grc1WorkerStartStatusV1::Ready);
    const auto entries=recovered.recovered();
    assert(entries.size()==1 && entries[0].record.sequence==1 &&
           entries[0].record.command.risk_command_id==17 &&
           entries[0].byte_cut==188 && entries[0].frame_crc &&
           entries[0].prefix_crc);
    assert(recovered.bind_owner());
    auto second=worker_record;
    second.sequence=2;
    assert(recovered.try_submit(second)==Grc1SubmitStatusV1::Accepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<Grc1AckV1> ack;
    while (!(ack=recovered.try_poll()) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(ack && ack->sequence==2 && ack->byte_cut==376 &&
           ack->prefix_crc!=entries[0].prefix_crc);
    assert(verify_grc1_durable_cut(path,*ack,command));
    assert(verify_grc1_durable_cut(path,first_ack,command));
    recovered.stop();
  }
  {
    std::ofstream tail(path,std::ios::binary|std::ios::app);
    tail.write("GRC",3);
  }
  {
    AsyncRiskOmsJournalWorkerV1 repaired(path,identity,2,2,16);
    assert(repaired.start()==Grc1WorkerStartStatusV1::Ready);
    assert(repaired.recovered().size()==2 &&
           repaired.recovered()[1].record.sequence==2 &&
           std::filesystem::file_size(path)==376);
    repaired.stop();
  }
  std::filesystem::remove(path);
  const auto reserved_path=std::filesystem::path(directory)/"reserved.grc1";
  {
    std::atomic<bool> pause_reserved{true};
    Grc1WorkerHooksV1 reserve_hooks;
    reserve_hooks.pause_before_pop=&pause_reserved;
    AsyncRiskOmsJournalWorkerV1 worker(
        reserved_path,identity,2,2,16,reserve_hooks);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    assert(worker.try_reserve(worker_record)==Grc1ReserveStatusV1::Reserved);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    assert(std::filesystem::file_size(reserved_path)==0 &&
           worker.pending_acks()==0 && worker.pending_requests()==0);
    worker.publish_reserved();
    assert(worker.pending_requests()==1);
    pause_reserved.store(false,std::memory_order_release);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<Grc1AckV1> ack;
    while (!(ack=worker.try_poll()) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(ack && ack->sequence==1 && ack->byte_cut==188);
    worker.stop();
  }
  std::filesystem::remove(reserved_path);
  const auto queue_path=std::filesystem::path(directory)/"queue.grc1";
  struct IoObservation {
    std::thread::id owner;
    std::atomic<unsigned> calls{};
    std::atomic<bool> wrong_thread{};
  } observation{std::this_thread::get_id()};
  std::atomic<bool> pause_before_pop{true};
  Grc1WorkerHooksV1 hooks{
      &observation,
      [](void* context,Grc1IoPointV1) noexcept {
        auto& state=*static_cast<IoObservation*>(context);
        state.calls.fetch_add(1,std::memory_order_relaxed);
        if (std::this_thread::get_id()==state.owner)
          state.wrong_thread.store(true,std::memory_order_relaxed);
      },
      &pause_before_pop};
  {
    AsyncRiskOmsJournalWorkerV1 worker(queue_path,identity,2,2,16,hooks);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    auto second=worker_record;
    second.sequence=2;
    auto third=worker_record;
    third.sequence=3;
    assert(worker.try_submit(worker_record)==Grc1SubmitStatusV1::Accepted);
    assert(worker.try_submit(second)==Grc1SubmitStatusV1::Accepted);
    assert(worker.try_submit(third)==Grc1SubmitStatusV1::Backpressure);
    assert(!worker.try_poll());
    pause_before_pop.store(false,std::memory_order_release);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    unsigned count{};
    while (count<2 && std::chrono::steady_clock::now()<deadline) {
      if (const auto ack=worker.try_poll()) {
        ++count;
        assert(ack->sequence==count && ack->byte_cut==count*188);
      } else std::this_thread::yield();
    }
    assert(count==2 && !worker.faulted());
    assert(observation.calls.load()>0 && !observation.wrong_thread.load());
    worker.stop();
  }
  std::filesystem::remove(queue_path);
  const auto lost_ack_path=std::filesystem::path(directory)/"lost-ack.grc1";
  {
    AsyncRiskOmsJournalWorkerV1 worker(lost_ack_path,identity,2,2,16);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    assert(worker.try_submit(worker_record)==Grc1SubmitStatusV1::Accepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (worker.pending_acks()!=1 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(worker.pending_acks()==1);
    worker.stop(); // Intentionally do not consume the durable ACK.
  }
  {
    AsyncRiskOmsJournalWorkerV1 replay(lost_ack_path,identity,2,2,16);
    assert(replay.start()==Grc1WorkerStartStatusV1::Ready);
    assert(replay.recovered().size()==1 &&
           replay.recovered()[0].record.command.risk_command_id==17);
    replay.stop();
  }
  std::filesystem::remove(lost_ack_path);
  const auto ack_path=std::filesystem::path(directory)/"acks.grc1";
  {
    AsyncRiskOmsJournalWorkerV1 worker(ack_path,identity,4,2,16);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    for (std::uint64_t sequence=1;sequence<=3;++sequence) {
      auto next=worker_record;
      next.sequence=sequence;
      assert(worker.try_submit(next)==Grc1SubmitStatusV1::Accepted);
    }
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (worker.pending_acks()<2 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(worker.pending_acks()==2 &&
           std::filesystem::file_size(ack_path)==376);
    const auto first=worker.try_poll();
    assert(first && first->sequence==1);
    while (worker.pending_acks()<2 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    const auto second=worker.try_poll();
    const auto third=worker.try_poll();
    assert(second && third && second->sequence==2 && third->sequence==3 &&
           third->byte_cut==564 && !worker.try_poll());
    worker.stop();
  }
  {
    AsyncRiskOmsJournalWorkerV1 too_small(ack_path,identity,2,2,2);
    assert(too_small.start()==Grc1WorkerStartStatusV1::CapacityExceeded);
    assert(too_small.recovered().empty());
  }
  std::filesystem::remove(ack_path);
  const auto short_path=std::filesystem::path(directory)/"short.grc1";
  {
    Grc1WorkerHooksV1 short_hooks;
    short_hooks.fail_write_after_bytes=3;
    AsyncRiskOmsJournalWorkerV1 worker(short_path,identity,2,2,16,short_hooks);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    assert(worker.try_submit(worker_record)==Grc1SubmitStatusV1::Accepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!worker.faulted() && std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(worker.faulted() && !worker.try_poll());
    const auto error=worker.try_poll_error();
    assert(error && error->sequence==1 &&
           error->status==Grc1WorkerErrorStatusV1::IoError &&
           !worker.try_poll_error());
    worker.stop();
    assert(std::filesystem::file_size(short_path)==3);
  }
  {
    AsyncRiskOmsJournalWorkerV1 repaired(short_path,identity,2,2,16);
    assert(repaired.start()==Grc1WorkerStartStatusV1::Ready);
    assert(repaired.recovered().empty());
    assert(std::filesystem::file_size(short_path)==0);
    repaired.stop();
  }
  std::filesystem::remove(short_path);
  const auto sync_path=std::filesystem::path(directory)/"sync.grc1";
  {
    Grc1WorkerHooksV1 sync_hooks;
    sync_hooks.fail_data_sync=true;
    AsyncRiskOmsJournalWorkerV1 worker(sync_path,identity,2,2,16,sync_hooks);
    assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker.bind_owner());
    assert(worker.try_submit(worker_record)==Grc1SubmitStatusV1::Accepted);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while (!worker.faulted() && std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(worker.faulted() && !worker.try_poll());
    const auto error=worker.try_poll_error();
    assert(error && error->sequence==1 &&
           error->status==Grc1WorkerErrorStatusV1::IoError &&
           !worker.try_poll_error());
    worker.stop();
  }
  {
    AsyncRiskOmsJournalWorkerV1 replay(sync_path,identity,2,2,16);
    assert(replay.start()==Grc1WorkerStartStatusV1::Ready);
    assert(replay.recovered().size()==1 &&
           replay.recovered()[0].record.sequence==1);
    replay.stop();
  }
  {
    AsyncRiskOmsJournalWorkerV1 wrong_partition(
        sync_path,{8,11,13},2,2,16);
    assert(wrong_partition.start()==Grc1WorkerStartStatusV1::Corrupt);
  }
  {
    AsyncRiskOmsJournalWorkerV1 wrong_epoch(
        sync_path,{7,12,13},2,2,16);
    assert(wrong_epoch.start()==Grc1WorkerStartStatusV1::Corrupt);
  }
  {
    AsyncRiskOmsJournalWorkerV1 wrong_fingerprint(
        sync_path,{7,11,14},2,2,16);
    assert(wrong_fingerprint.start()==Grc1WorkerStartStatusV1::Corrupt);
  }
  const auto gap_path=std::filesystem::path(directory)/"gap.grc1";
  {
    auto gap=worker_record;
    gap.sequence=2;
    const auto bytes=encode_grc1(gap);
    assert(bytes);
    std::ofstream output(gap_path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes->data()),
                 static_cast<std::streamsize>(bytes->size()));
  }
  {
    AsyncRiskOmsJournalWorkerV1 gap(gap_path,identity,2,2,16);
    assert(gap.start()==Grc1WorkerStartStatusV1::Corrupt);
  }
  std::filesystem::remove(gap_path);
  const auto corrupt_path=std::filesystem::path(directory)/"corrupt.grc1";
  std::filesystem::copy_file(sync_path,corrupt_path);
  {
    std::fstream file(corrupt_path,std::ios::in|std::ios::out|
                                  std::ios::binary);
    file.seekp(80);
    file.put('\x01');
  }
  {
    AsyncRiskOmsJournalWorkerV1 corrupt(corrupt_path,identity,2,2,16);
    assert(corrupt.start()==Grc1WorkerStartStatusV1::Corrupt);
  }
  std::filesystem::remove(corrupt_path);
  const auto swapped_path=std::filesystem::path(directory)/"swapped.grc1";
  const auto moved_path=std::filesystem::path(directory)/"moved.grc1";
  std::filesystem::copy_file(sync_path,swapped_path);
  struct Replacement {
    std::string path,moved;
    unsigned checks{};
  } replacement{swapped_path.string(),moved_path.string()};
  Grc1WorkerHooksV1 swap_hooks{
      &replacement,
      [](void* context,Grc1IoPointV1 point) noexcept {
        auto& state=*static_cast<Replacement*>(context);
        if (point!=Grc1IoPointV1::IdentityCheck || ++state.checks!=2)
          return;
        assert(::rename(state.path.c_str(),state.moved.c_str())==0);
        const int fd=::open(state.path.c_str(),
                            O_CREAT|O_EXCL|O_WRONLY,0600);
        assert(fd>=0);
        assert(::close(fd)==0);
      }};
  {
    AsyncRiskOmsJournalWorkerV1 swapped(
        swapped_path,identity,2,2,16,swap_hooks);
    assert(swapped.start()==Grc1WorkerStartStatusV1::IoError);
  }
  std::filesystem::remove(swapped_path);
  std::filesystem::remove(moved_path);
  const auto mutated_path=std::filesystem::path(directory)/"mutated.grc1";
  std::filesystem::copy_file(sync_path,mutated_path);
  struct Mutation {
    std::string path;
    unsigned checks{};
  } mutation{mutated_path.string()};
  Grc1WorkerHooksV1 mutation_hooks{
      &mutation,
      [](void* context,Grc1IoPointV1 point) noexcept {
        auto& state=*static_cast<Mutation*>(context);
        if (point!=Grc1IoPointV1::IdentityCheck || ++state.checks!=3)
          return;
        const int fd=::open(state.path.c_str(),O_RDWR);
        assert(fd>=0);
        const unsigned char byte=0xff;
        assert(::pwrite(fd,&byte,1,80)==1);
        assert(::close(fd)==0);
      }};
  {
    AsyncRiskOmsJournalWorkerV1 mutated(
        mutated_path,identity,2,2,16,mutation_hooks);
    assert(mutated.start()==Grc1WorkerStartStatusV1::IoError);
  }
  std::filesystem::remove(mutated_path);
  std::filesystem::remove(sync_path);
  const auto nested_path=std::filesystem::path(directory)/"nested"/"inner"/
                         "commands.grc1";
  {
    AsyncRiskOmsJournalWorkerV1 nested(nested_path,identity,2,2,16);
    assert(nested.start()==Grc1WorkerStartStatusV1::Ready);
    assert(std::filesystem::is_regular_file(nested_path));
    nested.stop();
  }
  std::filesystem::remove_all(std::filesystem::path(directory)/"nested");
  const auto direct_path=std::filesystem::path("/tmp")/
      (std::filesystem::path(directory).filename().string()+"-direct.grc1");
  {
    AsyncRiskOmsJournalWorkerV1 direct(direct_path,identity,2,2,16);
    assert(direct.start()==Grc1WorkerStartStatusV1::Ready);
    direct.stop();
  }
  std::filesystem::remove(direct_path);
  const auto old_cwd=std::filesystem::current_path();
  std::filesystem::current_path(directory);
  {
    AsyncRiskOmsJournalWorkerV1 relative("./relative.grc1",identity,2,2,16);
    assert(relative.start()==Grc1WorkerStartStatusV1::Ready);
    relative.stop();
  }
  std::filesystem::current_path(old_cwd);
  std::filesystem::remove(std::filesystem::path(directory)/"relative.grc1");
  std::filesystem::remove(directory);
}
