#include "../applications/ems/src/gro2_packed_history_v1.hpp"
#include "../applications/ems/src/gro2_quorum_head_v1.hpp"
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/simulated_etcd_gateway_txn_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/random.h>

namespace {
namespace ems=gtrader::ems;
namespace runtime=gtrader::runtime;
using Head=ems::detail::Gro2QuorumHeadV1;
using Change=Head::Change;
using Digest=Head::Digest;
using Image=Head::Image;
using Word=Head::Word;
using Op=runtime::QuorumTxnOpV1;
using Reply=runtime::QuorumTxnReplyV1;
constexpr Word cluster_id=31245;
constexpr Word frame_size=ems::Gro2FrameV1{}.size();
constexpr ems::Gro2QuorumConfigV1 config{cluster_id,32379,{0x72,0x14}};
constexpr Digest root{0x57,0x34,0xc2};

Digest sha(std::span<const std::uint8_t> bytes) {
  Digest digest{};
  assert(runtime::plugin_sha256_bytes_v1(bytes,digest));
  return digest;
}

ems::Gro2FrameV1 ready() {
  ems::Gro2RecordV1 record;
  for (std::size_t i=0;i<46;++i) record.fields[i]=i+1;
  record.fields[11]=1;
  record.fields[26]=0;
  const auto encoded=ems::encode_gro2(record);
  assert(encoded);
  return *encoded;
}

// Encode the same nested G2C1 and G2H1 records as the durable local witness.
// All alternate generations and tips have valid, independently recomputed hashes.
Image image(Word generation,Word base,std::span<const std::uint8_t> active={},
            std::uint8_t tip=0x31) {
  Image result{'G','2','H','1'};
  const auto put=[&](std::size_t at,Word value) {
    for (int shift=56;shift>=0;shift-=8)
      result[at++]=static_cast<std::uint8_t>(value>>shift);
  };
  std::copy(root.begin(),root.end(),result.begin()+8);
  put(40,generation);
  result[48]=tip;
  result[80]='G';
  result[81]='2';
  result[82]='C';
  result[83]='1';
  put(88,12);
  put(96,50+generation);
  put(104,base);
  put(112,12);
  put(120,60+generation);
  put(128,active.size());
  if (!active.empty()) {
    const auto digest=sha(active);
    std::copy(digest.begin(),digest.end(),result.begin()+136);
  }
  const auto cut=sha(std::span(result).subspan<80,88>());
  std::copy(cut.begin(),cut.end(),result.begin()+168);
  const auto digest=sha(std::span(result).first<200>());
  std::copy(digest.begin(),digest.end(),result.begin()+200);
  return result;
}

struct History {
  const ems::Gro2FrameV1 frame=ready();
  const Image genesis=image(0,frame_size);
  const Image appended=image(0,frame_size,frame);
  const Image rotated=image(1,2*frame_size,{},0x32);
};

enum class Fault {
  None,NoQuorum,WrongCluster,OldRevision,MissingResult,LostWrite,ThrowAfterWrite
};

// Every head gets its own transport but operates on one shared authority.
// Distinguish a request that never reached quorum from a committed Put whose
// response is lost. The durable state of those two failures is different.
enum class RangeFault {
  None,Unavailable,Partial,CountMismatch,WrongCluster,OldRevision,
  WrongKey,WrongVersion,WrongCreation,WrongModification,WrongToken,WrongProof,MissingHead,Throw
};
enum class Delay { None,Review,Write };
struct Authority {
  ems::Gro2QuorumConfigV1 policy{config};
  std::unique_ptr<Head::Transport> store=std::make_unique<runtime::InMemoryQuorumTxnStoreV1>(cluster_id);
  Fault fault{};
  std::size_t calls{},writes{};
  RangeFault range_fault{};
  Delay delay{};
  std::optional<runtime::QuorumTxnRequestV1> held;

