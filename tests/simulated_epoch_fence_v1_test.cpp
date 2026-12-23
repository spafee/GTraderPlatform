#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/runtime/simulated_receiver_authority_v1.hpp>
#include <gtrader/runtime/simulated_durable_receiver_authority_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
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

std::filesystem::path new_prefix_path() {
  return std::filesystem::canonical(new_path().parent_path())/"candidate.grp";
}

std::uint32_t test_crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t value=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    value^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return ~value;
}

void overwrite_u32(std::uint8_t* bytes,std::uint32_t value) {
  for (int i=3;i>=0;--i) bytes[3-i]=
      static_cast<std::uint8_t>(value>>(i*8));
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

void receiver_confirms_complete_effect_before_replying() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{4,5,7};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto owner=first.grant(13);
  assert(owner);
  int calls{};
  const auto failed_sync=[&](int) { ++calls; errno=EIO; return -1; };
  {
    SimulatedEpochFenceV1 writer(path,scope,SimulatedFenceOpenV1::RecoverExisting,
                                failed_sync);
    assert(writer.submit(*owner,20,"uncertain")==SimulatedFenceSubmitV1::Unavailable);
    assert(!writer.healthy() && calls==1);
  }
  constexpr auto receiver_mode=SimulatedFenceOpenV1::RecoverExistingDurably;
  {
    SimulatedEpochFenceV1 reader(path,scope,receiver_mode,failed_sync);
    assert(reader.healthy() && !reader.snapshot() && !reader.healthy() && calls==2);
  }
  {
    SimulatedEpochFenceV1 reader(path,scope,receiver_mode,failed_sync);
    assert(reader.healthy() && reader.submit(*owner,20,"uncertain")==
           SimulatedFenceSubmitV1::Unavailable && !reader.healthy() && calls==3);
  }
  {
    SimulatedEpochFenceV1 admin(path,scope,receiver_mode,failed_sync);
    const auto promoted=admin.compare_and_grant(0,14);
    assert(std::get<SimulatedFenceGrantFailureV1>(promoted)==
           SimulatedFenceGrantFailureV1::Unavailable && !admin.healthy() && calls==4);
  }
  {
    SimulatedEpochFenceV1 reader(path,scope,receiver_mode,
        [&](int fd) { ++calls; return ::fsync(fd); });
    const auto snapshot=reader.snapshot();
    assert(snapshot && snapshot->term==1 && snapshot->owner_id==13 &&
           snapshot->effect_count==1 && calls==6);
    assert(reader.submit(*owner,20,"uncertain")==SimulatedFenceSubmitV1::Replay && calls==8);
    const auto promoted=reader.compare_and_grant(0,14);
    assert(std::get<SimulatedFenceGrantFailureV1>(promoted)==
           SimulatedFenceGrantFailureV1::TermMismatch && calls==10);
  }
}

