#include "gro2_history_verifier_v1.hpp"
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <type_traits>
#include <unistd.h>

using namespace gtrader::ems::detail;
using namespace std::chrono_literals;
using Mode=Gro2HistoryVerifierV1::Mode;
using Clock=std::chrono::steady_clock;

int main() {
  char folder[]="/tmp/gro2-history-XXXXXX";
  assert(::mkdtemp(folder));
  const auto file=std::filesystem::path(folder)/"retired";
  const auto seal=file.parent_path()/"active.seal";
  const int fd=::open(file.c_str(),O_CREAT|O_EXCL|O_RDWR,0600);
  assert(fd>=0 && ::write(fd,"a",1)==1);
  const auto observe=[&] {
    HistoryCustody c;
    struct stat info{};
    assert(c.watch(fd) && ::fstat(fd,&info)==0);
    c.record(file,info);
    c.require_absent(seal);
    return c;
  };
  const auto until=Clock::now()+60s;
  // Even a complete file observation cannot upgrade the local baseline.
  Gro2HistoryVerifierV1 local(3,Mode::Full);
  assert(!local.renew(3,until,observe()) && !local.active_only());
  Gro2HistoryVerifierV1 empty(3,Mode::Patrol);
  assert(!empty.renew(3,until,HistoryCustody{}));
  Gro2HistoryVerifierV1 expired(3,Mode::Patrol);
  assert(!expired.renew(3,Clock::now()-1s,observe()));
  Gro2HistoryVerifierV1 wrong(3,Mode::Patrol);
  assert(!wrong.renew(2,until,observe()));

  Gro2HistoryVerifierV1 history(3,Mode::Patrol);
  assert(history.renew(3,until,observe()) && !history.active_only());
  assert(history.select(3,true,4096,4095) && !history.active_only());
  assert(history.select(3,true,4096,4096) && history.active_only());
  assert(history.select(3,false,4096,{}) && !history.active_only());
  assert(history.select(3,true,4096,{}) && history.active_only());
  assert(!history.select(4,true,4096,{}) && !history.active_only());
  assert(!history.select(3,true,4096,{})); // a veto cannot be cleared by another RPC

  // A missing seal was part of the full observation. Losing that condition
  // must revoke the active read even if the seal subsequently disappears.
  Gro2HistoryVerifierV1 changed(3,Mode::Patrol);
  assert(changed.renew(3,until,observe()) && changed.select(3,true,4096,{}));
  const int marker=::open(seal.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
  assert(marker>=0 && ::close(marker)==0);
  assert(!changed.confirm() && !changed.active_only());
  assert(std::filesystem::remove(seal) && !changed.renew(3,until,observe()));

  // A new scan cannot shrink the set of files under continuous observation.
  Gro2HistoryVerifierV1 partial(3,Mode::Patrol);
  auto both=observe();
  const auto other=file.parent_path()/"archive";
  const int archive=::open(other.c_str(),O_CREAT|O_EXCL|O_RDWR,0600);
  struct stat info{};
  assert(archive>=0 && both.watch(archive) && ::fstat(archive,&info)==0);
  both.record(other,info);
  assert(partial.renew(3,until,std::move(both)));
  assert(!partial.renew(3,until,observe()));
  assert(::close(archive)==0);

  // If a complete, fresh scan succeeds after the old identity was
  // displaced, a new generation is still required to change that binding.
  Gro2HistoryVerifierV1 rebound(3,Mode::Patrol);
  assert(rebound.renew(3,until,observe()));
  std::filesystem::rename(file,file.parent_path()/"displaced");
  std::filesystem::rename(other,file);
  HistoryCustody replacement;
  const int other_fd=::open(file.c_str(),O_RDONLY);
  assert(other_fd>=0 && replacement.watch(other_fd) && ::fstat(other_fd,&info)==0);
  replacement.record(file,info);
  replacement.require_absent(seal);
  assert(!rebound.renew(3,until,std::move(replacement)));
  assert(::close(other_fd)==0);
  std::filesystem::rename(file,other);
  std::filesystem::rename(file.parent_path()/"displaced",file);

  Gro2HistoryVerifierV1 old(3,Mode::Patrol);
  assert(old.renew(3,until,observe()));
  auto watches=old.retire();
  // Retired watches must not be accepted as a successor's audit.
  using Retired=decltype(watches)::value_type;
  static_assert(!std::is_constructible_v<HistoryCustody,Retired&&>);
  assert(watches && watches->no_changes() && !old.select(3,true,4096,{}));
  Gro2HistoryVerifierV1 successor(4,Mode::Patrol);
  assert(!successor.active_only() && !successor.select(4,true,4096,{}));
#if defined(__linux__) || defined(__APPLE__)
  Gro2HistoryVerifierV1 broken(3,Mode::NotifiedFull);
  assert(!broken.unchanged() && !broken.start_scan()->watch(-1));
  assert(!broken.unchanged() && !broken.start_scan()->watch(fd));
  Gro2HistoryVerifierV1 monitored(3,Mode::NotifiedFull);
  assert(!monitored.unchanged() && monitored.start_scan()->watch(fd));
  const int queue=monitored.notification_fd();
  assert(queue>=0);
  for (int i=0;i<512;++i)
    assert(monitored.start_scan()->watch(fd) && monitored.notification_fd()==queue);
  assert(monitored.unchanged() && !monitored.active_only());
  auto retired=monitored.retire();
  assert(retired && retired->no_changes() && monitored.notification_fd()<0);
#endif
  assert(::pwrite(fd,"b",1,0)==1);
#if defined(__linux__)
  assert(!watches->no_changes());
#endif
#if defined(__linux__) || defined(__APPLE__)
  assert(!retired->no_changes());
#endif
  assert(::close(fd)==0);
  std::filesystem::remove_all(folder);
}