  // Deliver the original request exactly once, without involving its caller.
  Reply deliver() {
    assert(held);
    const auto posted=store->transact(*held);
    held.reset();
    delay=Delay::None;
    assert(posted);
    if (posted->succeeded) ++writes;
    return *posted;
  }
};
class Proxy final : public Head::Transport {
  Authority& authority_;
public:
  explicit Proxy(Authority& authority):authority_(authority) {}
  std::optional<Reply> transact(const runtime::QuorumTxnRequestV1& request) override {
    auto& a=authority_;
    ++a.calls;
    if (a.fault==Fault::NoQuorum) return std::nullopt;
    if (a.delay!=Delay::None && !a.held) {
      assert(!request.success.empty() && request.success[0].kind==Op::Kind::Put);
      if (a.delay==Delay::Review)
        assert(request.success.size()==1 && request.success[0].key.ends_with("/review"));
      a.held=request;
      return std::nullopt;
    }
    auto reply=a.store->transact(request);
    assert(reply);
    if (a.delay==Delay::Review) {
      // The prior writer has already exited. Its request reaches quorum
      // after the successor's read, before the successor can submit its CAS.
      assert(reply->succeeded && request.success.size()==1 &&
             request.success[0].kind==Op::Kind::Get);
      const auto posted=a.deliver();
      assert(posted.succeeded && posted.revision>reply->revision);
    }
    const auto& operations=reply->succeeded ? request.success : request.failure;
    const bool wrote=std::any_of(operations.begin(),operations.end(),
        [](const auto& op) { return op.kind==Op::Kind::Put; });
    if (wrote) ++a.writes;
    const auto fault=a.fault;
    if ((fault==Fault::LostWrite || fault==Fault::ThrowAfterWrite) && !wrote)
      return reply;
    a.fault=Fault::None;
    switch (fault) {
      case Fault::None: break;
      case Fault::NoQuorum: assert(false); break;
      case Fault::WrongCluster: ++reply->cluster_id; break;
      case Fault::OldRevision:
        assert(reply->revision>1);
        --reply->revision;
        break;
      case Fault::MissingResult:
        assert(!reply->results.empty());
        reply->results.pop_back();
        break;
      case Fault::LostWrite: return std::nullopt;
      case Fault::ThrowAfterWrite: throw std::runtime_error("lost transaction response");
    }
    return reply;
  }
  std::optional<runtime::QuorumRangeReplyV1> range(
      const runtime::QuorumRangeRequestV1& request) override {
    ++authority_.calls;
    if (authority_.fault==Fault::NoQuorum) return std::nullopt;
    assert(request.revision==0 && request.limit==2 &&
           request.end==request.begin+"/fault"+'\0');
    auto reply=authority_.store->range(request);
    assert(reply && !reply->records.empty());
    auto& row=reply->records.front();
    switch (authority_.range_fault) {
      case RangeFault::None: break;
      case RangeFault::Unavailable: return std::nullopt;
      case RangeFault::Partial: reply->more=true; break;
      case RangeFault::CountMismatch: ++reply->count; break;
      case RangeFault::WrongCluster: ++reply->cluster_id; break;
      case RangeFault::OldRevision: --reply->revision; break;
      case RangeFault::WrongKey: row.key+="/other"; break;
      case RangeFault::WrongVersion: ++row.version; break;
      case RangeFault::WrongCreation: ++row.create_revision; break;
      case RangeFault::WrongModification: ++row.mod_revision; break;
      case RangeFault::WrongToken: row.value.at(4+Head::Image{}.size())^=1; break;
      case RangeFault::WrongProof:
        assert(row.value.size()==4+Head::Image{}.size()+2*Digest{}.size());
        row.value.back()^=1;
        break;
      case RangeFault::MissingHead: reply->records.clear(); break;
      case RangeFault::Throw: throw std::runtime_error("lost range response");
    }
    return reply;
  }
};

Head head(Authority& authority) {
  return Head(authority.policy,root,std::make_unique<Proxy>(authority));
}

Word provision(Authority& authority,const History& h) {
  auto creator=head(authority);
  const auto creation=creator.create(h.genesis);
  assert(creation && authority.writes==1);
  return creation;
}

void rejected(Authority& authority,Word creation,const Image& expected) {
  const auto before=authority.writes;
  auto candidate=head(authority);
  assert(!candidate.open(creation,expected,true) && !candidate.current());
  assert(authority.writes==before);
}

void invalid_initialization(const History& h) {
  Authority a;
  assert(!head(a).create(h.appended));
  assert(!head(a).create(h.rotated));
  auto malformed=h.genesis;
  malformed.back()^=1;
  assert(!head(a).create(malformed));
  malformed=h.genesis;
  malformed[168]^=1;
  const auto outer=sha(std::span(malformed).first<200>());
  std::copy(outer.begin(),outer.end(),malformed.begin()+200);
  assert(!head(a).create(malformed));
  a.fault=Fault::WrongCluster;
  auto bad=head(a);
  assert(!bad.create(h.genesis) && a.writes==0 && a.fault==Fault::None);
  assert(!bad.create(h.genesis) && a.writes==0);
  const auto creation=provision(a,h);
  auto wrong=head(a);
  assert(!wrong.open(creation+1,h.genesis,true));
  assert(!wrong.open(creation,h.genesis,true) && a.writes==1);
}

void blocked_write(const History& h) {
  Authority a;
  const auto creation=provision(a,h);
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true));
  const auto writes=a.writes;
  a.fault=Fault::NoQuorum;
  assert(!writer.prepare(Change::Append,h.frame));
  a.fault=Fault::None;
  assert(!writer.current() && !writer.prepare(Change::Append,h.frame) && a.writes==writes);
  auto next=head(a);
  assert(next.open(creation,h.genesis,true) && next.current());
  auto invalid=h.frame;
  invalid.back()^=1;
  const auto before=a.writes;
  assert(!next.prepare(Change::Append,invalid) && a.writes==before);
}

void invalid_transition(const History& h) {
  auto different=h.frame;
  different[20]^=1;
  for (const auto& invalid:{h.genesis,h.rotated,image(0,2*frame_size,h.frame),
                           image(0,frame_size,different),
                           image(0,frame_size,h.frame,0x61)}) {
    Authority a;
    const auto creation=provision(a,h);
    auto writer=head(a);
    assert(writer.open(creation,h.genesis,true));
    assert(writer.prepare(Change::Append,h.frame));
    const auto before=a.writes;
    assert(!writer.commit(Change::Append,h.genesis,invalid));
    assert(!writer.commit(Change::Append,h.genesis,h.appended) && a.writes==before);
    rejected(a,creation,h.genesis);
  }
}

