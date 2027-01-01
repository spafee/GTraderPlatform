#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_journal_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include "counter_failure_diagnostic_v1.hpp"
#include "counter_archive_io_v1.hpp"
#include <sstream>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <semaphore>
#include <unistd.h>
#include <sys/wait.h>
#include <csignal>

namespace {
using namespace gtrader::execution_projection::counter;
using namespace gtrader::runtime;
using namespace std::chrono_literals;
using Codec=CounterCodecV1;
using Source=ReplaySourceV1<CounterEventV1,CounterViewV1>;
using Status=ArchiveStatusV1;
using Path=std::filesystem::path;
constexpr ReplayManifestV1 manifest{{1,99,7,11},Codec::domain,Codec::schema,1,2,3,4,5};
constexpr CounterViewV1 view{1,2,3,4,5,6,7,-8,{9,10,1,2,13},{14,15,3,4,18}};

CounterEventV1 notice(char suffix) {
  CounterEventV1 e{CounterActionV1::OrderNotice,CounterOriginV1::Push,
      {1,10,7,99,31,90,7,42,20241128,300,20,3,7},Vendor::Fix,
      7,8,9,902,701,11,12,13,4,100,Side::Buy,Offset::CloseToday,
      Id("  0001"),Id(std::string(80,'S')),Id(std::string(79,'0')+suffix),'Z',
      11,10,12,13,14,20241129,90000,100,2,
      {3,4,5,6,CounterPositionRiskV1::CloseRule::YesterdayFirst},{20,2,22,true,false},
      U(State::Partial),2,24,25,3,-4,'1','3'};
  return e;
}

void codec() {
  Codec c;
  const auto e=notice('A');
  const auto words=c.encode(e,view);
  // Shorter IDs must clear unused bytes from every previous row.
  Codec::Words reused;
  reused.fill(UINT64_MAX);
  for (std::size_t n=0;n<=80;++n) {
    auto changing=e;
    changing.reference=Id(std::string(n,'R'));
    changing.system=Id(std::string(80-n,'S'));
    changing.execution=Id(std::string(n,char(0x80)));
    c.encode_into(reused,changing,view);
    CounterEventV1 event{};
    CounterViewV1 state{};
    assert(reused==c.encode(changing,view));
    assert(c.decode(reused,event,state) && event==changing && state==view);
    // Exercise every byte of all three packed IDs at every boundary.
    // A NUL in the payload or a nonzero pad byte must reject the entire row.
    for (std::size_t offset:{28u,39u,50u}) {
      auto packed=reused;
      for (std::size_t i=0;i<80;++i) {
        auto& word=packed[offset+1+i/8];
        const auto saved=word;
        const auto mask=U{255}<<(56-8*(i%8));
        word=i<packed[offset] ? word&~mask : word|mask;
        assert(!c.decode(packed,event,state) && event==changing && state==view);
        word=saved;
      }
    }
  }
  CounterEventV1 out{};
  CounterViewV1 v{};
  assert(c.decode(words,out,v) && out==e && v==view);
  assert(!c.decode(std::span{words}.first(words.size()-1),out,v));
  const auto corrupt=[&](std::size_t at,U value) {
    auto w=words;
    w[at]=value;
    assert(!c.decode(w,out,v) && out==e && v==view);
  };
  // Schema 1 offsets. Reject values before narrowing and retain the last
  // successful decode even when the corruption is near the end.
  corrupt(0,0);
  corrupt(1,4);
  corrupt(15,1ULL<<32);
  corrupt(26,257);
  corrupt(27,6);
  corrupt(28,81);
  corrupt(29,words[29]|1); // nonzero byte after the declared ID
  corrupt(29,0);          // embedded NUL
  corrupt(61,256);
  corrupt(75,3);
  corrupt(79,2);
  corrupt(80,2);
  corrupt(81,8);
  corrupt(85,1ULL<<32);
  corrupt(88,256);
  auto bad=e;
  bad.action=CounterActionV1::QueryEvidence;
  bad.state=U(Query::Trade)+1;
  assert(!c.decode(c.encode(bad,v),out,v));
  bad.action=CounterActionV1::Failure;
  bad.state=0;
  assert(!c.decode(c.encode(bad,v),out,v));
}

struct Gate {
  std::binary_semaphore entered{0},resume{0};
  bool pause_second{};
  unsigned syncs{};
  bool fail_second{};
  static int sync(void* context,int fd) noexcept {
    auto& g=*static_cast<Gate*>(context);
    assert(!HotPathIoScopeV1::active());
    ++g.syncs;
    if (g.syncs==1 || (g.syncs==2 && g.pause_second)) {
      g.entered.release();
      assert(g.resume.try_acquire_for(20s));
    }
    if (g.syncs==2 && g.fail_second) { errno=EIO; return -1; }
    return ::fsync(fd);
  }
};

// Hold the first sync so the writer must drain a known burst. Neither
// the empty queue nor the tail is allowed to wait for a full batch.
void burst(const Path& path,bool fail) {
  Gate gate;
  gate.fail_second=fail;
  gtrader::test::CounterArchiveIoV1 timing({&gate,nullptr,Gate::sync});
  CounterJournalV1 journal(manifest,1025,path,timing.io(),2);
  const auto e=notice('A');
  assert(journal.append(e,view,1));
  assert(gate.entered.try_acquire_for(20s));
  assert(timing.sync.active() && !timing.write.active());
  for (U i=2;i<=1024;++i) assert(journal.append(e,view,i));
  // The first row is syncing, not queued. Deny new risk at the exact
  // ordinary limit while two further in-flight rows can still be recorded.
  assert(!journal.can_admit());
  const auto denied=journal.last_admission_pressure().value();
  assert(denied.attempted==1024 && denied.queued==1023 && denied.limit==1023);
  assert(journal.append(e,view,1025) && journal.append(e,view,1026));
  assert(!journal.can_checkpoint(1) && journal.last_admission_pressure()->queued==1023);
  assert(!journal.progress().confirmed && !journal.cut().first_loss);
  gate.resume.release();
  const auto result=journal.finish();
  const auto& d=journal.diagnostic();
  assert(!timing.sync.active() && !timing.write.active());
  assert(timing.batches==gate.syncs && timing.sync.calls==gate.syncs && timing.batch_max_rows==512);
  assert(timing.synced_rows==journal.progress().confirmed && timing.write_bytes==std::filesystem::file_size(path));
  if (fail) {
    assert(result.status==Status::Unknown && !result.seal && journal.failed());
    assert(gate.syncs==2 && d.confirmed_through==1 && d.uncertain);
    assert(d.uncertain->first==2 && d.uncertain->last==513);
    assert(journal.progress().confirmed==1 && !journal.progress().verified);
  } else {
    assert(result.status==Status::Sealed && result.seal && !journal.failed());
    assert(gate.syncs==4 && d.confirmed_through==1026 && !d.uncertain);
    assert(journal.progress().confirmed==1026 && journal.progress().verified==1026);
  }
}

// Reproduce both denial depths from the mixed load with real ring sizes.
// One row is durable, the following complete burst is awaiting sync, and
// only the owner's pending rows consume the physical ring.
void native_boundary(const Path& path,U reserved,U over,bool fail) {
  constexpr U capacity=65536, burst=512, taken=1+burst;
  const U limit=capacity-reserved;
  Gate gate;
  gate.pause_second=true;
  gate.fail_second=fail;
  CounterJournalV1 journal(manifest,capacity,path,{&gate,nullptr,Gate::sync},reserved);
  const auto e=notice('A');
  assert(journal.append(e,view,1));
  assert(gate.entered.try_acquire_for(20s));
  for (U i=2;i<=taken;++i) assert(journal.append(e,view,i));
  gate.resume.release();
  assert(gate.entered.try_acquire_for(20s));
  const auto check=[&](U depth) {
    const auto sample=journal.monitor().value();
    const auto& x=sample.exposure;
    assert(!sample.fault && !sample.cut.first_loss && !x.rejected && !x.verified);
    assert(x.confirmed==1 && x.uncertain && x.uncertain->first==2 && x.uncertain->last==taken);
    assert(x.queued && x.queued->first==taken+1 && x.queued->last==sample.cut.attempted);
    assert(sample.outstanding()==burst+depth && sample.cut.attempted==taken+depth);
  };
  {
    HotPathIoScopeV1 hot;
    for (U i=1;i<limit;++i) assert(journal.append(e,view,taken+i));
    check(limit-1);
    assert(journal.can_admit() && journal.can_checkpoint(1) && !journal.can_checkpoint(2));
    assert(!journal.last_admission_pressure());
    assert(journal.append(e,view,taken+limit));
    check(limit);
    assert(!journal.can_admit() && journal.last_admission_pressure()->queued==limit);
    // Reports for already accepted orders still fit in the reserved space.
    for (U i=1;i<=over;++i) assert(journal.append(e,view,taken+limit+i));
    check(limit+over);
    assert(!journal.can_admit());
    for (U i=over+1;i<=reserved;++i) assert(journal.append(e,view,taken+limit+i));
    check(capacity);
    assert(!journal.can_checkpoint(1));
  }
  gate.resume.release();
  // Observe live admission before finish() independently closes the journal.
  const auto deadline=std::chrono::steady_clock::now()+30s;
  while (!journal.failed() && journal.progress().confirmed<taken+capacity &&
         std::chrono::steady_clock::now()<deadline)
    std::this_thread::sleep_for(1ms);
  assert(journal.failed()==fail && journal.can_admit()==!fail);
  if (!fail) assert(journal.progress().confirmed==taken+capacity);
  const auto result=journal.finish();
  const auto denied=journal.last_admission_pressure().value();
  assert(denied.attempted==taken+limit+over && denied.queued==limit+over && denied.limit==limit);
  assert(!journal.cut().first_loss && !journal.can_admit());
  const auto& d=journal.diagnostic();
  if (fail) {
    assert(result.status==Status::Unknown && !result.seal && journal.failed());
    assert(d.confirmed_through==1 && d.uncertain && d.uncertain->first==2 && d.uncertain->last==taken);
    const auto frozen=journal.monitor().value();
    assert(frozen.fault && frozen.outstanding()==burst+capacity && !frozen.exposure.verified);
    assert(frozen.exposure.queued && frozen.exposure.queued->first==taken+1 &&
           frozen.exposure.queued->last==taken+capacity);
  } else {
    assert(result.status==Status::Sealed && result.seal && !journal.failed());
    assert(d.confirmed_through==taken+capacity && !d.uncertain);
    assert(journal.progress().verified==taken+capacity && !journal.monitor().value().outstanding());
  }
}

// A sparse live tail must be confirmed without a second publish or stop.
// While sync is blocked the remaining burst must stay available to drain.
void sparse_tail(const Path& path) {
  Gate gate;
  gtrader::test::CounterArchiveIoV1 timing({&gate,nullptr,Gate::sync});
  CounterJournalV1 journal(manifest,8192,path,timing.io());
  const auto e=notice('A');
  assert(journal.append(e,view,1) && gate.entered.try_acquire_for(20s));
  for (U i=2;i<=1026;++i) assert(journal.append(e,view,i));
  assert(!journal.progress().confirmed);
  gate.resume.release();
  const auto deadline=std::chrono::steady_clock::now()+20s;
  while (journal.progress().confirmed<1026 && std::chrono::steady_clock::now()<deadline)
    std::this_thread::sleep_for(1ms);
  assert(journal.progress().confirmed==1026);
  assert(journal.finish().seal && gate.syncs==4 && timing.batch_max_rows==512);
  assert(journal.progress().verified==1026 && !journal.cut().first_loss);
}

struct Playback {
  std::vector<CounterEventV1> observed;
  bool apply(const EventEnvelopeV1& envelope,const CounterEventV1& e,BusinessClockV1 clock) {
    if (envelope.correlation_id!=e.order || envelope.causation_id!=U(e.action) ||
        clock.now_ns()!=(observed.empty() ? 1U : 123U)) return false;
    observed.push_back(e);
    return true;
  }
  Text compare(const CounterViewV1& expected) const {
    return expected==view ? Text{} : "view";
  }
};

void slow(const Path& path,bool overflow) {
  Gate gate;
  CounterJournalV1 journal(manifest,2,path,{&gate,nullptr,Gate::sync});
  auto a=notice('A'),b=notice('B');
  CounterEventV1 error{};
  error.action=CounterActionV1::Failure;
  error.origin=CounterOriginV1::Push;
  error.scope=a.scope;
  error.state=U(gtrader::execution_projection::MemoryRouteKindV1::CancelRequest);
  error.ticks=-37;
  std::ostringstream description;
  assert(journal.append(a,view,0));
  assert(gate.entered.try_acquire_for(20s));
  assert(!journal.failed() && !journal.progress().confirmed && journal.can_checkpoint(2));
  {
    HotPathIoScopeV1 hot;
    journal.warm_next();
    assert(journal.append(b,view,123));
    assert(journal.append(error,view,0));
    journal.warm_next();
    assert(!journal.can_checkpoint(1) && !journal.first_miss());
    assert(!journal.last_admission_pressure() && !journal.can_admit());
    assert(journal.finish().status==Status::Forbidden);
    if (overflow) {
      assert(!journal.append(a,view,123) && !journal.append(error,view,124));
      assert(journal.cut().attempted==5 && journal.cut().first_loss==4);
      gtrader::test::describe_counter_failure_v1(description,journal);
      assert(description.str().empty());
      const auto gap=journal.first_miss();
      assert(gap && gap->ordinal==4 && gap->segment==a.segment && gap->route==a.route &&
             gap->order==a.order && gap->action==a.action && gap->origin==a.origin &&
             gap->confirmed==0 && gap->queued==2);
    }
  }
  gtrader::test::describe_counter_failure_v1(description,journal);
  const auto output=description.str();
  assert(output.find("last_denied_at=3 last_denied_queued=2 last_denied_limit=2")!=std::string::npos);
  assert(output.find("native_confirmed=0 native_uncertain=1 native_queued=2")!=std::string::npos);
  if (overflow) {
    assert(output.find("native_rejected=2 native_first_loss=4 first_action=11 first_origin=2 "
                       "first_segment=7 first_route=8 first_order=902 first_seen_confirmed=0 "
                       "first_seen_queued=2")!=std::string::npos);
  } else {
    assert(output.find("native_rejected=0 native_first_loss=0")!=std::string::npos);
    assert(output.find("first_action=")==std::string::npos);
  }
  gate.resume.release();
  const auto result=journal.finish();
  const auto& d=journal.diagnostic();
  assert(!journal.append(a,view,125) && journal.finish().status==result.status);
  assert(d.confirmed_through==3 && !d.uncertain);
  const auto missed=journal.first_miss();
  assert(bool(missed)==overflow);
  if (missed) {
    assert(missed->ordinal==4 && missed->action==a.action && missed->queued==2 && !missed->confirmed);
    std::thread other([&] { assert(!journal.first_miss()); });
    other.join();
  }
  const auto progress=journal.progress();
  assert(progress.confirmed==3 && progress.verified==(overflow ? 0U : 3U));
  assert(journal.failed()==overflow && !journal.can_checkpoint(1));
  if (overflow) {
    assert(result.status==Status::Loss && !result.seal && d.first.field=="loss");
    assert(d.missing && d.missing->first==4 && d.missing->last==5);
    return;
  }
  assert(result.status==Status::Sealed && result.seal && !d.first && !d.missing);
  const auto seal=*result.seal;
  ArchiveDiagnosticV1 read;
  const auto source=Source::load(path,seal,Codec{},read);
  assert(source && source->matches_exact(manifest) && source->records().size()==3);
  const auto& records=source->records();
  assert(records[0].input==a && records[1].input==b && records[2].input==error);
  assert(records[0].input.execution!=records[1].input.execution);
  for (U n=1;n<=records.size();++n) {
    const auto& r=records[n-1];
    assert(r.ordinal==n && r.event.event_id==n && r.event.producer_sequence==n &&
           r.event.producer_id==manifest.scope.generation && r.expected==view &&
           r.source_ns==r.owner_ns && r.owner_ns==(n==1 ? 1U : 123U));
  }
  auto stale=manifest;
  ++stale.references;
  assert(!source->matches_exact(stale));
  OwnerReplayV1<CounterEventV1,CounterViewV1> replay(manifest,*source);
  Playback playback;
  replay.advance(playback,0);
  assert(playback.observed.size()==1 && playback.observed.front()==a);
  replay.advance(playback,122);
  assert(replay.complete() && !replay.difference() && playback.observed.size()==3);
  assert(playback.observed[1]==b && playback.observed[2]==error);

  // Exchange intact physical frames so their individual checksums still
  // pass. A shortened archive is a different, precisely located failure.
  std::string first(seal.file.length/3,'\0'),second(first);
  const auto rewrite=[&](const auto& x,const auto& y) {
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    assert(file.write(x.data(),x.size()).write(y.data(),y.size()));
  };
  {
    std::ifstream file(path,std::ios::binary);
    assert(file.read(first.data(),first.size()).read(second.data(),second.size()));
  }
  rewrite(second,first);
  assert(!Source::load(path,seal,Codec{},read));
  assert(read.first.ordinal==1 && read.first.field=="ordinal" && !read.missing);
  rewrite(first,second);
  assert(Source::load(path,seal,Codec{}));
  std::filesystem::resize_file(path,seal.file.length-1);
  assert(!Source::load(path,seal,Codec{},read));
  assert(read.first.field=="coverage" && read.missing &&
         read.missing->first==3 && read.missing->last==3);
}

struct Fault {
  bool partial;
  unsigned calls{};
  static ssize_t write(void* context,int fd,const std::uint8_t* p,std::size_t n) noexcept {
    auto& f=*static_cast<Fault*>(context);
    assert(!HotPathIoScopeV1::active());
    if (++f.calls==1 && f.partial) return ::write(fd,p,std::min<std::size_t>(n,9));
    errno=f.partial ? EIO : ENOSPC;
    return -1;
  }
};

void timeline() {
  using Io=gtrader::test::CounterArchiveIoV1;
  Io::Timing timing;
  timing.start_ns=100;timing.end_ns=110;
  assert(!timing.overlaps(90,100) && !timing.overlaps(110,111) && !timing.overlaps(104,104));
  assert(timing.overlaps(99,101) && timing.overlaps(109,123) && timing.overlaps(101,109));
  Io::QueuePeak peak;
  peak.observe(0,3,5,1);
  peak.observe(128,3,9,5);
  assert(peak.index==0 && peak.covered==128 && peak.through==5);
  peak.observe(256,4,14,9);
  peak.observe(384,0,15,13);
  assert(peak.index==256 && !peak.covered && !peak.through);
  peak.observe(512,1,17,16);
  peak.observe(640,0,18,18);
  assert(peak.covered==512 && peak.through==16 && peak.queued==4 && peak.confirmed==9);
}

void interrupted_write(const Path& path) {
  unsigned calls=0;
  const auto write=[](void* p,int fd,const std::uint8_t* bytes,std::size_t n) noexcept -> ssize_t {
    const auto turn=++*static_cast<unsigned*>(p);
    if (turn==1) { errno=EINTR;return -1; }
    return ::write(fd,bytes,turn==2 ? 9 : n);
  };
  gtrader::test::CounterArchiveIoV1 timing({&calls,write,nullptr});
  CounterJournalV1 journal(manifest,1,path,timing.io());
  assert(journal.append(notice('A'),view,10));
  const auto result=journal.finish();
  assert(result.seal && calls==3 && timing.batches==1 && timing.batch_max_rows==1);
  assert(timing.write.calls==3 && timing.write_bytes==result.seal->file.file_size);
  assert(timing.write.total==timing.write.peak && timing.write.end==1);
  assert(timing.write.end_ns-timing.write.start_ns>=timing.write.peak);
  assert(timing.sync.calls==1 && timing.synced_rows==1 && timing.sync.end==1);
}

void write_failure(const Path& path,bool partial) {
  Fault f{partial};
  gtrader::test::CounterArchiveIoV1 timing({&f,Fault::write,nullptr});
  CounterJournalV1 journal(manifest,1,path,timing.io());
  assert(journal.append(notice('A'),view,10));
  const auto deadline=std::chrono::steady_clock::now()+10s;
  while (!journal.failed() && std::chrono::steady_clock::now()<deadline) std::this_thread::yield();
  assert(journal.failed() && !journal.append(notice('B'),view,11));
  assert(!journal.progress().confirmed && !journal.progress().verified);
  const auto result=journal.finish();
  const auto& d=journal.diagnostic();
  assert(result.status==Status::Unknown && !result.seal && !d.confirmed_through && !journal.first_miss());
  assert(d.uncertain && d.uncertain->first==1 && d.uncertain->last==1 && !d.missing);
  assert(f.calls==(partial ? 2U : 1U) && std::filesystem::file_size(path)==(partial ? 9U : 0U));
  assert(timing.batches==1 && timing.write.calls==f.calls && timing.write_bytes==(partial?9U:0U));
  assert(!timing.sync.calls && !timing.synced_rows);
}

void invalid(const Path& path,bool regression) {
  CounterJournalV1 journal(manifest,4,path);
  auto event=notice('A');
  assert(journal.append(event,view,12));
  if (!regression) event.action=CounterActionV1(99);
  assert(!journal.append(event,view,regression ? 11 : 12));
  assert(!journal.append(notice('B'),view,13));
  auto result=journal.finish();
  assert(!result.seal && result.status==Status::Invalid && !journal.first_miss());
  auto first=journal.diagnostic().first;
  assert(first.ordinal==2 && first.field==(regression ? "owner_ns" : "payload"));
}

// Crash a separate writer process without a destructor or final seal.
// The pipe belongs to the independent observer, never to the archive.
struct Interrupt {
  int phase;
  unsigned writes{},syncs{};
  std::binary_semaphore reached{0},hold{0};
  void stop() {
    reached.release();
    assert(hold.try_acquire_for(20s));
  }
  static ssize_t write(void* context,int fd,const std::uint8_t* data,std::size_t n) noexcept {
    auto& x=*static_cast<Interrupt*>(context);
    if (++x.writes==2 && !x.phase) {
      assert(n>9 && ::write(fd,data,9)==9);
      x.stop();
    }
    return ::write(fd,data,n);
  }
  static int sync(void* context,int fd) noexcept {
    auto& x=*static_cast<Interrupt*>(context);
    if (++x.syncs==2) {
      if (x.phase==2) assert(::fsync(fd)==0);
      x.stop();
    }
    return ::fsync(fd);
  }
};

void crash(const Path& file,int phase) {
  int pins[2];
  assert(::pipe(pins)==0);
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) {
    ::close(pins[0]);
    ::alarm(25);
    Interrupt fault{phase};
    CounterJournalV1 journal(manifest,2,file,{&fault,Interrupt::write,Interrupt::sync});
    assert(journal.append(notice('A'),view,1));
    while (!journal.progress().confirmed) std::this_thread::yield();
    assert(journal.append(notice('B'),view,2));
    assert(fault.reached.try_acquire_for(10s));
    assert(journal.append(notice('C'),view,3) && journal.append(notice('D'),view,4));
    assert(!journal.append(notice('E'),view,5));
    const auto sample=journal.monitor().value();
    assert(sample.fault && sample.outstanding()==4);
    const auto x=sample.exposure;
    const U state[]{x.confirmed,x.verified,x.uncertain->first,x.uncertain->last,
                    x.queued->first,x.queued->last,x.rejected->first,x.rejected->last};
    assert(::write(pins[1],state,sizeof(state))==ssize_t(sizeof(state)));
    ::kill(::getpid(),SIGKILL);
    ::_exit(1);
  }
  ::close(pins[1]);
  int status{};
  assert(::waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  std::array<U,8> bounds;
  assert(::read(pins[0],bounds.data(),sizeof(bounds))==ssize_t(sizeof(bounds)));
  ::close(pins[0]);
  assert((bounds==std::array<U,8>{1,0,2,2,3,4,5,5}));
  const auto observed=verified_file_cut_v1(file).value();
  // A full second frame may be readable even before sync. Never treat
  // a checksum of surviving bytes as independent confirmation of the cut.
  ReplaySealV1 attempted{manifest,{manifest.scope,5,5},observed};
  assert(!Source::load(file,attempted,Codec{}));
  attempted.cut.first_loss=0;
  assert(!Source::load(file,attempted,Codec{}));
  const auto length=observed.length;
  assert(length && (phase ? length%2==0 : length>9));
}

void wrong_thread(const Path& path) {
  CounterJournalV1 journal(manifest,2,path);
  assert(journal.append(notice('A'),view,12));
  std::thread other([&] { assert(!journal.append(notice('B'),view,13)); });
  other.join();
  assert(journal.cut().first_loss && journal.cut().attempted==1 && !journal.first_miss());
  auto result=journal.finish();
  assert(!result.seal && result.status==Status::Loss);
}
// The owner cut, queue depth and writer cursor describe disjoint ranges.
// Enumerate boundary combinations without relying on filesystem timing.
void exposure_matrix() {
  using Worker=AsyncArchiveWorkerV1;
  using Exposure=ArchiveExposureV1;
  auto range=[](const std::optional<Exposure::Range>& value,U first,U last) {
    if (first>last) assert(!value);
    else assert(value && value->first==first && value->last==last);
  };
  for (U attempted=0;attempted<=8;++attempted)
    for (U loss=0;loss<=attempted+1;++loss)
      for (U pending=0;pending<=attempted+1;++pending)
        for (U confirmed=0;confirmed<=attempted+1;++confirmed)
          for (auto state:{Worker::State::Starting,Worker::State::Running,
                           Worker::State::Failed,Worker::State::Drained})
            for (U verified:{U(0),U(1),confirmed}) {
              const auto sample=Exposure::observe({manifest.scope,attempted,loss},
                                                   {state,confirmed,verified},pending);
              const U accepted=loss ? loss-1 : attempted;
              const bool valid=loss<=attempted && pending<=accepted &&
                  confirmed<=accepted-pending &&
                  (state!=Worker::State::Starting || !confirmed) &&
                  (state==Worker::State::Drained ?
                    verified==confirmed && confirmed==attempted : verified==0);
              assert(bool(sample)==valid);
              if (!sample) continue;
              assert(sample->confirmed==confirmed && sample->verified==verified);
              // Empty ranges use first > last, including when the cut is zero.
              const U taken=accepted-pending;
              range(sample->uncertain,confirmed+1,taken);
              range(sample->queued,taken+1,accepted);
              range(sample->rejected,loss ? loss : attempted+1,attempted);
            }
  // At the maximum ordinal, form successors only for nonempty ranges.
  constexpr U top=UINT64_MAX;
  auto final=Exposure::observe({manifest.scope,top,0},{Worker::State::Drained,top,top},0);
  assert(final && final->verified==top && !final->uncertain && !final->queued && !final->rejected);
  auto lost=Exposure::observe({manifest.scope,top,top},{Worker::State::Failed,top-2,0},1);
  assert(lost && !lost->uncertain);
  range(lost->queued,top-1,top-1);
  range(lost->rejected,top,top);
  auto inflight=Exposure::observe({manifest.scope,top,0},{Worker::State::Running,top-1,0},0);
  assert(inflight && !inflight->queued && !inflight->rejected);
  range(inflight->uncertain,top,top);
  auto bad=manifest.scope;
  bad.tenant=0;
  assert(!Exposure::observe({bad,0,0},{Worker::State::Starting,0,0},0));
}

}

