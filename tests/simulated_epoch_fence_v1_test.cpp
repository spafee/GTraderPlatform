#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace gtrader::runtime;

namespace {
std::filesystem::path new_path() {
  char directory[]="/tmp/gtrader-fence-XXXXXX";
  assert(::mkdtemp(directory));
  return std::filesystem::path(directory)/"authority.log";
}

void basic_recovery() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{17,23,31};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.healthy());
  const auto a=first.grant(41);
  assert(a && a->term==1 && a->owner_id==41 && a->scope==scope);
  assert(first.submit(*a,7,"fill:19")==SimulatedFenceSubmitV1::Applied);
  assert(first.submit(*a,7,"fill:19")==SimulatedFenceSubmitV1::Replay);
  assert(first.submit(*a,7,"fill:20")==SimulatedFenceSubmitV1::Conflict);
  const auto b=first.grant(43);
  assert(b && b->term==2 && b->owner_id==43);
  assert(first.submit(*a,8,"fill:21")==SimulatedFenceSubmitV1::Fenced);
  assert(first.submit(*b,7,"fill:19")==SimulatedFenceSubmitV1::Replay);
  assert(first.submit(*b,8,"fill:21")==SimulatedFenceSubmitV1::Applied);
  const auto current=first.snapshot();
  assert(current && current->term==2 && current->owner_id==43 &&
         current->effect_count==2);

  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy());
  const auto after=recovered.snapshot();
  assert(after && after->term==2 && after->owner_id==43 &&
         after->effect_count==2);
  assert(recovered.submit(*a,7,"fill:19")==
         SimulatedFenceSubmitV1::Fenced);
  assert(recovered.submit(*b,8,"fill:21")==
         SimulatedFenceSubmitV1::Replay);
}

void living_old_owner_is_fenced() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{1,2,3};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto old=first.grant(11);
  assert(old);
  int ready[2]{},resume[2]{};
  assert(::pipe(ready)==0 && ::pipe(resume)==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    ::close(ready[0]); ::close(resume[1]);
    if (first.healthy() || first.grant(99) || first.snapshot()) ::_exit(5);
    SimulatedEpochFenceV1 second(path,scope,
                                 SimulatedFenceOpenV1::RecoverExisting);
    const char signal='R';
    if (!second.healthy() ||
        second.submit(*old,9,"before")!=SimulatedFenceSubmitV1::Applied ||
        ::write(ready[1],&signal,1)!=1)
      ::_exit(2);
    char received{};
    if (::read(resume[0],&received,1)!=1) ::_exit(3);
    const auto result=second.submit(*old,10,"late");
    ::_exit(result==SimulatedFenceSubmitV1::Fenced ? 0 : 4);
  }
  ::close(ready[1]); ::close(resume[0]);
  char signal{};
  assert(::read(ready[0],&signal,1)==1);
  const auto next=first.grant(12);
  assert(next && next->term==2);
  assert(::write(resume[1],"G",1)==1);
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
  assert(first.snapshot()->effect_count==1);
  ::close(ready[0]); ::close(resume[1]);
}

void competing_effect_and_reassignment_follow_log_order() {
  for (int attempt=0;attempt<8;++attempt) {
    const auto path=new_path();
    const SimulatedFenceScopeV1 scope{2,3,4};
    SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
    const auto old=first.grant(101);
    assert(old);
    int start[2]{};
    assert(::pipe(start)==0);
    const auto child=::fork();
    assert(child>=0);
    if (child==0) {
      ::close(start[1]);
      SimulatedEpochFenceV1 second(path,scope,
                                   SimulatedFenceOpenV1::RecoverExisting);
      char signal{};
      if (!second.healthy() || ::read(start[0],&signal,1)!=1)
        ::_exit(2);
      const auto result=second.submit(*old,55,"racing");
      ::_exit(result==SimulatedFenceSubmitV1::Applied ? 0 :
              result==SimulatedFenceSubmitV1::Fenced ? 1 : 2);
    }
    ::close(start[0]);
    assert(::write(start[1],"G",1)==1);
    const auto newer=first.grant(102);
    assert(newer && newer->term==2);
    int status{};
    assert(::waitpid(child,&status,0)==child);
    assert(WIFEXITED(status) && WEXITSTATUS(status)<=1);
    const auto snapshot=first.snapshot();
    assert(snapshot && snapshot->term==2 && snapshot->owner_id==102);
    assert(snapshot->effect_count==static_cast<std::size_t>(
        WEXITSTATUS(status)==0 ? 1 : 0));
    ::close(start[1]);
  }
}