void provisioning_and_replay(const History& h) {
  Authority a;
  const auto creation=provision(a,h);
  assert(!head(a).create(h.genesis) && a.writes==1);
  rejected(a,creation+1,h.genesis);
  rejected(a,creation,image(0,frame_size,{},0x63));
  rejected(a,creation,h.appended);

  auto old=head(a);
  assert(old.open(creation,h.genesis,true) && old.current());
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true) && writer.current());
  const auto writes=a.writes;
  assert(!old.prepare(Change::Append,h.frame) && !old.current() && a.writes==writes);
  assert(writer.prepare(Change::Append,h.frame));
  rejected(a,creation,h.genesis);
  rejected(a,creation,h.appended);
  assert(writer.commit(Change::Append,h.genesis,h.appended) && writer.current());
  rejected(a,creation,h.genesis);
  assert(writer.prepare(Change::Rotate,{}));
  rejected(a,creation,h.appended);
  assert(writer.commit(Change::Rotate,h.appended,h.rotated) && writer.current());
  rejected(a,creation,h.genesis);
  rejected(a,creation,h.appended);
  const auto committed=a.writes;
  auto audit=head(a);
  assert(audit.open(creation,h.rotated,false) && audit.current());
  assert(!audit.prepare(Change::Append,h.frame) && a.writes==committed);
  assert(writer.current());
  auto replacement=head(a);
  assert(replacement.open(creation,h.rotated,true) && replacement.current());
  assert(!writer.current());
}

void fault_during_prepare(const History& h) {
  Authority a;
  const auto creation=provision(a,h);
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true));
  assert(!head(a).fault(creation+1) && writer.current());
  auto other=root;
  other.back()^=1;
  Head unrelated(config,other,std::make_unique<Proxy>(a));
  assert(!unrelated.fault(creation) && writer.current());
  a.fault=Fault::WrongCluster;
  assert(!head(a).fault(creation) && writer.current());
  assert(writer.prepare(Change::Append,h.frame));
  // A separately committed veto wins even if local persistence has
  // completed. An old prepared writer must not overwrite that veto.
  assert(head(a).fault(creation));
  const auto writes=a.writes;
  assert(!writer.commit(Change::Append,h.genesis,h.appended));
  assert(!writer.current() && a.writes==writes);
  rejected(a,creation,h.genesis);
  rejected(a,creation,h.appended);
  assert(!head(a).create(h.genesis) && a.writes==writes);
}

void configure(Authority& a,ems::Gro2QuorumConfigV1 policy,bool loopback) {
  a.policy=policy;
  if (!loopback) return;
  // Each race has a fresh namespace. Use the same endpoint settings as
  // Gro2QuorumHeadV1::loopback, with the delay injected above transport.
  assert(::getentropy(a.policy.nonce.data(),a.policy.nonce.size())==0 && Head::valid(a.policy));
  runtime::EtcdGatewayConfigV1 gateway{};
  gateway.endpoint="http://127.0.0.1:"+std::to_string(policy.port);
  gateway.allow_insecure_loopback=true;
  gateway.reuse_loopback_connection=true;
  gateway.timeout_ms=1000;
  a.store=std::make_unique<runtime::EtcdGatewayTxnTransportV1>(std::move(gateway));
}

void reserved_append(const History& h,ems::Gro2QuorumConfigV1 policy,bool loopback) {
  using Reserved=ems::detail::Gro2ReservedAppendV1;
  for (const std::string_view scenario:{"complete","wrong-local","lost","late","fault","no-read",
                                       "stale","wrong-frame","crash","bad-proof","lost-after-proof"}) {
    Authority a;
    configure(a,policy,loopback);
    const auto fresh=[&] { return Reserved(a.policy,root,std::make_unique<Proxy>(a)); };
    const auto creation=fresh().create(h.genesis);
    auto writer=fresh();
    assert(creation && writer.open(creation,h.genesis,{},true));
    assert(!head(a).open(creation,h.genesis,true));
    const auto before=a.writes;
    if (scenario=="late") {
      a.delay=Delay::Write;
      assert(!writer.reserve(h.genesis,h.frame,h.appended));
      auto replacement=fresh();
      assert(replacement.open(creation,h.genesis,{},true));
      assert(!a.deliver().succeeded && replacement.current());
      continue;
    }
    if (scenario=="stale") {
      assert(fresh().open(creation,h.genesis,{},true));
      assert(!writer.reserve(h.genesis,h.frame,h.appended));
      continue;
    }
    if (scenario=="wrong-frame") {
      auto bad=h.frame;
      bad.back()^=1;
      assert(!writer.reserve(h.genesis,bad,h.appended) && a.writes==before);
      continue;
    }
    if (scenario=="lost") a.fault=Fault::LostWrite;
    const bool reserved=writer.reserve(h.genesis,h.frame,h.appended);
    assert(reserved==(scenario!="lost") && a.writes==before+1);
    assert(!writer.current() && !fresh().open(creation,h.genesis,{},true) &&
           !fresh().open(creation,h.appended,{},true) &&
           !fresh().open(creation,h.appended,Digest{1},false));
    if (scenario=="crash") continue;
    if (scenario=="fault") assert(fresh().fault(creation));
    if (scenario=="no-read") a.fault=Fault::NoQuorum;
    const auto proof=writer.release(scenario=="wrong-local" ? h.genesis : h.appended);
    if (scenario!="complete" && scenario!="bad-proof" && scenario!="lost-after-proof") {
      assert(!proof && !writer.release(h.appended));
      continue;
    }
    assert(proof && *proof!=Digest{} && !writer.current());
    auto damaged=*proof;
    damaged.back()^=1;
    assert(!fresh().open(creation,h.appended,damaged,true));
    if (scenario=="bad-proof") {
      assert(!writer.confirm(damaged) && !writer.confirm(*proof));
      continue;
    }
    if (scenario=="lost-after-proof") {
      a.fault=Fault::NoQuorum;
      assert(!writer.confirm(*proof));
      a.fault=Fault::None;
    } else assert(writer.confirm(*proof) && writer.current());
    assert(a.writes==before+1);
    assert(!fresh().open(creation,h.genesis,*proof,false));
    auto next=fresh();
    assert(next.open(creation,h.appended,*proof,true) && !writer.current());
    auto both=std::vector<std::uint8_t>(h.frame.begin(),h.frame.end());
    both.insert(both.end(),h.frame.begin(),h.frame.end());
    const auto second=image(0,frame_size,both);
    assert(next.reserve(h.appended,both,second));
    assert(!fresh().open(creation,second,*proof,false));
    const auto updated=next.release(second);
    assert(updated && *updated!=*proof && next.confirm(*updated));
    assert(!fresh().open(creation,h.appended,*proof,true) &&
           fresh().open(creation,second,*updated,false));
    // The next file identity cannot be predicted before sealing. Keep
    // both CAS barriers, with no grant while the rotating head is pending.
    const auto successor=image(1,3*frame_size,{},0x32);
    assert(next.prepare_rotation(second) && !next.current() &&
           !fresh().open(creation,second,*updated,true) &&
           !fresh().open(creation,successor,{},true));
    if (scenario=="lost-after-proof") {
      a.fault=Fault::LostWrite;
      assert(!next.commit_rotation(second,successor) && !next.current());
    } else assert(next.commit_rotation(second,successor) && next.current());
    assert(!fresh().open(creation,successor,*updated,true));
    auto rotated=fresh();
    assert(rotated.open(creation,successor,{},true));
    const auto after=image(1,3*frame_size,h.frame,0x32);
    assert(rotated.reserve(successor,h.frame,after));
    const auto post=rotated.release(after);
    assert(post && rotated.confirm(*post) && !fresh().open(creation,second,*updated,true) &&
           fresh().open(creation,after,*post,false));
  }
}