void receiver_confirms_complete_genesis_directory() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{4,5,8};
  {
    SimulatedEpochFenceV1 initial(path,scope,SimulatedFenceOpenV1::CreateNew,
        [](int) { errno=EIO; return -1; });
    assert(!initial.healthy());
  }
  const auto complete_genesis_size=std::filesystem::file_size(path);
  assert(complete_genesis_size>0);
  constexpr auto receiver_mode=SimulatedFenceOpenV1::RecoverExistingDurably;
  int file_syncs{},directory_syncs{};
  auto sync_recovery=[&](int fd,bool fail_directory) {
    struct stat descriptor{};
    assert(::fstat(fd,&descriptor)==0);
    if (S_ISDIR(descriptor.st_mode)) {
      ++directory_syncs;
      assert(file_syncs==directory_syncs);
      if (fail_directory) { errno=EIO; return -1; }
    } else {
      assert(S_ISREG(descriptor.st_mode));
      ++file_syncs;
    }
    return ::fsync(fd);
  };
  {
    SimulatedEpochFenceV1 reader(path,scope,receiver_mode,
        [&](int fd) { return sync_recovery(fd,true); });
    assert(reader.healthy() && !reader.snapshot() && !reader.healthy());
    assert(file_syncs==1 && directory_syncs==1);
  }
  {
    SimulatedEpochFenceV1 admin(path,scope,receiver_mode,
        [&](int fd) { return sync_recovery(fd,true); });
    const auto grant=admin.compare_and_grant(0,13);
    assert(std::get<SimulatedFenceGrantFailureV1>(grant)==
           SimulatedFenceGrantFailureV1::Unavailable);
    assert(file_syncs==2 && directory_syncs==2 &&
           std::filesystem::file_size(path)==complete_genesis_size);
  }
  {
    SimulatedEpochFenceV1 reader(path,scope,receiver_mode,
        [&](int fd) { return sync_recovery(fd,false); });
    const auto state=reader.snapshot();
    assert(state && state->term==0 && state->owner_id==0 && state->effect_count==0 &&
           file_syncs==3 && directory_syncs==3);
  }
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
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNewStrict);
  assert(first.grant(21));
  const auto size=std::filesystem::file_size(path);
  int fd=::open(path.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
  assert(fd>=0);
  assert(::write(fd,"GFE1",4)==4);
  assert(::fsync(fd)==0);
  ::close(fd);
  // An ambiguous term change cannot be discarded by the issuer, even
  // through a handle that was healthy before the partial write.
  SimulatedEpochFenceV1 strict(path,scope,SimulatedFenceOpenV1::RecoverExistingStrict);
  assert(!strict.healthy() && !strict.grant(22));
  assert(!first.grant(22) && !first.healthy());
  assert(std::filesystem::file_size(path)==size+4);
  // The legacy mode still repairs this same torn tail.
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

SimulatedFenceSourceBindingV1 source_binding(
    const std::filesystem::path& wal,SimulatedFenceScopeV1 scope) {
  const int fd=::open(wal.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
  assert(fd>=0);
  struct stat info{};
  assert(::fstat(fd,&info)==0);
  ::close(fd);
  return {scope,scope.tenant_id,scope.producer_id,scope.partition_key,7,
          std::filesystem::canonical(wal),static_cast<std::uint64_t>(info.st_dev),
          static_cast<std::uint64_t>(info.st_ino),1};
}

void source_binding_and_serialized_effect() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{71,72,73};
  const auto binding=source_binding(path.parent_path()/"ingress.wal",scope);
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.bind_source(binding));
  assert(std::get<SimulatedFenceGrantFailureV1>(
      first.compare_and_grant_writer(0,91))==
      SimulatedFenceGrantFailureV1::Unavailable);
  assert(first.bind_source(binding));
  auto wrong=binding; ++wrong.source_epoch;
  assert(!first.bind_source(wrong));
  const auto token=first.grant(74);
  assert(token);
  int calls{};
  assert(first.submit_durable(binding,*token,1,"report",[&] { ++calls; return false; })==
         SimulatedFenceSubmitV1::Unavailable);
  assert(first.snapshot()->effect_count==0);
  assert(first.submit_durable(binding,*token,1,"report",[&]() -> bool {
    ++calls; throw 1;
  })==SimulatedFenceSubmitV1::Unavailable);
  assert(first.snapshot()->effect_count==0);
  assert(first.submit_durable(binding,*token,1,"report",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Applied);
  assert(first.submit_durable(binding,*token,1,"report",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Replay);
  assert(first.submit_durable(binding,*token,1,"changed",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Conflict);
  assert(calls==3);
  assert(first.snapshot()->effect_count==1);
  assert(first.bind_source(binding));
  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy() && recovered.bind_source(binding));
  assert(recovered.submit_durable(binding,*token,1,"report",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Replay);
  assert(calls==3);
}

void legacy_grant_and_replaced_source_fail_closed() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{81,82,83};
  const auto binding=source_binding(path.parent_path()/"ingress.wal",scope);
  SimulatedEpochFenceV1 legacy(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(legacy.grant(84));
  assert(!legacy.bind_source(binding));
  SimulatedEpochFenceV1 fresh(new_path(),scope,SimulatedFenceOpenV1::CreateNew);
  assert(fresh.bind_source(binding));
  const auto token=fresh.grant(85);
  assert(token);
  assert(::rename(binding.wal_path.c_str(),
                  (binding.wal_path.string()+".moved").c_str())==0);
  int calls{};
  assert(fresh.submit_durable(binding,*token,2,"report",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Unavailable);
  assert(calls==0 && fresh.snapshot()->effect_count==0);
}

void source_aliases_and_callback_window_fail_closed() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{91,92,93};
  const auto binding=source_binding(path.parent_path()/"ingress.wal",scope);
  SimulatedEpochFenceV1 fence(path,scope,SimulatedFenceOpenV1::CreateNew);
  auto alias=binding;
  alias.wal_path=path.parent_path()/"alias.wal";
  assert(::symlink(binding.wal_path.c_str(),alias.wal_path.c_str())==0);
  assert(!fence.bind_source(alias));
  assert(::unlink(alias.wal_path.c_str())==0);
  assert(::link(binding.wal_path.c_str(),alias.wal_path.c_str())==0);
  assert(!fence.bind_source(alias));
  assert(!fence.bind_source(binding));
  assert(::unlink(alias.wal_path.c_str())==0);
  assert(fence.bind_source(binding));
  const auto token=fence.grant(94);
  assert(token);
  int calls{};
  assert(fence.submit_durable(binding,*token,1,"report",[&] { ++calls; return true; },
      [&] {
        assert(::rename(binding.wal_path.c_str(),
                        (binding.wal_path.string()+".moved").c_str())==0);
      })==SimulatedFenceSubmitV1::Unavailable);
  assert(calls==1 && fence.snapshot()->effect_count==0);
}

void parent_directory_symlink_is_not_a_source_path() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{111,112,113};
  const auto real=path.parent_path()/"real";
  assert(std::filesystem::create_directory(real));
  const auto binding=source_binding(real/"ingress.wal",scope);
  const auto alias_dir=path.parent_path()/"alias";
  assert(::symlink(real.c_str(),alias_dir.c_str())==0);
  auto alias=binding;
  alias.wal_path=alias_dir/"ingress.wal";
  SimulatedEpochFenceV1 fence(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(!fence.bind_source(alias));
  assert(fence.bind_source(binding));
}

void callback_precedes_new_term_under_file_lock() {
  const auto path=new_path();
  const SimulatedFenceScopeV1 scope{101,102,103};
  const auto binding=source_binding(path.parent_path()/"ingress.wal",scope);
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.bind_source(binding));
  const auto old=first.grant(104);
  assert(old);
  SimulatedEpochFenceV1 second(path,scope,SimulatedFenceOpenV1::RecoverExisting);
  assert(second.healthy());
  std::atomic<bool> in_callback{false},release{false},grant_started{false};
  SimulatedFenceSubmitV1 outcome{};
  std::thread writer([&] {
    outcome=first.submit_durable(binding,*old,1,"report",[&] {
      in_callback=true;
      while (!release) std::this_thread::yield();
      return true;
    });
  });
  while (!in_callback) std::this_thread::yield();
  std::optional<SimulatedFenceTokenV1> newer;
  std::thread granter([&] {
    grant_started=true;
    newer=second.grant(105);
  });
  while (!grant_started) std::this_thread::yield();
  release=true;
  writer.join(); granter.join();
  assert(outcome==SimulatedFenceSubmitV1::Applied);
  assert(newer && newer->term==2);
  const auto state=second.snapshot();
  assert(state && state->term==2 && state->effect_count==1);
  int calls{};
  assert(first.submit_durable(binding,*old,2,"late",[&] { ++calls; return true; })==
         SimulatedFenceSubmitV1::Fenced);
  assert(calls==0);
}
} // namespace

void separate_receivers_require_shared_authority() {
  const SimulatedFenceScopeV1 scope{41,42,43};
  SimulatedEpochFenceV1 old_receiver(new_path(),scope,SimulatedFenceOpenV1::CreateNew);
  SimulatedEpochFenceV1 new_receiver(new_path(),scope,SimulatedFenceOpenV1::CreateNew);
  assert(old_receiver.healthy() && new_receiver.healthy());
  const auto old_writer=old_receiver.grant(101);
  const auto new_writer=new_receiver.grant(102);
  assert(old_writer && new_writer && old_writer->term==new_writer->term);
  assert(old_receiver.submit(*old_writer,900,"old") == SimulatedFenceSubmitV1::Applied);
  // Separate logs have no common decision point: both accept the effect.
  assert(new_receiver.submit(*new_writer,900,"new") == SimulatedFenceSubmitV1::Applied);

  SimulatedReceiverAuthorityV1 authority(scope);
  const auto empty_prefix=authority.prefix();
  assert(empty_prefix);
  const auto empty_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(empty_file,*empty_prefix));
  assert(SimulatedReceiverPrefixFileV1::read(empty_file)==empty_prefix);
  assert(!SimulatedReceiverPrefixFileV1::publish(empty_file,*empty_prefix));
  const auto first_term=authority.promote(0,201,empty_file);
  assert(first_term && *first_term==1);
  assert(authority.submit(201,*first_term,*old_writer,900,"old")==
         SimulatedFenceSubmitV1::Applied);
  assert(authority.submit(201,*first_term,*old_writer,899,"second")==
         SimulatedFenceSubmitV1::Applied);
  assert(!authority.promote(0,202,empty_file));
  const auto current_prefix=authority.prefix();
  assert(current_prefix && current_prefix->effects.size()==2);
  assert(!authority.promote(*first_term,202,empty_file));
  auto wrong_payload=*current_prefix;
  wrong_payload.effects.front().second="different";
  const auto wrong_payload_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(wrong_payload_file,wrong_payload));
  assert(!authority.promote(*first_term,202,wrong_payload_file));
  auto wrong_order=*current_prefix;
  std::swap(wrong_order.effects.front(),wrong_order.effects.back());
  const auto wrong_order_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(wrong_order_file,wrong_order));
  assert(!authority.promote(*first_term,202,wrong_order_file));
  const auto current_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(current_file,*current_prefix));
  assert(SimulatedReceiverPrefixFileV1::read(current_file)==current_prefix);
  const auto corrupt_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(corrupt_file,*current_prefix));
  assert(::chmod(corrupt_file.c_str(),0600)==0);
  const int corrupt_fd=::open(corrupt_file.c_str(),O_RDWR|O_CLOEXEC);
  assert(corrupt_fd>=0);
  const char altered='X';
  assert(::pwrite(corrupt_fd,&altered,1,48)==1);
  assert(::fsync(corrupt_fd)==0 && ::close(corrupt_fd)==0);
  assert(::chmod(corrupt_file.c_str(),0400)==0);
  assert(!SimulatedReceiverPrefixFileV1::read(corrupt_file));
  assert(!authority.promote(*first_term,202,corrupt_file));
  const auto torn_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(torn_file,*current_prefix));
  assert(::chmod(torn_file.c_str(),0600)==0);
  const int torn_fd=::open(torn_file.c_str(),O_RDWR|O_CLOEXEC);
  assert(torn_fd>=0);
  struct stat torn_info{};
  assert(::fstat(torn_fd,&torn_info)==0 && torn_info.st_size>3);
  assert(::ftruncate(torn_fd,torn_info.st_size-3)==0);
  assert(::fsync(torn_fd)==0 && ::close(torn_fd)==0);
  assert(::chmod(torn_file.c_str(),0400)==0);
  assert(!SimulatedReceiverPrefixFileV1::read(torn_file));
  assert(!authority.promote(*first_term,202,torn_file));
  const auto second_term=authority.promote(*first_term,202,current_file);
  assert(second_term && *second_term==2);
  assert(authority.submit(201,*first_term,*old_writer,901,"late")==
         SimulatedFenceSubmitV1::Fenced);
  assert(authority.submit(202,*second_term,*new_writer,900,"old")==
         SimulatedFenceSubmitV1::Replay);
  assert(authority.submit(202,*second_term,*new_writer,900,"new")==
         SimulatedFenceSubmitV1::Conflict);
  authority.set_available(false);
  assert(authority.submit(202,*second_term,*new_writer,902,"offline")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(!authority.promote(*second_term,203,current_file));
  authority.set_available(true);
  assert(authority.effect_count()==2);
}