void uncertain_effect_replays() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{4,5,6};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto owner=first.grant(13);
  assert(owner);
  int calls{};
  SimulatedEpochFenceV1 failed(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [&](int) { ++calls; errno=EIO; return -1; });
  assert(failed.healthy());
  assert(failed.submit(*owner,20,"survives")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(calls==1 && !failed.healthy());
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy());
  assert(recovered.snapshot()->effect_count==1);
  assert(recovered.submit(*owner,20,"survives")==
         SimulatedFenceSubmitV1::Replay);
}

void uncertain_reassignment_reloads() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{14,15,16};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto old=first.grant(41);
  assert(old);
  SimulatedEpochFenceV1 failed(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [](int) { errno=EIO; return -1; });
  assert(failed.healthy());
  assert(!failed.grant(42));
  assert(!failed.healthy());
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  const auto current=recovered.snapshot();
  assert(current && current->term==2 && current->owner_id==42);
  assert(recovered.submit(*old,51,"stale")==
         SimulatedFenceSubmitV1::Fenced);
  const auto next=recovered.grant(43);
  assert(next && next->term==3);
}

void partial_write_recovery() {
  for (int kind=0;kind<2;++kind) {
    const auto path=new_path();
    const SimulatedFenceScopeV1 scope{23,24,25};
    SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
    const auto old=first.grant(81);
    assert(old);
    int writes{};
    SimulatedEpochFenceV1 failed(path,scope,
        SimulatedFenceOpenV1::RecoverExisting,{},
        [&](int fd,const void* data,std::size_t size,off_t offset) -> ssize_t {
          if (++writes==1) return ::pwrite(fd,data,std::min(size,5UL),offset);
          errno=ENOSPC;
          return -1;
        });
    assert(failed.healthy());
    if (kind==0) assert(!failed.grant(82));
    else assert(failed.submit(*old,90,"partial")==
                SimulatedFenceSubmitV1::Unavailable);
    assert(writes==2 && !failed.healthy());
    SimulatedEpochFenceV1 recovered(path,scope,
                                    SimulatedFenceOpenV1::RecoverExisting);
    const auto state=recovered.snapshot();
    assert(state && state->term==1 && state->owner_id==81 &&
           state->effect_count==0);
    if (kind==0) assert(recovered.grant(82)->term==2);
    else assert(recovered.submit(*old,90,"partial")==
                SimulatedFenceSubmitV1::Applied);
  }
}

void process_exit_after_sync_recovers() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{26,27,28};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.grant(91));
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    SimulatedEpochFenceV1 second(path,scope,
                                 SimulatedFenceOpenV1::RecoverExisting);
    const auto owner=second.grant(92);
    if (!owner || owner->term!=2 ||
        second.submit(*owner,100,"committed")!=
            SimulatedFenceSubmitV1::Applied) ::_exit(2);
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  const auto state=recovered.snapshot();
  assert(state && state->term==2 && state->owner_id==92 &&
         state->effect_count==1);
}