// The lab runs the writer and recovery verifier as separate executables.
// These files model byte persistence only. They are not route manifests.
struct LabFile {
  int fd;
  LabFile(const std::string& path,bool create)
      :fd(::open(path.c_str(),O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK|
                 (create ? O_RDWR|O_CREAT|O_EXCL : O_RDONLY),0600)) {
    struct stat info{};
    assert(fd>=0 && ::fstat(fd,&info)==0 && S_ISREG(info.st_mode) && info.st_nlink==1);
  }
  LabFile(const LabFile&)=delete;
  ~LabFile() { assert(::close(fd)==0); }
  void read(std::span<std::uint8_t> out) {
    struct stat info{};
    assert(::fstat(fd,&info)==0 && info.st_size==static_cast<off_t>(out.size()) &&
           runtime::journal_read_exact_v1(fd,0,out.data(),out.size()));
  }
  void sync(std::span<const std::uint8_t> data,bool append=false) {
    assert(::lseek(fd,0,append ? SEEK_END : SEEK_SET)>=0 &&
           runtime::journal_write_exact_v1(fd,data.data(),data.size()) && ::fsync(fd)==0);
  }
};

void reservation_disk(ems::Gro2QuorumConfigV1 policy,bool create) {
  using Reserved=ems::detail::Gro2ReservedAppendV1;
  const History h;
  for (const std::string_view point:{"intent","wal","cut","witness","release","torn","receipt","done"}) {
    const auto base="reserved-"+std::string(point)+"-";
    LabFile pin(base+"pin",create),wal(base+"wal",create),cut(base+"cut",create),
        witness(base+"witness",create),proof(base+"proof",create);
    Authority a;
    configure(a,policy,true);
    std::array<std::uint8_t,40> binding{};
    const auto fresh=[&] { return Reserved(a.policy,root,std::make_unique<Proxy>(a)); };
    Digest observed{};
    Image retained{};
    if (!create) {
      pin.read(binding);
      std::copy_n(binding.begin(),32,a.policy.nonce.begin());
      Word id{};
      for (auto byte:std::span(binding).last<8>()) id=(id<<8)|byte;
      assert(id && Head::valid(a.policy));
      // No old head may be adopted, even if the complete old directory returns.
      assert(!fresh().open(id,h.genesis,{},true));
      proof.read(observed);
      const bool complete=point=="receipt" || point=="done";
      if (!complete) {
        assert(!fresh().open(id,h.appended,observed,true));
        continue;
      }
      ems::Gro2FrameV1 frame{};
      std::array<std::uint8_t,120> record{};
      wal.read(frame);
      cut.read(record);
      witness.read(retained);
      assert(frame==h.frame && retained==image(0,frame_size,frame) &&
             std::equal(record.begin(),record.end(),retained.begin()+80));
      auto cold=fresh();
      assert(cold.open(id,retained,observed,true) && cold.current());
      continue;
    }
    const auto id=fresh().create(h.genesis);
    assert(id);
    std::copy(a.policy.nonce.begin(),a.policy.nonce.end(),binding.begin());
    for (int shift=56;shift>=0;shift-=8) binding[39-shift/8]=static_cast<std::uint8_t>(id>>shift);
    pin.sync(binding);
    proof.sync(observed);
    witness.sync(h.genesis);
    cut.sync(std::span(h.genesis).subspan<80,120>());
    const int dir=::open(".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    assert(dir>=0 && ::fsync(dir)==0 && ::close(dir)==0);
    auto writer=fresh();
    assert(writer.open(id,h.genesis,{},true) && writer.reserve(h.genesis,h.frame,h.appended));
    if (point=="intent") continue;
    wal.sync(h.frame);
    ems::Gro2FrameV1 frame{};
    wal.read(frame);
    assert(frame==h.frame);
    if (point=="wal") continue;
    const auto next=image(0,frame_size,frame);
    cut.sync(std::span(next).subspan<80,120>());
    std::array<std::uint8_t,120> record{};
    cut.read(record);
    assert(std::equal(record.begin(),record.end(),next.begin()+80));
    if (point=="cut") continue;
    witness.sync(next);
    witness.read(retained);
    if (point=="witness") continue;
    const auto ticket=writer.release(retained);
    assert(ticket);
    if (point=="release") continue;
    if (point=="torn") {
      auto damaged=*ticket;
      damaged[16]^=1;
      proof.sync(damaged);
      continue;
    }
    proof.sync(*ticket);
    if (point=="receipt") continue;
    proof.read(observed);
    assert(writer.confirm(observed) && writer.current());
  }
}

// Isolate the serial persistence cost. No trading API, archived history,
// segment rotation, Gateway handoff or throughput claim in this fixture.
void reservation_cost(ems::Gro2QuorumConfigV1 policy) {
  using Reserved=ems::detail::Gro2ReservedAppendV1;
  using Clock=std::chrono::steady_clock;
  const auto elapsed=[](auto start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
  };
  for (unsigned run=0;run<4;++run) {
    const bool single=run==1 || run==2;
    const auto base="cost-"+std::to_string(run)+"-";
    LabFile wal(base+"wal",true),cut(base+"cut",true),witness(base+"witness",true),
        proof(base+"proof",true);
    Authority a;
    configure(a,policy,true);
    const auto fresh=[&] { return Reserved(a.policy,root,std::make_unique<Proxy>(a)); };
    auto dual=head(a);
    auto one=fresh();
    Image prior=image(0,frame_size);
    const auto id=single ? fresh().create(prior) : head(a).create(prior);
    assert(id && (single ? one.open(id,prior,{},true) : dual.open(id,prior,true)));
    cut.sync(std::span(prior).subspan<80,120>());
    witness.sync(prior);
    Digest ticket{};
    if (single) proof.sync(ticket);
    const auto writes=a.writes;
    const auto calls=a.calls;
    std::vector<std::uint8_t> active,observed;
    constexpr std::size_t count=128;
    active.reserve(count*frame_size);
    observed.reserve(count*frame_size);
    std::vector<long long> times;
    long long total{},proof_ns{};
    for (std::size_t i=0;i<count;++i) {
      auto record=ems::decode_gro2(ready());
      assert(record);
      record->fields[0]=i+1;
      const auto frame=ems::encode_gro2(*record);
      assert(frame);
      const auto start=Clock::now();
      active.insert(active.end(),frame->begin(),frame->end());
      if (single) {
        const auto proposed=image(0,frame_size,active);
        assert(one.reserve(prior,active,proposed));
      } else assert(dual.prepare(Change::Append,*frame));
      wal.sync(*frame,true);
      observed.resize(active.size());
      wal.read(observed);
      assert(observed==active);
      const auto next=image(0,frame_size,observed);
      std::array<std::uint8_t,120> frontier{};
      cut.sync(std::span(next).subspan<80,120>());
      cut.read(frontier);
      assert(std::equal(frontier.begin(),frontier.end(),next.begin()+80));
      witness.sync(next);
      Image durable{};
      witness.read(durable);
      assert(durable==next);
      if (single) {
        const auto receipt=one.release(durable);
        assert(receipt);
        const auto before=Clock::now();
        proof.sync(*receipt);
        proof.read(ticket);
        proof_ns+=elapsed(before);
        assert(one.confirm(ticket));
      } else assert(dual.commit(Change::Append,prior,durable) && dual.current());
      prior=durable;
      times.push_back(elapsed(start));
      total+=times.back();
    }
    assert(a.calls-calls==3*count && a.writes-writes==(single ? count : 2*count));
    assert(single ? fresh().open(id,prior,ticket,false) : head(a).open(id,prior,false));
    std::sort(times.begin(),times.end());
    std::printf("{\"protocol\":\"%s\",\"frames\":%zu,\"writes\":%zu,\"total_ns\":%lld,"
                "\"p99_ns\":%lld,\"receipt_io_ns\":%lld}\n",
                single ? "reserved" : "dual",count,a.writes-writes,total,times[126],proof_ns);
  }
}

void reserved_review_at_takeover(const History& h,ems::Gro2QuorumConfigV1 policy,bool loopback) {
  policy.reserved_append=true;
  Authority a;
  configure(a,policy,loopback);
  const auto fresh=[&] { return ems::detail::Gro2ReservedAppendV1(a.policy,root,std::make_unique<Proxy>(a)); };
  const auto creation=fresh().create(h.genesis);
  {
    auto writer=fresh();
    assert(creation && writer.open(creation,h.genesis,{},true));
    a.delay=Delay::Review;
    writer.block_reopen();
    assert(a.held && !writer.current());
  }
  auto candidate=fresh();
  const auto before=a.writes;
  assert(!candidate.open(creation,h.genesis,{},true));
  assert(!a.held && a.writes==before+1 && candidate.transactions()==2);
  const auto calls=a.calls;
  assert(!candidate.current() && a.calls==calls);
  assert(!fresh().open(creation,h.genesis,{},false) && !fresh().open(creation,h.genesis,{},true));
  assert(a.writes==before+1);
}

void review_at_takeover(const History& h,ems::Gro2QuorumConfigV1 policy,bool loopback) {
  assert(policy.archive_window_ms);
  Authority a;
  configure(a,policy,loopback);
  const auto fresh=[&] { return head(a); };
  const auto creation=fresh().create(h.genesis);
  {
    auto writer=fresh();
    assert(creation && writer.open(creation,h.genesis,true));
    a.delay=Delay::Review;
    writer.block_reopen();
    assert(a.held && !writer.current());
  }
  auto candidate=fresh();
  const auto before=a.writes;
  assert(!candidate.open(creation,h.genesis,true));
  assert(!a.held && a.writes==before+1 && candidate.transactions()==2);
  const auto calls=a.calls;
  assert(!candidate.current() && !candidate.prepare(Change::Append,h.frame) && a.calls==calls);
  assert(!fresh().open(creation,h.genesis,false) && !fresh().open(creation,h.genesis,true));
  assert(a.writes==before+1);
}

void review_does_not_revoke_a_granted_writer(const History& h) {
  auto policy=config;
  policy.archive_window_ms=5000;
  Authority a;
  const auto fresh=[&] { return Head(policy,root,std::make_unique<Proxy>(a)); };
  const auto creation=fresh().create(h.genesis);
  auto writer=fresh();
  assert(creation && writer.open(creation,h.genesis,true));
  auto observer=fresh();
  assert(observer.open(creation,h.genesis,false));
  writer.block_reopen();
  assert(!fresh().open(creation,h.genesis,true) && !fresh().open(creation,h.genesis,false));
  assert(writer.current() && observer.current());
  writer.quarantine();
  // The independent observer does not share the writer's local failure flag.
  assert(!observer.current() && !writer.current() && !fresh().open(creation,h.genesis,true));
}

void late_review_preserves_the_existing_grant(const History& h) {
  auto policy=config;
  policy.archive_window_ms=5000;
  Authority a;
  const auto fresh=[&] { return Head(policy,root,std::make_unique<Proxy>(a)); };
  const auto creation=fresh().create(h.genesis);
  auto old=fresh(), writer=fresh();
  assert(creation && old.open(creation,h.genesis,true) && writer.open(creation,h.genesis,true));
  // Opposite ordering to review_at_takeover. The supervisor has granted the
  // token. No application, gateway or permission to resume trading is implied.
  old.block_reopen();
  assert(!fresh().open(creation,h.genesis,true));
  assert(writer.prepare(Change::Append,h.frame) &&
         writer.commit(Change::Append,h.genesis,h.appended) && writer.current());
  assert(!fresh().open(creation,h.appended,true));
}

void reserved_crossing_field_is_rejected_before_prepare(const History& h) {
  ems::Gro2RecordV1 crossing;
  crossing.version=ems::kGro2CrossingProofVersion;
  for (std::size_t i=0;i<=21;++i) crossing.fields[i]=i+1;
  crossing.fields[11]=1;
  crossing.fields[46]=4001;
  auto frame=ems::encode_gro2(crossing);
  assert(frame && ems::detail::pack_history_v1(*frame));
  // Set the low byte of reserved field 22, then repair the wire CRC so that
  // only the semantic constraint can reject the otherwise intact record.
  (*frame)[12+22*8+7]=1;
  const auto crc=runtime::journal_crc32_v1(std::span(*frame).first<396>());
  for (std::size_t j=0;j<4;++j)
    (*frame)[396+j]=static_cast<std::uint8_t>(crc>>(24-8*j));
  assert(!ems::decode_gro2(*frame) && !ems::detail::pack_history_v1(*frame));
  Authority a;
  const auto creation=provision(a,h);
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true));
  const auto calls=a.calls;
  assert(!writer.prepare(Change::Append,*frame) && a.calls==calls);
  assert(writer.current());
}