int main() {
  char tmp[]="/tmp/counter-journal-XXXXXX";
  assert(mkdtemp(tmp));
  const Path root(tmp);
  codec();
  for (int phase=0;phase<3;++phase) crash(root/("crash"+std::to_string(phase)),phase);
  assert(std::filesystem::file_size(root/"crash1")==std::filesystem::file_size(root/"crash2"));
  assert(std::filesystem::file_size(root/"crash0")==std::filesystem::file_size(root/"crash1")/2+9);
  exposure_matrix();
  using Worker=AsyncArchiveWorkerV1;
  assert(!ArchiveExposureV1::observe({manifest.scope,3,2},{Worker::State::Running,2,0},0));
  assert(!ArchiveExposureV1::observe({manifest.scope,3,0},{Worker::State::Drained,2,2},0));
  // Empty always ends the current batch. Coalescing is only eligible
  // on the subsequent poll, after confirmation, with no significant backlog.
  using gtrader::runtime::detail::archive_wait_v1;
  static_assert(archive_wait_v1(0us,0,true)==0us);
  static_assert(archive_wait_v1(0us,64,false)==0us);
  static_assert(archive_wait_v1(0us,63,false)==2ms);
  static_assert(archive_wait_v1(550us,63,false)==1450us);
  static_assert(archive_wait_v1(2ms,0,false)==0us);
  static_assert(archive_wait_v1(200ms,1,false)==0us);
  for (bool fail : {false,true}) {
    native_boundary(root/"joint-pressure",12800,2,fail);
    std::filesystem::remove(root/"joint-pressure");
    native_boundary(root/"mixed-pressure",100,3,fail);
    std::filesystem::remove(root/"mixed-pressure");
  }
  sparse_tail(root/"sparse");
  burst(root/"burst",false);
  burst(root/"uncertain",true);
  slow(root/"slow",false);
  slow(root/"overflow",true);
  write_failure(root/"short",true);
  write_failure(root/"full",false);
  interrupted_write(root/"interrupted");
  timeline();
  invalid(root/"clock",true);
  invalid(root/"enum",false);
  wrong_thread(root/"wrong-owner");
  std::filesystem::remove_all(root);
}
