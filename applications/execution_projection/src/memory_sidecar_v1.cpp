#include "memory_gateway_v1.hpp"
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>

#include <gtrader/contracts/market_reference_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace gtrader::execution_projection {
namespace {
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Mode=MemorySidecarOpenModeV1;
using Byte=std::uint8_t;
using Word=std::uint64_t;
using Magic=std::array<Byte,4>;
constexpr Magic data_magic{'M','S','D','1'},head_magic{'M','S','H','1'};
constexpr Magic fact_magic{'M','S','F','1'},witness_magic{'M','S','W','1'};

template<std::size_t Words>
auto frame(Magic magic,const std::array<Word,Words>& fields) {
  using runtime::detail::put_be;
  std::array<Byte,10+8*Words+8> bytes{};
  std::ranges::copy(magic,bytes.begin());
  auto out=std::span<Byte>(bytes).subspan(4);
  put_be(out,static_cast<std::uint32_t>(bytes.size()));
  put_be(out,std::uint16_t{1});
  for (const auto field:fields) put_be(out,field);
  put_be(out,runtime::journal_crc32_v1(std::span(bytes).first(bytes.size()-8)));
  put_be(out,runtime::kJournalCommitMarkerV1);
  return bytes;
}

auto encode(const Fact& f) {
  const auto& p=f.plan;
  return frame<23>(fact_magic,{f.delivery_sequence,static_cast<Word>(f.kind),
      p.plan_id,p.intent_id,p.tenant_id,p.account_id,p.order_id,p.order_revision,
      p.reservation_id,p.venue_id,p.instrument_id,p.lots,p.risk_token,
      static_cast<Word>(p.side),std::bit_cast<Word>(p.limit_price_ticks),
      p.expected_venue_session_id,f.quote_sequence,f.source_sequence,f.event_id,
      f.execution_id,f.cancel_request_id,f.lots,std::bit_cast<Word>(f.price_ticks)});
}

// A write callback runs on the sole consumer thread. It must not claim or
// retire the same head through this writer or through another instance.
thread_local bool writing_sidecar{};
struct WriteScope {
  WriteScope() { writing_sidecar=true; }
  ~WriteScope() { writing_sidecar=false; }
};

constexpr auto fact_size=decltype(encode(Fact{})){}.size();
constexpr runtime::JournalReplayLayoutV1 layout{fact_magic,8,10,fact_size,
    [](std::uint16_t version,std::uint32_t size) noexcept {
      using Status=runtime::JournalFrameStatusV1;
      return version==1 && size==fact_size ? Status::Frame : Status::Corrupt;
    }};

Fact decode(std::span<const Byte> bytes) {
  auto input=bytes.subspan(10);
  const auto word=[&] { return runtime::detail::take_be<Word>(input); };
  return {word(),static_cast<Kind>(word()),
      {word(),word(),word(),word(),word(),word(),word(),word(),word(),word(),
       word(),static_cast<contracts::Side>(word()),std::bit_cast<std::int64_t>(word()),word()},
      word(),word(),word(),word(),word(),word(),std::bit_cast<std::int64_t>(word())};
}

struct Log {
  std::filesystem::path path;
  int fd{-1};
  struct stat info{};
  Log()=default;
  Log(const Log&)=delete;
  Log& operator=(const Log&)=delete;
  ~Log() { if (fd>=0) ::close(fd); }

