#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/replay_join_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include <gtrader/runtime/replay_snapshot_v1.hpp>

#include <array>
#include <cassert>
#include <cstdlib>
#include <stdexcept>
#include <unistd.h>

namespace {
using namespace gtrader::runtime;
using U=std::uint64_t;
constexpr ReplayManifestV1 scenario{{1,7,42,3},5,1,101,102,103,104,0};

struct Codec {
  static constexpr U domain=5,schema=1,width=2;
  std::array<U,width> encode(U lots,U position) const { return {lots,position}; }
  bool decode(std::span<const U> words,U& lots,U& position) const {
    if (words.size()!=width) return false;
    lots=words[0];
    position=words[1];
    return true;
  }
};

struct BrokenCodec : Codec {
  BrokenCodec()=default;
  BrokenCodec(BrokenCodec&&) { throw std::runtime_error("codec move"); }
  BrokenCodec(const BrokenCodec&) { throw std::runtime_error("codec copy"); }
};

struct Book {
  using State=U;
  U position{};
  static inline unsigned opened{},posted{},repeated{};
  Book(ReplayManifestV1,U initial):position(initial) { ++opened; }
  State state() const { return position; }
  bool apply(EventEnvelopeV1,U lots,BusinessClockV1) {
    ++posted;
    position+=lots;
    return true;
  }
  bool duplicate(EventEnvelopeV1,U,BusinessClockV1) { ++repeated; return true; }
  std::string_view compare(U expected) const { return expected==position ? "" : "position"; }
};
using Player=OwnerReplayV1<U,U>;
using Session=ReplaySnapshotSessionV1<U,U,Book>;

// Two partitions may share event numbers and timestamps. The second
// partition consumes the first fill as its explicit cause.
void joined_archives() {
  using Source=ReplaySourceV1<U,U>;
  using Join=ReplayJoinV1<U,U>;
  auto other=scenario;
  other.scope.partition=8;
  other.scope.generation=73;
  ++other.seed;
  const EventEnvelopeV1 first{4,1,7,9,1,80,0},second{4,1,8,10,1,80,4};
  const ReplayDeliveryV1 parent{identity_of(first),scenario.scope.generation,1};
  const ReplayDeliveryV1 child{identity_of(second),other.scope.generation,1};
  std::array turns{ReplayJoinTurnV1{1,parent},ReplayJoinTurnV1{2,child,parent}};
  auto capture=[](ReplayManifestV1 recorded,EventEnvelopeV1 fill,U lots,U total) {
    char tmp[]="/tmp/gt-replay-partition-XXXXXX";
    assert(::mkdtemp(tmp));
    const auto path=std::filesystem::path(tmp)/"fills.goa";
    OwnerRecorderV1<U,U> recorder(recorded.scope,1);
    assert(recorder.record(fill,98,100,lots,total));
    std::atomic<bool> stopped{true};
    ArchiveResultV1 result;
    std::thread worker([&] {
      result=archive_owner_v1(path,recorded,recorder,stopped,Codec{});
    });
    worker.join();
    assert(result.seal);
    ArchiveDiagnosticV1 diagnostic;
    auto source=Source::load(path,*result.seal,Codec{},diagnostic);
    assert(source && !diagnostic.first && !diagnostic.missing);
    std::filesystem::resize_file(path,result.seal->file.length-1);
    assert(!Source::load(path,*result.seal,Codec{},diagnostic));
    assert(diagnostic.first.ordinal==1 && diagnostic.first.field=="coverage" &&
           diagnostic.missing && diagnostic.missing->first==1 && diagnostic.missing->last==1);
    std::filesystem::remove_all(tmp);
    return std::move(*source);
  };
  const std::array requested{scenario,other};
  std::array sources{capture(scenario,first,4,4),capture(other,second,2,6)};
  Join good(requested,sources,turns);
  const auto reject=[&](const auto& pins,const auto& inputs,std::string_view field) {
    Join bad(pins,inputs,turns);
    Book untouched(scenario,0);
    Book::posted=Book::repeated=0;
    assert(!bad.step(untouched) && !bad.complete() && bad.difference().field==field);
    assert(!Book::posted && !Book::repeated);
  };
  auto changed=requested;
  ++changed[1].seed;
  reject(changed,sources,"manifest");
  reject(requested,std::span{sources}.first(1),"partitions");
  ++turns[1].cause->generation;
  reject(requested,sources,"cause_identity");
  turns[1].cause=parent;
  other.experiment=true;
  std::array mixed{std::move(sources.front()),capture(other,second,2,6)};
  reject(requested,mixed,"manifest");
  reject(std::array{scenario,other},mixed,"manifest");
  // A successful join owns its checked inputs, even after moving a source.
  Book book(scenario,0);
  assert(good.step(book) && book.position==4);
  assert(good.step(book) && book.position==6 && good.complete());
}

void exercise(ReplayManifestV1 recorded,ReplayManifestV1 requested,bool accept) {
  char tmp[]="/tmp/gt-replay-source-XXXXXX";
  assert(::mkdtemp(tmp));
  const auto path=std::filesystem::path(tmp)/"fills.goa";
  OwnerRecorderV1<U,U> recorder(recorded.scope,2);
  const EventEnvelopeV1 fill{4,1,7,9,1,80,81};
  assert(recorder.record(fill,98,100,4,4));
  assert(recorder.record(fill,98,105,4,4));
  std::atomic<bool> stopped{true};
  ArchiveResultV1 result;
  std::thread worker([&] {
    result=archive_owner_v1(path,recorded,recorder,stopped,Codec{});
  });
  worker.join();
  assert(result.status==ArchiveStatusV1::Sealed && result.seal);
  auto source=ReplaySourceV1<U,U>::load(path,*result.seal,Codec{});
  assert(source && source->manifest()==recorded);
  if (accept) {
    BrokenCodec broken;
    assert((!ReplaySourceV1<U,U>::load(path,*result.seal,std::move(broken))));
    assert((!ReplaySourceV1<U,U>::load(path,*result.seal,broken)));
  }
  // Changing the caller's receipt after loading must not relabel the run.
  result.seal->manifest=requested;
  std::filesystem::remove_all(tmp);

  Book book(requested,0);
  Book::opened=Book::posted=Book::repeated=0;
  Player player(requested,*source);
  Session session(requested,0,*source);
  if (!accept) {
    assert(!player.step(book) && !player.complete() && !Book::posted);
    assert(!session.step() && !session.state() && !session.snapshot());
    assert(player.difference().ordinal==1 && player.difference().field=="manifest");
    assert(session.difference().ordinal==1 && session.difference().field=="manifest");
    assert(!Book::opened && !Book::posted && !Book::repeated);
    return;
  }
  player.advance(book,5);
  assert(player.complete() && book.position==4 && Book::posted==1 && Book::repeated==1);
  assert(session.step());
  const auto saved=session.snapshot();
  Session continued(requested,0,*source);
  assert(saved && continued.resume_after(1,*saved));
  assert(continued.step() && continued.complete() && continued.state()==4);
  assert(Book::posted==2 && Book::repeated==2);

  // Even identical detached rows cannot issue a verified source snapshot.
  Session detached(requested,0,result.seal->cut,source->records());
  assert(detached.step());
  const auto raw=detached.snapshot();
  Session exact(requested,0,*source);
  assert(raw && !exact.resume_after(1,*raw));
  assert(!exact.step() && !exact.snapshot() && !exact.state());
  assert(Book::posted==3 && Book::repeated==2);
}
}

int main() {
  joined_archives();
  exercise(scenario,scenario,true);
  auto injected=scenario;
  injected.experiment=true;
  exercise(injected,scenario,false);
  exercise(injected,injected,false);
  exercise(scenario,injected,false);
  auto other=scenario;
  ++other.scope.generation;
  exercise(scenario,other,false);
  for (auto field:{&ReplayManifestV1::code,&ReplayManifestV1::configuration,
                   &ReplayManifestV1::initial,&ReplayManifestV1::references,
                   &ReplayManifestV1::seed,&ReplayManifestV1::domain,&ReplayManifestV1::schema}) {
    auto requested=scenario;
    ++(requested.*field);
    exercise(scenario,requested,false);
  }
}