void durable_receiver_authority_rejects_stale_prefix_after_restart() {
  const SimulatedFenceScopeV1 scope{51,52,53};
  const auto path=new_path();
  SimulatedDurableReceiverAuthorityV1 first(path,scope,
      SimulatedFenceOpenV1::CreateNew);
  SimulatedDurableReceiverAuthorityV1 second(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  assert(first.healthy() && second.healthy());
  const auto empty=first.prefix();
  assert(empty && empty->term==0 && empty->effects.empty());
  const auto empty_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(empty_file,*empty));
  const auto term1=first.promote(0,101,empty_file);
  assert(term1 && *term1==1);
  const auto writer=first.grant_writer(0,901);
  assert(writer && writer->term==1 && writer->writer_id==901);
  const SimulatedWriterFenceTokenV1 guessed{scope,7,901};
  assert(first.submit(101,*term1,guessed,55,"first")==
         SimulatedFenceSubmitV1::Fenced);
  assert(first.submit(101,*term1,*writer,55,"first")==
         SimulatedFenceSubmitV1::Applied);
  assert(!second.promote(1,102,empty_file));
  const auto stale=second.prefix();
  assert(stale && stale->term==1 && stale->effects.size()==1);
  const auto stale_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(stale_file,*stale));
  assert(first.submit(101,*term1,*writer,54,"second")==
         SimulatedFenceSubmitV1::Applied);
  assert(!second.promote(1,102,stale_file));
  const auto current=second.prefix();
  assert(current && current->term==1 && current->effects.size()==2 &&
         current->effects[0].first==55 && current->effects[1].first==54);
  auto reordered=*current;
  std::swap(reordered.effects[0],reordered.effects[1]);
  const auto reordered_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(reordered_file,reordered));
  assert(!second.promote(1,102,reordered_file));
  const auto current_file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(current_file,*current));
  const auto term2=second.promote(1,102,current_file);
  assert(term2 && *term2==2);
  assert(!first.promote(1,103,current_file));
  assert(first.submit(101,*term1,*writer,56,"stale")==
         SimulatedFenceSubmitV1::Fenced);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    SimulatedDurableReceiverAuthorityV1 other_process(path,scope,
        SimulatedFenceOpenV1::RecoverExistingDurably);
    const auto result=other_process.submit(101,*term1,*writer,56,"stale");
    ::_exit(other_process.healthy() &&
            result==SimulatedFenceSubmitV1::Fenced ? 0 : 1);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child);
  assert(WIFEXITED(child_status) && WEXITSTATUS(child_status)==0);
  assert(second.submit(102,*term2,*writer,55,"first")==
         SimulatedFenceSubmitV1::Replay);
  assert(second.submit(102,*term2,*writer,55,"changed")==
         SimulatedFenceSubmitV1::Conflict);
  const SimulatedWriterFenceTokenV1 wrong_writer{{51,52,54},1,901};
  assert(second.submit(102,*term2,wrong_writer,57,"wrong scope")==
         SimulatedFenceSubmitV1::Fenced);
  const auto next_writer=second.grant_writer(1,902);
  assert(next_writer && next_writer->term==2);
  assert(second.submit(102,*term2,*writer,55,"first")==
         SimulatedFenceSubmitV1::Fenced);
  assert(second.submit(102,*term2,*next_writer,55,"first")==
         SimulatedFenceSubmitV1::Replay);
  SimulatedDurableReceiverAuthorityV1 reopened(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const auto recovered=reopened.prefix();
  assert(reopened.healthy() && recovered && recovered->term==2 &&
         recovered->effects==current->effects);
  const auto moved=std::filesystem::path(path.string()+".moved");
  std::filesystem::rename(path,moved);
  assert(reopened.submit(102,*term2,*next_writer,58,"unavailable")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(!reopened.healthy());
}

void candidate_prefix_represents_more_than_1024_effects() {
  SimulatedReceiverPrefixV1 prefix{{61,62,63},4,{}};
  for (std::uint64_t id=1;id<=1025;++id)
    prefix.effects.emplace_back(id,"effect");
  const auto file=new_prefix_path();
  assert(SimulatedReceiverPrefixFileV1::publish(file,prefix));
  assert(SimulatedReceiverPrefixFileV1::read(file)==prefix);
}

void durable_dual_terms_fence_legacy_and_stale_writers() {
  const SimulatedFenceScopeV1 scope{71,72,73};
  const auto path=new_path();
  SimulatedEpochFenceV1 authority(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(authority.healthy());
  const auto receiver=std::get<SimulatedFenceTokenV1>(
      authority.compare_and_grant(0,101));
  const auto writer=std::get<SimulatedWriterFenceTokenV1>(
      authority.compare_and_grant_writer(0,201));
  assert(writer.term==1 && writer.writer_id==201);
  assert(std::get<SimulatedFenceGrantFailureV1>(
      authority.compare_and_grant_writer(0,203))==
      SimulatedFenceGrantFailureV1::TermMismatch);
  assert(std::get<SimulatedFenceGrantFailureV1>(
      authority.compare_and_grant_writer(1,0))==
      SimulatedFenceGrantFailureV1::Unavailable);
  const SimulatedWriterFenceTokenV1 wrong_scope{{71,72,74},1,201};
  assert(authority.submit_dual(receiver,wrong_scope,1,"first")==
         SimulatedFenceSubmitV1::Fenced);
  assert(authority.submit_dual(receiver,writer,1,"first")==
         SimulatedFenceSubmitV1::Applied);
  assert(authority.submit(receiver,2,"legacy bypass")==
         SimulatedFenceSubmitV1::Fenced);
  const auto replacement=std::get<SimulatedWriterFenceTokenV1>(
      authority.compare_and_grant_writer(1,202));
  assert(replacement.term==2);
  assert(authority.submit_dual(receiver,writer,1,"first")==
         SimulatedFenceSubmitV1::Fenced);
  assert(authority.submit_dual(receiver,replacement,1,"first")==
         SimulatedFenceSubmitV1::Replay);
  assert(authority.submit_dual(receiver,replacement,1,"changed")==
         SimulatedFenceSubmitV1::Conflict);
  const auto next_receiver=std::get<SimulatedFenceTokenV1>(
      authority.compare_and_grant(1,102));
  assert(authority.submit_dual(receiver,replacement,2,"late")==
         SimulatedFenceSubmitV1::Fenced);
  assert(authority.submit_dual(next_receiver,replacement,2,"next")==
         SimulatedFenceSubmitV1::Applied);
  const auto exact=authority.exact_snapshot();
  assert(exact && exact->term==2 && exact->owner_id==102 &&
         exact->writer_term==2 && exact->writer_id==202 &&
         exact->effects.size()==2);
  SimulatedEpochFenceV1 recovered(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const auto restored=recovered.exact_snapshot();
  assert(restored && restored->writer_term==2 && restored->writer_id==202 &&
         restored->effects==exact->effects);
  assert(recovered.submit_dual(next_receiver,writer,2,"next")==
         SimulatedFenceSubmitV1::Fenced);
  assert(recovered.submit_dual(next_receiver,replacement,2,"next")==
         SimulatedFenceSubmitV1::Replay);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    SimulatedEpochFenceV1 in_child(path,scope,
        SimulatedFenceOpenV1::RecoverExistingDurably);
    ::_exit(in_child.healthy() &&
        in_child.submit_dual(next_receiver,writer,2,"next")==
            SimulatedFenceSubmitV1::Fenced ? 0 : 1);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
}

void v1_effects_remain_readable_after_explicit_writer_upgrade() {
  const SimulatedFenceScopeV1 scope{81,82,83};
  const auto path=new_path();
  SimulatedEpochFenceV1 legacy(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto receiver=legacy.grant(101);
  assert(receiver && legacy.submit(*receiver,9,"historical")==
         SimulatedFenceSubmitV1::Applied);
  SimulatedEpochFenceV1 upgraded(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const auto writer=std::get<SimulatedWriterFenceTokenV1>(
      upgraded.compare_and_grant_writer(0,201));
  assert(upgraded.submit(*receiver,10,"legacy bypass")==
         SimulatedFenceSubmitV1::Fenced);
  assert(upgraded.submit_dual(*receiver,writer,9,"historical")==
         SimulatedFenceSubmitV1::Replay);
  const auto before=std::filesystem::file_size(path);
  assert(upgraded.submit_dual(*receiver,writer,10,"new")==
         SimulatedFenceSubmitV1::Applied);
  const auto after=std::filesystem::file_size(path);
  std::vector<char> duplicate(after-before);
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  assert(::pread(fd,duplicate.data(),duplicate.size(),
                 static_cast<off_t>(before))==
         static_cast<ssize_t>(duplicate.size()));
  assert(::pwrite(fd,duplicate.data(),duplicate.size(),
                  static_cast<off_t>(after))==
         static_cast<ssize_t>(duplicate.size()));
  assert(::fsync(fd)==0 && ::close(fd)==0);
  SimulatedEpochFenceV1 duplicate_log(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  assert(!duplicate_log.healthy());
}

void valid_crc_invalid_v2_headers_fail_closed() {
  const SimulatedFenceScopeV1 scope{84,85,86};
  for (int mutation=0;mutation<2;++mutation) {
    const auto path=new_path();
    SimulatedEpochFenceV1 writer(path,scope,SimulatedFenceOpenV1::CreateNew);
    assert(writer.grant(101));
    assert(std::holds_alternative<SimulatedWriterFenceTokenV1>(
        writer.compare_and_grant_writer(0,201)));
    const auto size=std::filesystem::file_size(path);
    constexpr std::size_t frame_size=40;
    std::vector<std::uint8_t> bytes(frame_size);
    const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0);
    const auto offset=static_cast<off_t>(size-frame_size);
    assert(::pread(fd,bytes.data(),bytes.size(),offset)==
           static_cast<ssize_t>(bytes.size()));
    if (mutation==0) bytes[10]=6; // Kind 6 requires a larger payload.
    else bytes[9]=1; // Version 1 cannot contain a writer grant.
    overwrite_u32(bytes.data()+12,test_crc(bytes.data(),12));
    overwrite_u32(bytes.data()+32,test_crc(bytes.data(),32));
    assert(::pwrite(fd,bytes.data(),bytes.size(),offset)==
           static_cast<ssize_t>(bytes.size()));
    assert(::fsync(fd)==0 && ::close(fd)==0);
    SimulatedEpochFenceV1 invalid(path,scope,
        SimulatedFenceOpenV1::RecoverExistingDurably);
    assert(!invalid.healthy());
  }
}

void dual_term_fault_recovery() {
  const SimulatedFenceScopeV1 scope{91,92,93};
  const auto path=new_path();
  SimulatedEpochFenceV1 initial(path,scope,SimulatedFenceOpenV1::CreateNew);
  const auto receiver=initial.grant(101);
  assert(receiver);
  int syncs{};
  SimulatedEpochFenceV1 uncertain(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [&](int) { ++syncs; errno=EIO; return -1; });
  assert(std::get<SimulatedFenceGrantFailureV1>(
      uncertain.compare_and_grant_writer(0,201))==
      SimulatedFenceGrantFailureV1::Unavailable);
  assert(syncs==1 && !uncertain.healthy());
  SimulatedEpochFenceV1 recovered(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  const auto exact=recovered.exact_snapshot();
  assert(exact && exact->writer_term==1 && exact->writer_id==201);
  const SimulatedWriterFenceTokenV1 writer{scope,1,201};
  int writes{};
  SimulatedEpochFenceV1 partial(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,{},
      [&](int fd,const void* data,std::size_t size,off_t offset) -> ssize_t {
        if (++writes==1) return ::pwrite(fd,data,std::min(size,5UL),offset);
        errno=ENOSPC; return -1;
      });
  assert(partial.submit_dual(*receiver,writer,1,"partial")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(writes==2 && !partial.healthy());
  SimulatedEpochFenceV1 retry(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  assert(retry.exact_snapshot()->effects.empty());
  assert(retry.submit_dual(*receiver,writer,1,"complete")==
         SimulatedFenceSubmitV1::Applied);
  int effect_syncs{};
  SimulatedEpochFenceV1 uncertain_effect(path,scope,
      SimulatedFenceOpenV1::RecoverExisting,
      [&](int) { ++effect_syncs; errno=EIO; return -1; });
  assert(uncertain_effect.submit_dual(*receiver,writer,2,"uncertain")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(effect_syncs==1 && !uncertain_effect.healthy());
  SimulatedEpochFenceV1 confirmed(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  assert(confirmed.exact_snapshot()->effects.size()==2);
  assert(confirmed.submit_dual(*receiver,writer,2,"uncertain")==
         SimulatedFenceSubmitV1::Replay);
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  struct stat info{};
  assert(::fstat(fd,&info)==0);
  char byte{};
  assert(::pread(fd,&byte,1,info.st_size-9)==1);
  byte^=0x01;
  assert(::pwrite(fd,&byte,1,info.st_size-9)==1);
  assert(::fsync(fd)==0 && ::close(fd)==0);
  SimulatedEpochFenceV1 corrupt(path,scope,
      SimulatedFenceOpenV1::RecoverExistingDurably);
  assert(!corrupt.healthy());
}

int main() {
  valid_crc_invalid_v2_headers_fail_closed();
  dual_term_fault_recovery();
  durable_dual_terms_fence_legacy_and_stale_writers();
  v1_effects_remain_readable_after_explicit_writer_upgrade();
  candidate_prefix_represents_more_than_1024_effects();
  durable_receiver_authority_rejects_stale_prefix_after_restart();
  separate_receivers_require_shared_authority();
  basic_recovery();
  living_old_owner_is_fenced();
  competing_effect_and_reassignment_follow_log_order();
  uncertain_effect_replays();
  receiver_confirms_complete_effect_before_replying();
  receiver_confirms_complete_genesis_directory();
  uncertain_reassignment_reloads();
  partial_write_recovery();
  process_exit_after_sync_recovers();
  failed_sync_closes_concurrent_calls_on_same_object();
  torn_tail_and_complete_corruption();
  corrupt_length_cannot_rewind_term();
  replacement_during_sync_fails_closed();
  copied_replacement_is_rejected();
  source_binding_and_serialized_effect();
  legacy_grant_and_replaced_source_fail_closed();
  source_aliases_and_callback_window_fail_closed();
  parent_directory_symlink_is_not_a_source_path();
  callback_precedes_new_term_under_file_lock();
}
