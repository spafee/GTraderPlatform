#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>
#include <gtrader/runtime/simulated_quorum_identity_file_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>

using namespace gtrader::runtime;

class LoseNextWriteReply final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
  bool lose_{},disconnected_{};
public:
  explicit LoseNextWriteReply(QuorumTxnTransportV1& next):next_(next) {}
  void disconnect(bool down) { disconnected_=down; }
  bool armed() const { return lose_; }
  void arm() { lose_=true; }
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    if (disconnected_) return {};
    auto result=next_.transact(request);
    if (lose_ && result && result->succeeded &&
        !request.success.empty() &&
        request.success[0].kind==QuorumTxnOpV1::Kind::Put) {
      lose_=false;
      return std::nullopt;
    }
    return result;
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    if (disconnected_) return {};
    return next_.range(request);
  }
};

class MalformNextReply final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
  bool malform_{};
public:
  explicit MalformNextReply(QuorumTxnTransportV1& next):next_(next) {}
  void arm() { malform_=true; }
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    auto result=next_.transact(request);
    if (malform_ && result && result->succeeded &&
        !request.success.empty() &&
        request.success[0].kind==QuorumTxnOpV1::Kind::Put) {
      malform_=false;
      result->results.clear();
    }
    return result;
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return next_.range(request);
  }
};

class MalformFailureReply final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
  bool arm_{};
public:
  explicit MalformFailureReply(QuorumTxnTransportV1& next):next_(next) {}
  void arm() { arm_=true; }
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    if (arm_ && !request.failure.empty()) {
      arm_=false;
      QuorumTxnRequestV1 interference{request.compares,
          {{QuorumTxnOpV1::Kind::Put,request.success[0].key,
            std::string(16,'x')}},{}};
      const auto committed=next_.transact(interference);
      assert(committed && committed->succeeded);
    }
    auto result=next_.transact(request);
    if (result && !result->succeeded && !request.failure.empty())
      result->results[0].record.reset();
    return result;
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return next_.range(request);
  }
};

class TruncateSnapshot final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
public:
  explicit TruncateSnapshot(QuorumTxnTransportV1& next):next_(next) {}
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    return next_.transact(request);
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    auto reply=next_.range(request);
    if (reply) ++reply->count;
    return reply;
  }
};

class WrongClusterReply final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
  bool arm_{};
public:
  explicit WrongClusterReply(QuorumTxnTransportV1& next):next_(next) {}
  void arm() { arm_=true; }
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    auto reply=next_.transact(request);
    if (arm_ && reply) { arm_=false; ++reply->cluster_id; }
    return reply;
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return next_.range(request);
  }
};

class AdvancingRangeHeader final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
  bool first_{true};
public:
  explicit AdvancingRangeHeader(QuorumTxnTransportV1& next):next_(next) {}
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    return next_.transact(request);
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    auto reply=next_.range(request);
    if (first_ && reply) { first_=false; reply->revision+=10; }
    return reply;
  }
};

class LowerReceiverTermReply final : public QuorumTxnTransportV1 {
  QuorumTxnTransportV1& next_;
public:
  explicit LowerReceiverTermReply(QuorumTxnTransportV1& next):next_(next) {}
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    auto reply=next_.transact(request);
    if (reply && request.compares.empty() && request.success.size()==3 &&
        reply->results.size()==3 && reply->results[1].record)
      reply->results[1].record->value=std::string(16,'\0');
    return reply;
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return next_.range(request);
  }
};