  bool open(std::filesystem::path name,bool create) {
    path=std::move(name);
    fd=::open(path.c_str(),O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY|
        (create ? O_CREAT|O_EXCL : 0),0600);
    return fd>=0 && ::flock(fd,LOCK_EX|LOCK_NB)==0 && ::fstat(fd,&info)==0 &&
           S_ISREG(info.st_mode) && info.st_size>=0 && current();
  }
  Word size() const { return static_cast<Word>(info.st_size); }
  bool current() const noexcept {
    struct stat named{};
    if (::lstat(path.c_str(),&named)!=0 || !S_ISREG(named.st_mode) || named.st_nlink!=1 ||
        info.st_dev!=named.st_dev || info.st_ino!=named.st_ino ||
        info.st_size!=named.st_size) return false;
#ifdef __APPLE__
    return info.st_mtimespec.tv_sec==named.st_mtimespec.tv_sec &&
           info.st_mtimespec.tv_nsec==named.st_mtimespec.tv_nsec &&
           info.st_ctimespec.tv_sec==named.st_ctimespec.tv_sec &&
           info.st_ctimespec.tv_nsec==named.st_ctimespec.tv_nsec;
#else
    return info.st_mtim.tv_sec==named.st_mtim.tv_sec && info.st_mtim.tv_nsec==named.st_mtim.tv_nsec &&
           info.st_ctim.tv_sec==named.st_ctim.tv_sec && info.st_ctim.tv_nsec==named.st_ctim.tv_nsec;
#endif
  }
  bool matches(Word offset,std::span<const Byte> expected) const {
    std::array<Byte,fact_size*MemorySidecarV1::max_batch> bytes;
    return expected.size()<=bytes.size() &&
        runtime::journal_read_exact_v1(fd,offset,bytes.data(),expected.size()) &&
        std::ranges::equal(expected,std::span(bytes).first(expected.size()));
  }
  bool append(std::span<const Byte> bytes,runtime::JournalCommitIoV1 io={}) {
    const auto offset=size();
    // Snapshot after the last write, before sync can stall. Taking this
    // snapshot after sync would adopt changes to earlier acknowledged rows.
    // Metadata is an early warning only. Cold replay still verifies all rows.
    struct Pending { runtime::JournalCommitIoV1 io; struct stat& info; } pending{io,info};
    const runtime::JournalCommitIoV1 guarded{&pending,
        [](void* ctx,int file,const Byte* data,std::size_t count) noexcept {
          const auto& ops=static_cast<Pending*>(ctx)->io;
          return ops.write ? ops.write(ops.context,file,data,count) : ::write(file,data,count);
        },
        [](void* ctx,int file) noexcept {
          const auto& state=*static_cast<Pending*>(ctx);
          if (::fstat(file,&state.info)!=0) return -1;
          return state.io.sync ? state.io.sync(state.io.context,file) : ::fsync(file);
        }};
    return current() && runtime::journal_commit_bytes_v1(fd,bytes,guarded)==
        runtime::JournalCommitStatusV1::Durable &&
        size()==offset+bytes.size() && matches(offset,bytes) && current();
  }
};

bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.parent_path();
  const int fd=::open(parent.empty() ? "." : parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool synced=::fsync(fd)==0;
  ::close(fd);
  return synced;
}
} // namespace

struct MemorySidecarV1::Impl {
  const pid_t process{::getpid()};
  // The retained signal uniquely identifies this binding without keeping
  // either the owner or the queue alive.
  std::shared_ptr<std::atomic<bool>> bound_failure;
  MemoryScopeV1 scope{};
  runtime::JournalCommitIoV1 io{};
  Log data,head;
  // Cold recovery and explicit inspection only. A queue writer tracks the
  // verified position independently of any materialized history.
  std::shared_ptr<std::vector<Fact>> cache=std::make_shared<std::vector<Fact>>();
  Word written{};
  runtime::JournalCrc32V1 prefix;
  Word external{2};
  bool ready{};

  void fail() noexcept {
    ready=false;
    if (bound_failure) bound_failure->store(true,std::memory_order_release);
  }

  static auto witness(runtime::JournalCrc32V1& chain,std::span<const Byte> bytes,Word delivery) {
    chain.update(bytes.first(bytes.size()-8));
    return frame<2>(witness_magic,{delivery,chain.value()});
  }

