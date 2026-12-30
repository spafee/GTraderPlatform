#pragma once
#include <gtrader/execution_projection/counter_journal_v1.hpp>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <ostream>
#include <thread>
#include <unistd.h>

namespace gtrader::test {
// One observer per native writer. Only the start timestamps and the
// existing stall handshake are shared. Read totals after the writer joins.
struct CounterArchiveIoV1 {
  using U=std::uint64_t;
  using Io=runtime::JournalCommitIoV1;
  static constexpr U stride=runtime::owner_frame_header_and_trailer_v1+
      8*execution_projection::counter::CounterCodecV1::width;
  static U now() noexcept {
    using namespace std::chrono;
    return U(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
  }
  struct Timing {
    std::atomic<U> since{};
    U calls{},total{},batch{},peak{},end{};
    U batch_start{},start_ns{},end_ns{};
    void next() noexcept { batch=batch_start=0; }
    bool overlaps(U b,U c) const noexcept { return std::max(b,start_ns)<std::min(c,end_ns); }
    bool active() const noexcept { return since.load(std::memory_order_relaxed)!=0; }
    U age() const noexcept {
      const auto start=since.load(std::memory_order_relaxed);
      return start ? now()-start : 0;
    }
    auto measure(U last,auto call) noexcept {
      const auto start=now();
      since.store(start,std::memory_order_relaxed);
      const auto result=call();
      const auto saved=errno;
      const auto finish=now(),elapsed=finish-start;
      since.store(0,std::memory_order_relaxed);
      ++calls;
      total+=elapsed;
      if (!batch_start) batch_start=start;
      batch+=elapsed;
      if (!end || batch>peak || end==last) {
        peak=batch;end=last;start_ns=batch_start;end_ns=finish;
      }
      errno=saved; // Preserve EINTR and the runtime's exact-write policy.
      return result;
    }
  } write,sync;
  // Owner-only. Observe before B, using the existing periodic journal cut.
  struct QueuePeak {
    U index{},queued{},cut{},confirmed{},covered{},through{};
    void observe(U i,U n,U attempted,U durable) noexcept {
      if (n>queued) *this={i,n,attempted,durable};
      else if (queued && !covered && durable>=cut) { covered=i;through=durable; }
    }
  };
  std::atomic<bool> armed{},blocking{};
  U stalls{},injected_ns{},batches{},batch_max_rows{},write_bytes{},synced_rows{};
  explicit CounterArchiveIoV1(Io sink={}):sink_(sink) {}
  Io io() noexcept { return {this,send,flush}; }
  void report(std::ostream& out) const {
    out<<"native_batches="<<batches<<" batch_max_rows="<<batch_max_rows
       <<" write_calls="<<write.calls<<" write_bytes="<<write_bytes
       <<" write_total_ns="<<write.total<<" write_max_ns="<<write.peak<<" write_max_end="<<write.end
       <<" sync_calls="<<sync.calls<<" synced_rows="<<synced_rows
       <<" sync_total_ns="<<sync.total<<" sync_max_ns="<<sync.peak<<" sync_max_end="<<sync.end
       <<" injected_ns="<<injected_ns<<std::endl;
  }
private:
  Io sink_;
  U pending_{};
  static ssize_t send(void* p,int fd,const std::uint8_t* bytes,std::size_t n) noexcept {
    auto& x=*static_cast<CounterArchiveIoV1*>(p);
    // The first call receives a complete GOA1 batch. A short write or
    // EINTR retains the same ordinal and adds time to the same batch.
    if (!x.pending_) {
      ++x.batches;
      x.pending_=n/stride;
      x.batch_max_rows=std::max(x.batch_max_rows,x.pending_);
      x.write.next();
    }
    const auto rc=x.write.measure(x.synced_rows+x.pending_,[&] {
      return x.sink_.write ? x.sink_.write(x.sink_.context,fd,bytes,n) : ::write(fd,bytes,n);
    });
    if (rc>0) x.write_bytes+=U(rc);
    return rc;
  }
  static int flush(void* p,int fd) noexcept {
    auto& x=*static_cast<CounterArchiveIoV1*>(p);
    if (x.armed.load() && !x.stalls) {
      const auto start=now();
      x.blocking=true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      x.blocking=false;
      x.injected_ns=now()-start;
      ++x.stalls;
    }
    x.sync.next();
    const auto rc=x.sync.measure(x.synced_rows+x.pending_,[&] {
      return x.sink_.sync ? x.sink_.sync(x.sink_.context,fd) : ::fsync(fd);
    });
    if (!rc) x.synced_rows+=x.pending_;
    x.pending_=0;
    return rc;
  }
};
}