// Both release and confirmation must use a fresh read of the complete
// head and fault interval, including when the append reservation exists.
void reserved_observation(const History& h,ems::Gro2QuorumConfigV1 policy,bool loopback) {
  using Reserved=ems::detail::Gro2ReservedAppendV1;
  enum class Point { Release, Confirm, Serve };
  for (auto point:{Point::Release,Point::Confirm,Point::Serve}) {
    for (auto fault:{RangeFault::None,RangeFault::Unavailable,RangeFault::Partial,
                     RangeFault::CountMismatch,RangeFault::WrongCluster,RangeFault::OldRevision,
                     RangeFault::WrongKey,RangeFault::WrongVersion,RangeFault::WrongCreation,
                     RangeFault::WrongModification,RangeFault::WrongToken,RangeFault::WrongProof,
                     RangeFault::MissingHead,RangeFault::Throw}) {
      Authority a;
      configure(a,policy,loopback);
      const auto fresh=[&] { return Reserved(a.policy,root,std::make_unique<Proxy>(a)); };
      const auto creation=fresh().create(h.genesis);
      auto writer=fresh();
      assert(creation && writer.open(creation,h.genesis,{},true));
      assert(writer.reserve(h.genesis,h.frame,h.appended));
      std::optional<Digest> proof;
      if (point!=Point::Release) {
        proof=writer.release(h.appended);
        assert(proof);
      }
      if (point==Point::Serve) assert(writer.confirm(*proof));
      if (fault==RangeFault::None) assert(fresh().fault(creation));
      a.range_fault=fault;
      const auto calls=a.calls;
      const auto writes=a.writes;
      if (point==Point::Serve) assert(!writer.current());
      else if (point==Point::Confirm) assert(!writer.confirm(*proof));
      else assert(!writer.release(h.appended));
      assert(a.calls==calls+1 && a.writes==writes);
      a.range_fault=RangeFault::None;
      assert(!writer.current() && !writer.release(h.appended) && a.calls==calls+1);
    }
  }
}