  bool initialize(const std::filesystem::path& path,Mode mode) {
    const bool create=mode==Mode::CreateNew;
    if ((!create && mode!=Mode::RecoverExisting) || path.empty() ||
        path.native().find('\0')!=std::string::npos ||
        !scope.tenant_id || !scope.account_id || !scope.venue_id || !scope.instrument_id ||
        !scope.venue_session_id || !scope.producer_id || !scope.partition_key ||
        !scope.epoch || !scope.book_id || !scope.feed_id || !scope.feed_partition ||
        !scope.feed_epoch || scope.trading_day>UINT32_MAX ||
        !contracts::TradingDayV1{1,1,static_cast<std::uint32_t>(scope.trading_day)}.valid() ||
        !data.open(path,create) || !head.open(path.string()+".head",create)) return false;
    if (!create) return replay(true);
    const auto id=binding();
    return data.append(frame(data_magic,id)) && head.append(frame(head_magic,id)) &&
           sync_parent(path) && data.current() && head.current();
  }

  std::array<Word,18> binding() const {
    const auto& name=data.path.native();
    return {
        runtime::journal_crc32_v1({reinterpret_cast<const Byte*>(name.data()),name.size()}),
        static_cast<Word>(data.info.st_dev),static_cast<Word>(data.info.st_ino),
        static_cast<Word>(head.info.st_dev),static_cast<Word>(head.info.st_ino),
        scope.tenant_id,scope.account_id,scope.venue_id,scope.instrument_id,
        scope.venue_session_id,scope.producer_id,scope.partition_key,scope.epoch,scope.trading_day,
        scope.book_id,scope.feed_id,scope.feed_partition,scope.feed_epoch};
  }

  // A diagnostic read after a queue append must reconstruct exactly the
  // existing writer position, never replace it with a different valid cut.
  bool replay(bool opening) {
    if (!cache) cache=std::make_shared<std::vector<Fact>>();
    auto& facts=*cache;
    const auto id=binding();
    const auto header=frame(data_magic,id),anchor=frame(head_magic,id);
    if (!facts.empty() || !data.matches(0,header) || !head.matches(0,anchor)) return false;
    if (opening && (::fsync(data.fd)!=0 || ::fsync(head.fd)!=0 ||
                    !sync_parent(data.path))) return false;
    runtime::JournalCrc32V1 replayed,chain;
    replayed.update(header);
    Word next=2;
    Word witnessed=anchor.size();
    for (Word offset=header.size();offset<data.size();offset+=fact_size) {
      const auto row=runtime::read_journal_frame_v1(data.fd,offset,data.size(),layout);
      if (row.status!=runtime::JournalFrameStatusV1::Frame) return false;
      replayed.update(row.bytes);
      const auto fact=decode(row.bytes);
      if (!valid_memory_route_fact_v1(fact,scope,facts.size()+1,next) ||
          !std::ranges::equal(encode(fact),row.bytes)) return false;
      const auto expected=witness(chain,row.bytes,fact.delivery_sequence);
      if (!head.matches(witnessed,expected)) return false;
      witnessed+=expected.size();
      facts.push_back(fact);
      if (fact.source_sequence) ++next;
    }
    const std::array<Word,3> identity{static_cast<Word>(data.info.st_dev),
        static_cast<Word>(data.info.st_ino),data.size()};
    const auto cut=runtime::verified_file_cut_v1(data.path,{{},identity});
    if (!cut || cut->crc32!=replayed.value() || witnessed!=head.size() ||
        !data.current() || !head.current()) return false;
    if (!opening)
      return facts.size()==written && next==external && chain.value()==prefix.value();
    written=facts.size();
    external=next;
    prefix=chain;
    return true;
  }
};

MemorySidecarV1::MemorySidecarV1(std::filesystem::path path,MemoryScopeV1 scope,
    Mode mode,runtime::JournalCommitIoV1 io) {
  if (runtime::HotPathIoScopeV1::active()) return;
  impl_=std::make_unique<Impl>();
  impl_->scope=scope;
  impl_->io=io;
  if (impl_->initialize(path,mode)) impl_->ready=true;
  else impl_.reset();
}
MemorySidecarV1::~MemorySidecarV1()=default;

