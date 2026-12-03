#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace fs=std::filesystem;
using namespace gtrader::oms;

enum class SyncAction { Native,Fail,Observe,Replace };
SyncAction action=SyncAction::Native;
int observed{};
dev_t device{};
ino_t inode{};
fs::path journal,detached,replacement;

void check_unavailable(DurableReservationLedger& oms) {
  assert(!oms.snapshot(1,101) && !oms.snapshot_hold(1,801) && !oms.journal_position());
  assert(!oms.healthy() && oms.recovery_status()==OmsRecoveryStatus::IoError);
}
}

extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (action!=SyncAction::Native && ::fstat(descriptor,&info)==0 &&
      info.st_dev==device && info.st_ino==inode) {
    ++observed;
    if (action==SyncAction::Fail) {
      errno=EIO;
      return -1;
    }
    if (action==SyncAction::Replace) {
      assert(::rename(journal.c_str(),detached.c_str())==0);
      assert(::rename(replacement.c_str(),journal.c_str())==0);
    }
  }
  using Sync=int (*)(int);
  static const Sync native=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return native ? native(descriptor) : -1;
}

int main() {
  char pattern[]="/tmp/gtrader-oms-recovery-sync-XXXXXX";
  assert(::mkdtemp(pattern));
  const fs::path directory(pattern);
  journal=directory/"orders.omj";
  detached=directory/"original.omj";
  replacement=directory/"replacement.omj";
  std::uintmax_t before_append{};
  {
    DurableReservationLedger writer(journal);
    assert(writer.healthy() && writer.add({1,101,1,10,7,99,10,Side::Buy})==Status::Ok);
    before_append=fs::file_size(journal);
    struct stat info{};
    assert(::stat(journal.c_str(),&info)==0);
    device=info.st_dev;
    inode=info.st_ino;
    action=SyncAction::Fail;
    assert(writer.reserve_external(7,1,101,1,801,3)==Status::IoError && observed==1);
    check_unavailable(writer);
  }
  const auto pending_size=fs::file_size(journal);
  assert(pending_size>before_append);
  {
    // The complete append survives in the file, but its second sync can still fail.
    observed=0;
    DurableReservationLedger reopened(journal);
    check_unavailable(reopened);
    assert(observed==1 && fs::file_size(journal)==pending_size);
  }
  {
    observed=0;
    action=SyncAction::Observe;
    DurableReservationLedger recovered(journal);
    assert(recovered.healthy() && recovered.recovery_status()==OmsRecoveryStatus::Ready &&
           observed==1 && fs::file_size(journal)==pending_size);
    const auto order=recovered.snapshot(1,101);
    const auto hold=recovered.snapshot_hold(1,801);
    assert(order && order->external==3 && order->available()==7 && hold && hold->lots==3);
    action=SyncAction::Native;
    assert(recovered.reserve_external(7,1,101,1,801,3)==Status::Replay);
    assert(recovered.snapshot(1,101)->external==3);
  }
  assert(fs::copy_file(journal,replacement));
  {
    // Synchronizing the old descriptor cannot certify a replacement at the name.
    observed=0;
    action=SyncAction::Replace;
    DurableReservationLedger replaced(journal);
    check_unavailable(replaced);
    assert(observed==1 && fs::exists(detached) && fs::exists(journal));
  }
  action=SyncAction::Native;
  fs::remove_all(directory);
}