void failed_sync_closes_concurrent_calls_on_same_object() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{29,30,31};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto owner=first.grant(111);
  assert(owner);
  std::atomic<bool> entered{false},second_started{false},release{false};
  std::atomic<int> sync_calls{};
  SimulatedEpochFenceV1 writer(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [&](int fd) {
        if (++sync_calls==1) {
          entered=true;
          while (!release) std::this_thread::yield();
          errno=EIO;
          return -1;
        }
        return ::fsync(fd);
      });
  SimulatedFenceSubmitV1 submitted{};
  std::optional<SimulatedFenceTokenV1> second_token;
  std::thread first_call([&] {
    submitted=writer.submit(*owner,120,"uncertain");
  });
  while (!entered) std::this_thread::yield();
  std::thread second_call([&] {
    second_started=true;
    second_token=writer.grant(112);
  });
  while (!second_started) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  release=true;
  first_call.join(); second_call.join();
  assert(submitted==SimulatedFenceSubmitV1::Unavailable);
  assert(!second_token && !writer.healthy() && sync_calls==1);
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  const auto state=recovered.snapshot();
  assert(state && state->term==1 && state->effect_count==1);
}

void torn_tail_and_complete_corruption() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{7,8,9};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.grant(21));
  const auto size=std::filesystem::file_size(path);
  int fd=::open(path.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
  assert(fd>=0);
  assert(::write(fd,"GFE1",4)==4);
  assert(::fsync(fd)==0);
  ::close(fd);
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy() && std::filesystem::file_size(path)==size);
  fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  char corrupt='X';
  assert(::pwrite(fd,&corrupt,1,12)==1);
  assert(::fsync(fd)==0);
  ::close(fd);
  SimulatedEpochFenceV1 corrupt_log(path,scope,
                                    SimulatedFenceOpenV1::RecoverExisting);
  assert(!corrupt_log.healthy());
  assert(!corrupt_log.grant(22));
}

void corrupt_length_cannot_rewind_term() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{20,21,22};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto old=first.grant(71);
  const auto newer=first.grant(72);
  assert(old && newer && newer->term==2);
  const auto size=std::filesystem::file_size(path);
  int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  std::uint8_t header[8]{};
  assert(::pread(fd,header,sizeof(header),0)==sizeof(header));
  const auto genesis_length=(static_cast<std::uint32_t>(header[4])<<24) |
      (static_cast<std::uint32_t>(header[5])<<16) |
      (static_cast<std::uint32_t>(header[6])<<8) | header[7];
  const auto latest_grant=static_cast<off_t>(genesis_length+40);
  char longer{};
  assert(::pread(fd,&longer,1,latest_grant+7)==1);
  ++longer;
  assert(::pwrite(fd,&longer,1,latest_grant+7)==1);
  assert(::fsync(fd)==0);
  ::close(fd);
  SimulatedEpochFenceV1 corrupt(path,scope,
                                SimulatedFenceOpenV1::RecoverExisting);
  assert(!corrupt.healthy());
  assert(std::filesystem::file_size(path)==size);
  assert(!corrupt.grant(73));
}

void replacement_during_sync_fails_closed() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{10,11,12};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto owner=first.grant(31);
  assert(owner);
  int calls{};
  SimulatedEpochFenceV1 writer(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [&](int fd) {
        ++calls;
        const auto moved=path.string()+".moved";
        assert(::rename(path.c_str(),moved.c_str())==0);
        return ::fsync(fd);
      });
  assert(writer.healthy());
  assert(writer.submit(*owner,40,"orphaned")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(calls==1 && !writer.healthy());
  assert(!first.grant(32));
  assert(!first.healthy());
}

void copied_replacement_is_rejected() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{17,18,19};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.grant(61));
  const auto moved=path.string()+".original";
  assert(::rename(path.c_str(),moved.c_str())==0);
  std::filesystem::copy_file(moved,path);
  SimulatedEpochFenceV1 replacement(path,scope,
                                    SimulatedFenceOpenV1::RecoverExisting);
  assert(!replacement.healthy());
  assert(!first.grant(62));
}
} // namespace

int main() {
  basic_recovery();
  living_old_owner_is_fenced();
  competing_effect_and_reassignment_follow_log_order();
  uncertain_effect_replays();
  uncertain_reassignment_reloads();
  partial_write_recovery();
  process_exit_after_sync_recovers();
  failed_sync_closes_concurrent_calls_on_same_object();
  torn_tail_and_complete_corruption();
  corrupt_length_cannot_rewind_term();
  replacement_during_sync_fails_closed();
  copied_replacement_is_rejected();
}