bool MemorySidecarV1::healthy() const noexcept {
  if (runtime::HotPathIoScopeV1::active() || !impl_ ||
      thread_!=std::this_thread::get_id() || impl_->process!=::getpid() ||
      !impl_->ready) return false;
  if (!impl_->data.current() || !impl_->head.current()) impl_->fail();
  return impl_->ready;
}
std::span<const Fact> MemorySidecarV1::facts() const noexcept {
  if (!healthy() || !impl_->written) return {};
  auto& s=*impl_;
  if (!s.cache || s.cache->size()!=s.written) {
    s.ready=false;
    try {
      s.ready=s.replay(false);
    } catch (...) {
      // An incomplete view must never be exposed, including on allocation failure.
    }
    if (!s.ready) {
      s.fail();
      return {};
    }
  }
  return *s.cache;
}
bool MemorySidecarV1::append(const Fact& fact) noexcept {
  // After joining, only the bound queue may advance this writer's prefix.
  if (thread_!=std::this_thread::get_id() || !impl_ || impl_->bound_failure) return false;
  // The sync hook can mutate caller-owned storage while the write is in flight.
  const Fact snapshot=fact;
  return append_batch({&snapshot,1});
}

bool MemorySidecarV1::append_batch(std::span<const Fact> facts) noexcept {
  if (facts.empty() || facts.size()>max_batch || writing_sidecar || !healthy()) return false;
  WriteScope writing;
  auto& s=*impl_;
  auto external=s.external;
  Word delivery=s.written;
  for (const auto& fact:facts) {
    if (!valid_memory_route_fact_v1(fact,s.scope,++delivery,external)) return false;
    if (fact.source_sequence) ++external;
  }
  s.ready=false;
  try {
    // Keep one witness per fact, including the intermediate rolling CRCs.
    // A torn group is rejected by ordinary replay. Never truncate or retry it.
    constexpr auto witness_size=decltype(frame<2>(witness_magic,{})){}.size();
    std::array<Byte,max_batch*witness_size> witnesses;
    std::array<Byte,max_batch*fact_size> rows;
    for (std::size_t i=0;i<facts.size();++i) {
      const auto row=encode(facts[i]);
      const auto marker=Impl::witness(s.prefix,row,facts[i].delivery_sequence);
      std::ranges::copy(row,rows.begin()+i*fact_size);
      std::ranges::copy(marker,witnesses.begin()+i*witness_size);
    }
    // The data sync can stall. Recheck the new witness bytes afterwards,
    // even when file identity, size and timestamp have not changed.
    const auto offset=s.head.size();
    const auto markers=std::span(witnesses).first(facts.size()*witness_size);
    if (!s.head.append(markers) ||
        !s.data.append(std::span(rows).first(facts.size()*fact_size),s.io) ||
        !s.head.matches(offset,markers) || !s.head.current() || !s.data.current()) return false;
    // Direct append constructs a cold prefix for reconciliation. Once a
    // queue is bound there is no need to retain or grow a second ledger.
    if (s.bound_failure) s.cache.reset();
    else {
      // Direct cold appends must leave a previously verified snapshot intact.
      if (s.cache.use_count()!=1) s.cache=std::make_shared<std::vector<Fact>>(*s.cache);
      s.cache->insert(s.cache->end(),facts.begin(),facts.end());
    }
    s.written=delivery;
    s.external=external;
    s.ready=true;
    return true;
  } catch (...) { return false; }
}

MemoryRecoveryV1 MemorySidecarV1::restore_owner(InMemoryExecutionV1& owner,
    SimulatedCounterV1& counter,Word barrier,Word last_quote_sequence) noexcept {
  using Recovery=MemoryRecoveryV1;
  if (!owner.on_owner_thread() || !healthy() || impl_->bound_failure)
    return Recovery::Unavailable;
  if (owner.protected_scope()!=impl_->scope) return Recovery::ScopeMismatch;
  return owner.recover(counter,impl_->cache,barrier,last_quote_sequence);
}