void tiered_observation_cannot_mask_a_fault(const History& h) {
  auto policy=config;
  policy.archive_window_ms=5000;
  for (auto fault:{RangeFault::None,RangeFault::Unavailable,RangeFault::Partial,
                   RangeFault::CountMismatch,RangeFault::WrongCluster,RangeFault::OldRevision,
                   RangeFault::WrongKey,RangeFault::WrongVersion,RangeFault::WrongCreation,
                   RangeFault::WrongModification,RangeFault::WrongToken}) {
    Authority a;
    Head creator(policy,root,std::make_unique<Proxy>(a));
    const auto creation=creator.create(h.genesis);
    Head writer(policy,root,std::make_unique<Proxy>(a));
    assert(creation && writer.open(creation,h.genesis,true) && writer.current());
    // /op/ entries coexist with a healthy head. A later veto must be seen
    // even though it leaves that exact head, including the token, unchanged.
    assert(writer.prepare(Change::Append,h.frame) &&
           writer.commit(Change::Append,h.genesis,h.appended) && writer.current());
    if (fault==RangeFault::None) assert(head(a).fault(creation));
    a.range_fault=fault;
    assert(!writer.current());
    const auto calls=a.calls;
    a.range_fault=RangeFault::None;
    assert(!writer.current() && !writer.prepare(Change::Append,h.frame) && a.calls==calls);
  }
}