// Independent transport failures around a single deterministic authority.
// This does not measure host failover or emulate an actual quorum election.
static void disconnected_restart() {
  using R=SimulatedFenceSubmitV1;
  InMemoryQuorumTxnStoreV1 store(5001);
  LoseNextWriteReply minority(store),majority(store);
  SimulatedQuorumFenceV1 first(minority,{71,72,73},"cut",5001,991);
  assert(first.initialize());
  const auto r=first.grant_receiver(0,101,1001);
  const auto w=first.grant_writer(0,201,2001);
  assert(r && w && first.effect_snapshot(1));
  assert(first.submit(*r,*w,9,"one")==R::Applied);
  auto prior=first.identity();
  assert(prior);
  minority.disconnect(true);
  SimulatedQuorumFenceV1 second(majority,*prior);
  assert(second.recover());
  // The successor restarts from the old cut after losing the grant reply.
  majority.arm();
  assert(!second.grant_receiver(1,102,1002) && !majority.armed());
  SimulatedQuorumFenceV1 reopened(majority,*prior);
  assert(reopened.recover());
  auto rn=reopened.grant_receiver(1,102,1002);
  assert(rn && rn->term==2 && reopened.effect_snapshot(1));
  // Lose a second reply after the new receiver applied the effect.
  majority.arm();
  assert(reopened.submit(*rn,*w,10,"two")==R::Unavailable && !majority.armed());
  assert(first.submit(*r,*w,11,"isolated")==R::Unavailable);
  // Neither a live minority nor a fresh process may turn the saved
  // identity into a local grant while the authority is unreachable.
  SimulatedQuorumFenceV1 isolated(minority,*prior);
  assert(!isolated.recover() && !isolated.grant_receiver(1,103,1003) &&
         !isolated.grant_writer(1,202,2002));
  assert(isolated.submit(*r,*w,11,"restart")==R::Unavailable);
  SimulatedQuorumFenceV1 live(majority,*prior);
  assert(live.recover());
  auto effects=live.effect_snapshot(1);
  assert(effects && effects->size()==2);
  assert(live.submit(*rn,*w,10,"two")==R::Replay);
  assert(live.submit(*r,*w,11,"old")==R::Fenced);
  auto wn=live.grant_writer(1,202,2002);
  assert(wn && wn->term==2 && live.effect_snapshot(1));
  minority.disconnect(false);
  // A lost write reply permits a fresh authority read. A failed
  // authority read latches the other actor closed until reconstruction.
  assert(first.recover() && !isolated.recover());
  assert(first.submit(*r,*w,11,"old")==R::Fenced);
  assert(isolated.submit(*rn,*wn,11,"restart")==R::Unavailable);
  SimulatedQuorumFenceV1 joined(minority,*prior);
  assert(joined.recover() && joined.effect_snapshot(1));
  assert(joined.submit(*r,*wn,11,"old-receiver")==R::Fenced);
  assert(joined.submit(*rn,*w,11,"old-writer")==R::Fenced);
  assert(live.submit(*rn,*wn,11,"three")==R::Applied);
  auto final=joined.effect_snapshot(1);
  assert(final && final->size()==3 && (*final)[0].value=="one" &&
         (*final)[1].value=="two" && (*final)[2].value=="three");
}