MemorySidecarStepV1 MemorySidecarV1::consume_one(InMemoryExecutionV1& owner) noexcept {
  return consume_batch(owner,1);
}

MemorySidecarStepV1 MemorySidecarV1::consume_batch(InMemoryExecutionV1& owner,
                                                   std::size_t limit) noexcept {
  using Step=MemorySidecarStepV1;
  if (!limit || limit>max_batch || runtime::HotPathIoScopeV1::active() ||
      writing_sidecar || thread_!=std::this_thread::get_id() ||
      owner.on_owner_thread() || (impl_ && impl_->process!=::getpid()))
    return Step::Unavailable;
  if (!owner.session_id()) return Step::Unavailable;
  const auto& signal=owner.session_->backlog.failed_;
  // Consumer binding is permanent. On an empty startup queue there is no
  // head to fail, so reject an unusable writer before it can claim the thread.
  // Once a head exists, retain the ordinary failure latch and its evidence.
  const bool joining=!impl_ || impl_->bound_failure!=signal;
  const bool idle_join=joining && !owner.pending();
  if (idle_join && (!impl_ || impl_->bound_failure || owner.protected_scope()!=impl_->scope ||
                    !owner.matches_prefix(*impl_->cache) || !healthy()))
    return Step::Unavailable;
  if (!owner.bind_sidecar()) return Step::Unavailable;
  // Binding the thread alone would still let two files on that thread
  // alternate acknowledgements. Only this consumer reads or sets the claim.
  if (joining && owner.session_->writer_claimed)
    return owner.sidecar_failed() ? Step::Failed : Step::Unavailable;
  const auto claim=[&] {
    owner.session_->writer_claimed=true;
    impl_->bound_failure=signal;
    // Release the empty recovery view during startup, before the first batch.
    if (!impl_->written) impl_->cache.reset();
  };
  if (idle_join) {
    if (owner.sidecar_failed()) return Step::Failed;
    claim();
    return Step::Empty;
  }
  Fact recovered;
  const auto* fact=owner.sidecar_front(0,recovered);
  if (!fact) {
    if (owner.session_->backlog.recovered_pending()) {
      (void)owner.fail_delivery(owner.delivered()+1);
      return Step::Failed;
    }
    return owner.sidecar_failed() ? Step::Failed : Step::Empty;
  }
  const auto sequence=fact->delivery_sequence;
  const auto fail=[&] {
    (void)owner.fail_delivery(sequence);
    return Step::Failed;
  };
  if (!impl_ || owner.sidecar_failed() || owner.protected_scope()!=impl_->scope ||
      owner.delivered()!=impl_->written) return fail();
  if (!impl_->bound_failure) {
    if (!owner.matches_prefix(*impl_->cache)) return fail();
    claim();
  }
  if (impl_->bound_failure!=signal) {
    // A bound writer offered another live queue has violated both bindings.
    impl_->bound_failure->store(true,std::memory_order_release);
    return fail();
  }
  const auto count=std::min(limit,owner.pending());
  if (count==1) {
    if (!append_batch({fact,1})) return fail();
  } else {
    std::array<Fact,max_batch> batch;
    batch[0]=*fact;
    for (std::size_t i=1;i<count;++i) {
      const auto* item=owner.sidecar_front(i,recovered);
      if (!item) return fail();
      batch[i]=*item;
    }
    if (!append_batch(std::span(batch).first(count))) return fail();
  }
  // Publish after both syncs and byte checks, before releasing any queue
  // credit. A fresh session can still be attaching its first gateway.
  if (owner.session_->restore_from_gateway)
    owner.session_->gateway->verified.store(impl_->written,std::memory_order_release);
  for (std::size_t i=0;i<count;++i) {
    if (!owner.acknowledge(sequence+i)) {
      (void)owner.fail_delivery(sequence+i);
      return Step::Failed;
    }
  }
  return Step::Stored;
}
} // namespace gtrader::execution_projection