void failed_observation(const History& h,Fault fault) {
  Authority a;
  const auto creation=provision(a,h);
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true) && writer.current());
  const auto writes=a.writes;
  a.fault=fault;
  assert(!writer.current());
  a.fault=Fault::None;
  const auto calls=a.calls;
  assert(!writer.current() && !writer.prepare(Change::Append,h.frame));
  assert(a.calls==calls && a.writes==writes);
  auto fresh=head(a);
  assert(fresh.open(creation,h.genesis,true) && fresh.current());
}

void lost_response(const History& h,Fault fault,bool lose_commit,
                   ems::Gro2QuorumConfigV1 policy,bool loopback) {
  Authority a;
  configure(a,policy,loopback);
  const auto creation=provision(a,h);
  auto writer=head(a);
  assert(writer.open(creation,h.genesis,true));
  if (lose_commit) assert(writer.prepare(Change::Append,h.frame));
  const auto writes=a.writes;
  a.fault=fault;
  if (lose_commit) assert(!writer.commit(Change::Append,h.genesis,h.appended));
  else assert(!writer.prepare(Change::Append,h.frame));
  assert(a.fault==Fault::None && a.writes==writes+1);
  const auto calls=a.calls;
  assert(!writer.current() && !writer.prepare(Change::Append,h.frame) &&
         !writer.commit(Change::Append,h.genesis,h.appended));
  assert(a.calls==calls && a.writes==writes+1);
  // A complete but unacknowledged commit is discoverable only by opening a
  // new head on the exact new image. A pending intent admits neither image.
  rejected(a,creation,h.genesis);
  if (lose_commit) {
    auto audit=head(a);
    assert(audit.open(creation,h.appended,false) && audit.current());
    assert(a.writes==writes+1);
    auto fresh=head(a);
    assert(fresh.open(creation,h.appended,true) && fresh.current());
  } else {
    rejected(a,creation,h.appended);
    assert(!head(a).open(creation,h.genesis,false));
    assert(!head(a).open(creation,h.appended,false));
    assert(a.writes==writes+1);
  }
}

enum class Intervention { Observe,Takeover,Quarantine };