int main() {
  disconnected_restart();
  const SimulatedFenceScopeV1 scope{71,72,73};
  InMemoryQuorumTxnStoreV1 store(5001);
  SimulatedQuorumFenceV1 receiver_a(store,scope,"case-1",5001,991);
  assert(receiver_a.initialize());
  const auto receiver=receiver_a.grant_receiver(0,101,1001);
  const auto writer=receiver_a.grant_writer(0,201,2001);
  assert(receiver && writer);
  assert(receiver_a.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(receiver_a.effect_snapshot());
  assert(receiver_a.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Applied);
  assert(receiver_a.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Replay);
  const auto next_writer=receiver_a.grant_writer(1,202,2002);
  assert(next_writer);
  assert(receiver_a.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Fenced);
  assert(receiver_a.submit(*receiver,*next_writer,9,"one")==
         SimulatedFenceSubmitV1::Replay);
  assert(receiver_a.submit(*receiver,*next_writer,9,"changed")==
         SimulatedFenceSubmitV1::Conflict);
  const auto next_receiver=receiver_a.grant_receiver(1,102,1002);
  assert(next_receiver);
  assert(receiver_a.effect_snapshot());
  assert(receiver_a.submit(*receiver,*next_writer,10,"two")==
         SimulatedFenceSubmitV1::Fenced);
  assert(receiver_a.submit(*next_receiver,*next_writer,10,"two")==
         SimulatedFenceSubmitV1::Applied);
  const auto identity=receiver_a.identity();
  assert(identity);
  SimulatedQuorumFenceV1 restarted(store,*identity);
  assert(restarted.recover());
  assert(restarted.effect_snapshot(1));
  assert(restarted.submit(*receiver,*next_writer,10,"two")==
         SimulatedFenceSubmitV1::Fenced);
  assert(restarted.submit(*next_receiver,*next_writer,10,"two")==
         SimulatedFenceSubmitV1::Replay);
  const auto snapshot=restarted.effect_snapshot(1);
  assert(snapshot && snapshot->size()==2);
  assert((*snapshot)[0].value=="one" && (*snapshot)[1].value=="two");
  assert((*snapshot)[0].mod_revision<(*snapshot)[1].mod_revision);
  AdvancingRangeHeader varying_headers(store);
  SimulatedQuorumFenceV1 range_reader(varying_headers,*identity);
  assert(range_reader.recover());
  const auto fixed_snapshot=range_reader.effect_snapshot(1);
  assert(fixed_snapshot && fixed_snapshot->size()==2);
  LowerReceiverTermReply lower_term(store);
  SimulatedQuorumFenceV1 term_detector(lower_term,*identity);
  assert(!term_detector.recover());
  assert(!term_detector.identity());

  InMemoryQuorumTxnStoreV1 uncertain_store(5002);
  LoseNextWriteReply loss(uncertain_store);
  SimulatedQuorumFenceV1 uncertain(loss,scope,"lost-grant",5002,992);
  assert(uncertain.initialize());
  loss.arm();
  assert(!uncertain.grant_receiver(0,301,3001));
  const auto reconciled=uncertain.grant_receiver(0,301,3001);
  assert(reconciled && reconciled->term==1 && reconciled->owner_id==301);
  const auto uncertain_writer=uncertain.grant_writer(0,302,3002);
  assert(uncertain_writer);
  assert(uncertain.effect_snapshot());
  loss.arm();
  assert(uncertain.submit(*reconciled,*uncertain_writer,12,"lost-effect")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(uncertain.submit(*reconciled,*uncertain_writer,12,"lost-effect")==
         SimulatedFenceSubmitV1::Replay);

  InMemoryQuorumTxnStoreV1 malformed_store(5003);
  MalformNextReply malformed_transport(malformed_store);
  SimulatedQuorumFenceV1 malformed(malformed_transport,scope,"bad-reply",5003,993);
  assert(malformed.initialize());
  malformed_transport.arm();
  assert(!malformed.grant_receiver(0,401,4001));
  assert(!malformed.identity());

  InMemoryQuorumTxnStoreV1 failed_store(5004);
  MalformFailureReply failed_transport(failed_store);
  SimulatedQuorumFenceV1 failed(failed_transport,scope,"failed-branch",5004,994);
  assert(failed.initialize());
  failed_transport.arm();
  assert(!failed.grant_receiver(0,502,5002));
  assert(!failed.identity());

  InMemoryQuorumTxnStoreV1 snapshot_store(5005);
  TruncateSnapshot truncated(snapshot_store);
  SimulatedQuorumFenceV1 bad_snapshot(truncated,scope,"bad-snapshot",5005,995);
  assert(bad_snapshot.initialize());
  assert(!bad_snapshot.effect_snapshot());
  assert(!bad_snapshot.identity());

  char directory_template[]="/tmp/gtrader-quorum-witness-XXXXXX";
  const auto directory=::mkdtemp(directory_template);
  assert(directory);
  const auto canonical_directory=std::filesystem::canonical(directory);
  const auto witness=canonical_directory/"actor.wal";
  assert(SimulatedQuorumIdentityFileV1::append(witness,*identity));
  const auto loaded=SimulatedQuorumIdentityFileV1::read(witness);
  assert(loaded && loaded->highest_revision==identity->highest_revision &&
         loaded->highest_receiver_term==identity->highest_receiver_term &&
         loaded->highest_writer_term==identity->highest_writer_term);
  auto higher=*identity;
  ++higher.highest_revision;
  assert(SimulatedQuorumIdentityFileV1::append(witness,higher));
  assert(!SimulatedQuorumIdentityFileV1::append(witness,*identity));
  auto lower_witness_term=higher;
  ++lower_witness_term.highest_revision;
  --lower_witness_term.highest_receiver_term;
  assert(!SimulatedQuorumIdentityFileV1::append(witness,lower_witness_term));
  const int fd=::open(witness.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
  assert(fd>=0);
  const char torn='x';
  assert(::write(fd,&torn,1)==1);
  assert(::fsync(fd)==0);
  assert(::close(fd)==0);
  assert(!SimulatedQuorumIdentityFileV1::read(witness));
  assert(!SimulatedQuorumIdentityFileV1::append(witness,higher));
  assert(std::filesystem::remove(witness));
  assert(std::filesystem::remove(canonical_directory));

  InMemoryQuorumTxnStoreV1 witness_store(5006);
  std::optional<SimulatedQuorumIdentityV1> retained;
  bool fail_persist{};
  const auto persist=[&](const SimulatedQuorumIdentityV1& value) {
    if (fail_persist) return false;
    retained=value;
    return true;
  };
  SimulatedQuorumFenceV1 witness_actor(witness_store,scope,"witness-failure",
                                       5006,996,persist);
  assert(witness_actor.initialize());
  const auto witnessed_receiver=witness_actor.grant_receiver(0,601,6001);
  const auto witnessed_writer=witness_actor.grant_writer(0,701,7001);
  assert(witnessed_receiver && witnessed_writer);
  assert(witness_actor.effect_snapshot());
  assert(retained);
  fail_persist=true;
  assert(witness_actor.submit(*witnessed_receiver,*witnessed_writer,77,"x")==
         SimulatedFenceSubmitV1::Unavailable);
  assert(!witness_actor.identity());
  fail_persist=false;
  SimulatedQuorumFenceV1 after_uncertain(witness_store,*retained,persist);
  assert(after_uncertain.recover());
  assert(after_uncertain.effect_snapshot());
  assert(after_uncertain.submit(*witnessed_receiver,*witnessed_writer,77,"x")==
         SimulatedFenceSubmitV1::Replay);

  InMemoryQuorumTxnStoreV1 rolled_back_store(5001);
  SimulatedQuorumFenceV1 rolled_back_seed(rolled_back_store,scope,"case-1",
                                           5001,991);
  assert(rolled_back_seed.initialize());
  SimulatedQuorumFenceV1 rollback_detector(rolled_back_store,*identity);
  assert(!rollback_detector.recover());
  assert(!rollback_detector.identity());

  InMemoryQuorumTxnStoreV1 wrong_store(5007);
  WrongClusterReply wrong_transport(wrong_store);
  SimulatedQuorumFenceV1 wrong(wrong_transport,scope,"wrong-cluster",5007,997);
  assert(wrong.initialize());
  wrong_transport.arm();
  assert(!wrong.grant_receiver(0,801,8001));
  assert(!wrong.identity());

  InMemoryQuorumTxnStoreV1 init_store(5008);
  LoseNextWriteReply init_loss(init_store);
  SimulatedQuorumFenceV1 uncertain_init(init_loss,scope,"lost-init",5008,998);
  init_loss.arm();
  assert(uncertain_init.initialize());
  const auto initialized_identity=uncertain_init.identity();
  assert(initialized_identity && initialized_identity->genesis_create_revision);
  SimulatedQuorumFenceV1 initialized_restart(init_store,*initialized_identity);
  assert(initialized_restart.recover());

  InMemoryQuorumTxnStoreV1 genesis_store(5009);
  SimulatedQuorumFenceV1 genesis_actor(genesis_store,scope,"genesis-loss",
                                       5009,999);
  assert(genesis_actor.initialize());
  const auto genesis_identity=genesis_actor.identity();
  assert(genesis_identity);
  const std::string genesis_key=
      "/gtrader/simulated-quorum/v1/genesis-loss/71/72/73/genesis";
  auto genesis_end=genesis_key;
  genesis_end.push_back('\0');
  const auto genesis_record=genesis_store.range(
      {genesis_key,genesis_end,0,1});
  assert(genesis_record && genesis_record->records.size()==1);
  const auto original_value=genesis_record->records[0].value;
  assert(genesis_store.erase_for_test(genesis_key));
  assert(!genesis_actor.recover());
  assert(!genesis_actor.identity());
  const QuorumTxnRequestV1 recreate{{},
      {{QuorumTxnOpV1::Kind::Put,genesis_key,original_value}},{}};
  const auto recreated=genesis_store.transact(recreate);
  assert(recreated && recreated->succeeded);
  SimulatedQuorumFenceV1 replaced_genesis(genesis_store,*genesis_identity);
  assert(!replaced_genesis.recover());
  assert(!replaced_genesis.identity());
}