void late_append(const History& h,ems::Gro2QuorumConfigV1 policy,
                 bool commit,Intervention action,bool loopback) {
  Authority a;
  configure(a,policy,loopback);
  const auto fresh=[&] { return head(a); };
  const auto creation=fresh().create(h.genesis);
  auto writer=fresh(), observer=fresh();
  assert(creation && writer.open(creation,h.genesis,true));
  assert(observer.open(creation,h.genesis,false) && observer.current());
  if (commit) assert(writer.prepare(Change::Append,h.frame));
  const auto sent=a.calls, writes=a.writes;
  a.delay=Delay::Write;
  if (commit) assert(!writer.commit(Change::Append,h.genesis,h.appended));
  else assert(!writer.prepare(Change::Append,h.frame));
  assert(a.held && a.calls==sent+1 && a.writes==writes);
  const auto poisoned=[&] {
    const auto calls=a.calls;
    assert(!writer.current() && !writer.prepare(Change::Append,h.frame) &&
           !writer.commit(Change::Append,h.genesis,h.appended) && a.calls==calls);
  };
  poisoned();

  // The pre-delivery read is a snapshot, not proof the write was lost.
  const auto key=a.held->success.back().key;
  const auto snapshot=[&] {
    const auto pair=a.store->transact({{},{{Op::Kind::Get,key,{}},
        {Op::Kind::Get,key+"/op/3",{}}},{}});
    assert(pair && pair->succeeded && pair->results.size()==2 && pair->results[0].record);
    return *pair;
  };
  const auto before=snapshot();
  const auto& previous=*before.results[0].record;
  assert(previous.version==(commit ? 3u : 2u) && !before.results[1].record);
  const auto blocked=[&] {
    const auto count=a.writes;
    for (bool grant:{false,true}) {
      assert(!fresh().open(creation,h.genesis,grant));
      assert(!fresh().open(creation,h.appended,grant));
    }
    assert(a.writes==count);
  };
  auto successor=fresh();
  if (commit) {
    assert(!observer.current());
    blocked(); // Pending intent admits no takeover.
  } else {
    auto reader=fresh();
    assert(reader.open(creation,h.genesis,false) && reader.current());
  }
  assert(a.writes==writes);
  if (action==Intervention::Takeover)
    assert(!commit && successor.open(creation,h.genesis,true));
  if (action==Intervention::Quarantine) assert(fresh().fault(creation));
  const auto posted=a.deliver();
  assert(posted.succeeded==(action==Intervention::Observe));
  const auto after=snapshot();
  const auto& current=*after.results[0].record;
  const auto& receipt=after.results[1].record;
  assert(a.writes==writes+1 && !a.held && !observer.current());
  poisoned();
  if (action==Intervention::Takeover) {
    assert(!receipt && successor.current());
  } else if (action==Intervention::Quarantine) {
    assert(!receipt && current.value==previous.value && current.version==previous.version);
    blocked();
  } else if (!commit) {
    assert(!receipt && current.version==3 && current.mod_revision==posted.revision);
    blocked(); // Late prepare is still pending. No automatic completion.
  } else {
    // The intent and the exact next witness are a single immutable receipt.
    const std::string next(reinterpret_cast<const char*>(h.appended.data()),h.appended.size());
    assert(receipt && receipt->version==1 && receipt->value==previous.value+next &&
           receipt->create_revision==posted.revision && receipt->mod_revision==posted.revision &&
           current.version==4 && current.mod_revision==posted.revision);
    assert(!fresh().open(creation,h.genesis,true));
    assert(!fresh().open(creation,image(0,frame_size,h.frame,0x63),true));
    auto audit=fresh();
    assert(audit.open(creation,h.appended,false) && audit.current() && a.writes==writes+1);
    assert(successor.open(creation,h.appended,true) && successor.current());
  }
  poisoned();
}
} // namespace

int main(int argc,char** argv) {
  Digest probe{};
  if (!runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},probe)) return 77;
  assert(Head::valid(config) && !Head::valid({}));
  auto tiered=config;
  tiered.archive_window_ms=5000;
  assert(Head::valid(tiered));
  const std::string_view mode=argc>1 ? argv[1] : "";
  const bool disk=mode=="--reserve-write" || mode=="--reserve-recover";
  if (argc!=1) {
    const auto parse=[](std::string_view text,Word& value) {
      const auto end=text.data()+text.size();
      const auto result=std::from_chars(text.data(),end,value);
      return result.ec==std::errc{} && result.ptr==end;
    };
    if (argc!=4 || (!disk && mode!="--reserve-cost" && mode!="--review-loopback" &&
                    std::string_view(argv[1])!="--delayed-loopback") ||
        !parse(argv[2],tiered.port) || !parse(argv[3],tiered.cluster_id) ||
        !Head::valid(tiered))
      return 2;
  }
  if (mode=="--reserve-cost") {
    tiered.archive_window_ms=0;
    reservation_cost(tiered);
    return 0;
  }
  if (disk) {
    tiered.archive_window_ms=0;
    reservation_disk(tiered,mode=="--reserve-write");
    return 0;
  }
  const bool loopback=argc!=1;
  review_at_takeover(History{},tiered,loopback);
  if (loopback && std::string_view(argv[1])=="--review-loopback") return 0;
  auto full=tiered;
  full.archive_window_ms=0;
  auto incompatible=tiered;
  incompatible.reserved_append=true;
  assert(!Head::valid(incompatible));
  auto reserved=full;
  reserved.reserved_append=true;
  assert(Head::valid(reserved) && !Head::loopback(reserved,root) &&
         !ems::detail::Gro2ReservedAppendV1::loopback(full,root));
  reserved_review_at_takeover(History{},full,loopback);
  reserved_observation(History{},reserved,loopback);
  reserved_append(History{},reserved,loopback);
  for (const auto& policy:{full,tiered}) {
    for (const auto fault:{Fault::LostWrite,Fault::ThrowAfterWrite}) {
      lost_response(History{},fault,false,policy,loopback);
      lost_response(History{},fault,true,policy,loopback);
    }
    late_append(History{},policy,false,Intervention::Takeover,loopback);
    for (const auto action:{Intervention::Observe,Intervention::Quarantine}) {
      late_append(History{},policy,false,action,loopback);
      late_append(History{},policy,true,action,loopback);
    }
  }
  if (loopback) return 0;
  review_does_not_revoke_a_granted_writer(History{});
  late_review_preserves_the_existing_grant(History{});
  reserved_crossing_field_is_rejected_before_prepare(History{});
  tiered.archive_window_ms=5001;
  assert(!Head::valid(tiered));
  tiered.archive_window_ms=5000;
  tiered.cluster_id=0;
  assert(!Head::valid(tiered));
  const History h;
  tiered_observation_cannot_mask_a_fault(h);
  invalid_initialization(h);
  provisioning_and_replay(h);
  blocked_write(h);
  invalid_transition(h);
  fault_during_prepare(h);
  for (const auto fault:{Fault::NoQuorum,Fault::WrongCluster,
                         Fault::OldRevision,Fault::MissingResult})
    failed_observation(h,fault);
}
