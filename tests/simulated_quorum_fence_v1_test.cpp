#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>
#include <gtrader/runtime/simulated_quorum_identity_file_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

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

// A same-value write or delete/recreate must not preserve an authority grant.
// Injecting immediately before the transaction also exercises the atomic check.
class RewriteBeforeTxn final : public QuorumTxnTransportV1 {
  InMemoryQuorumTxnStoreV1& store_;
  std::string state_key_,value_,trigger_;
public:
  explicit RewriteBeforeTxn(InMemoryQuorumTxnStoreV1& store):store_(store) {}
  void arm(std::string state_key,std::string value,std::string trigger) {
    state_key_=std::move(state_key); value_=std::move(value);
    trigger_=std::move(trigger);
  }
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    if (!trigger_.empty() && !request.success.empty() &&
        request.success[0].kind==QuorumTxnOpV1::Kind::Put &&
        request.success[0].key.find(trigger_)!=std::string::npos) {
      trigger_.clear();
      const QuorumTxnRequestV1 rewrite{{},
          {{QuorumTxnOpV1::Kind::Put,state_key_,value_}},{}};
      const auto changed=store_.transact(rewrite);
      assert(changed && changed->succeeded);
    }
    return store_.transact(request);
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return store_.range(request);
  }
};

class SwitchableStore final : public QuorumTxnTransportV1 {
public:
  InMemoryQuorumTxnStoreV1* store;
  InMemoryQuorumTxnStoreV1* before_lookup{};
  InMemoryQuorumTxnStoreV1* before_grant{};
  explicit SwitchableStore(InMemoryQuorumTxnStoreV1& s):store(&s) {}
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    if (before_lookup && request.compares.empty() &&
        request.success.size()==4 &&
        request.success[2].key.find("/grant/")!=std::string::npos) {
      store=before_lookup;
      before_lookup=nullptr;
    }
    if (before_grant && !request.failure.empty() &&
        !request.success.empty() &&
        request.success[0].kind==QuorumTxnOpV1::Kind::Put &&
        request.success[0].key.ends_with("/receiver")) {
      store=before_grant;
      before_grant=nullptr;
    }
    return store->transact(request);
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return store->range(request);
  }
};

static void observed_grants_do_not_roll_back() {
  using R=SimulatedFenceSubmitV1;
  const SimulatedFenceScopeV1 scope{71,72,73};
  InMemoryQuorumTxnStoreV1 live(5012),rollback(5012);
  SwitchableStore transport(live);
  SimulatedQuorumFenceV1 first(transport,scope,"observed",5012,1001);
  assert(first.initialize());
  const auto receiver=first.grant_receiver(0,111,1);
  const auto old_writer=first.grant_writer(0,222,2);
  assert(receiver && old_writer && first.effect_snapshot());
  const auto identity=first.identity();
  assert(identity);
  SimulatedQuorumFenceV1 second(live,*identity);
  assert(second.recover());
  const auto new_writer=second.grant_writer(1,333,3);
  assert(new_writer);
  assert(first.submit(*receiver,*new_writer,4,"new")==R::Applied);
  assert(first.identity() && first.identity()->highest_writer_term==2);

  SimulatedQuorumFenceV1 old(rollback,scope,"observed",5012,1001);
  assert(old.initialize());
  assert(old.grant_receiver(0,111,1));
  assert(old.grant_writer(0,222,2));
  for (int i=0;i<10;++i) {
    const QuorumTxnRequestV1 bump{{},
        {{QuorumTxnOpV1::Kind::Put,"/unrelated",std::to_string(i)}},{}};
    assert(rollback.transact(bump)->succeeded);
  }
  transport.store=&rollback;
  assert(first.submit(*receiver,*old_writer,5,"stale")==R::Fenced);
  transport.store=&live;
  transport.before_lookup=&rollback;
  assert(!first.grant_writer(0,222,2));
  assert(!first.identity());
}

static void immutable_results_do_not_replay_after_rewrite() {
  using R=SimulatedFenceSubmitV1;
  const SimulatedFenceScopeV1 scope{71,72,73};
  const std::string prefix="/gtrader/simulated-quorum/v1/receipts/71/72/73/";
  for (const bool effect:{false,true}) {
    InMemoryQuorumTxnStoreV1 store(5013);
    SimulatedQuorumFenceV1 actor(store,scope,"receipts",5013,1002);
    assert(actor.initialize());
    const auto receiver=actor.grant_receiver(0,111,1);
    const auto writer=actor.grant_writer(0,222,2);
    assert(receiver && writer && actor.effect_snapshot());
    assert(actor.submit(*receiver,*writer,3,"original")==R::Applied);
    const auto key=prefix+(effect ? "effect/3" : "grant/receiver/1");
    auto end=key; end.push_back('\0');
    const auto original=store.range({key,end,0,1});
    assert(original && original->records.size()==1);
    const QuorumTxnRequestV1 rewrite{{},
        {{QuorumTxnOpV1::Kind::Put,key,original->records[0].value}},{}};
    assert(store.transact(rewrite)->succeeded);
    if (effect)
      assert(actor.submit(*receiver,*writer,3,"original")==R::Unavailable);
    else
      assert(!actor.grant_receiver(0,111,1));
    assert(!actor.identity());
  }
}

static void grant_responses_retain_both_terms() {
  const SimulatedFenceScopeV1 scope{71,72,73};
  for (const bool lookup:{false,true}) {
    InMemoryQuorumTxnStoreV1 initial(5014),advanced(5014);
    SimulatedQuorumFenceV1 seed(advanced,scope,"responses",5014,1003);
    assert(seed.initialize());
    assert(seed.grant_receiver(0,111,1));
    assert(seed.grant_writer(0,222,2));
    assert(seed.grant_writer(1,333,3));
    SwitchableStore transport(initial);
    std::optional<SimulatedQuorumIdentityV1> saved;
    SimulatedQuorumFenceV1 actor(transport,scope,"responses",5014,1003,
        [&](const auto& value) { saved=value; return true; });
    assert(actor.initialize());
    assert(actor.grant_receiver(0,111,1));
    assert(actor.grant_writer(0,222,2));
    if (lookup) {
      transport.before_lookup=&advanced;
      assert(actor.grant_receiver(0,111,1));
    } else {
      transport.before_grant=&advanced;
      assert(!actor.grant_receiver(1,444,4));
    }
    assert(saved && saved->highest_writer_term==2);
    assert(actor.identity() && actor.identity()->highest_writer_term==2);
  }
}

static void authority_lineage() {
  using R=SimulatedFenceSubmitV1;
  const SimulatedFenceScopeV1 scope{71,72,73};
  const std::string prefix="/gtrader/simulated-quorum/v1/lineage/71/72/73/";
  for (const std::string state:{"receiver","writer","genesis"}) {
    for (const bool recreate:{false,true}) {
      InMemoryQuorumTxnStoreV1 store(5010);
      SimulatedQuorumFenceV1 actor(store,scope,"lineage",5010,1000);
      assert(actor.initialize());
      const auto receiver=actor.grant_receiver(0,111,1);
      const auto writer=actor.grant_writer(0,222,2);
      assert(receiver && writer && actor.effect_snapshot());
      const auto state_key=prefix+state;
      auto end=state_key; end.push_back('\0');
      const auto original=store.range({state_key,end,0,1});
      assert(original && original->records.size()==1);
      const auto value=original->records[0].value;
      if (recreate) assert(store.erase_for_test(state_key));
      const QuorumTxnRequestV1 rewrite{{},
          {{QuorumTxnOpV1::Kind::Put,state_key,value}},{}};
      assert(store.transact(rewrite)->succeeded);
      assert(actor.submit(*receiver,*writer,3,"must-not-apply")==R::Unavailable);
      assert(!actor.identity());
    }
  }
  for (const std::string state:{"receiver","writer","genesis"}) {
    for (const bool effect:{false,true}) {
      InMemoryQuorumTxnStoreV1 store(5011);
      RewriteBeforeTxn transport(store);
      SimulatedQuorumFenceV1 actor(transport,scope,"lineage",5011,1000);
      assert(actor.initialize());
      const auto receiver=actor.grant_receiver(0,111,1);
      const auto writer=actor.grant_writer(0,222,2);
      assert(receiver && writer && actor.effect_snapshot());
      const auto state_key=prefix+state;
      auto end=state_key; end.push_back('\0');
      const auto original=store.range({state_key,end,0,1});
      assert(original && original->records.size()==1);
      transport.arm(state_key,original->records[0].value,
                    effect ? "/effect/" : "/receiver");
      if (effect) assert(actor.submit(*receiver,*writer,3,"must-not-apply")==R::Unavailable);
      else assert(!actor.grant_receiver(1,333,4));
      assert(!actor.identity());
      auto effect_end=prefix+"effect0";
      const auto effects=store.range({prefix+"effect/",effect_end,0,10});
      assert(effects && effects->records.empty());
    }
  }
}

static void missing_effect_cannot_be_recovered_or_reapplied() {
  const SimulatedFenceScopeV1 scope{71,72,73};
  const std::string prefix="/gtrader/simulated-quorum/v1/manifest/71/72/73/";
  for (const int damage:{0,1,2}) {
    InMemoryQuorumTxnStoreV1 store(5015);
    SimulatedQuorumFenceV1 actor(store,scope,"manifest",5015,1004);
    assert(actor.initialize());
    const auto receiver=actor.grant_receiver(0,111,1);
    const auto writer=actor.grant_writer(0,222,2);
    assert(receiver && writer && actor.effect_snapshot());
    assert(actor.submit(*receiver,*writer,3,"original")==SimulatedFenceSubmitV1::Applied);
    const auto identity=actor.identity();
    assert(identity);
    const auto key=prefix+"effect/3";
    if (damage!=1) assert(store.erase_for_test(key));
    if (damage!=0) {
      const QuorumTxnRequestV1 rewrite{{},
          {{QuorumTxnOpV1::Kind::Put,key,"original"}},{}};
      assert(store.transact(rewrite)->succeeded);
    }
    assert(actor.submit(*receiver,*writer,3,"original")==SimulatedFenceSubmitV1::Unavailable);
    SimulatedQuorumFenceV1 recovered(store,*identity);
    assert(!recovered.effect_snapshot() && !recovered.identity());
  }
}

static void effect_prefix_cannot_roll_back_or_diverge() {
  const SimulatedFenceScopeV1 scope{71,72,73};
  InMemoryQuorumTxnStoreV1 live(5016),empty(5016),diverged(5016);
  SwitchableStore transport(live);
  SimulatedQuorumFenceV1 first(transport,scope,"prefix",5016,1005);
  SimulatedQuorumFenceV1 old(empty,scope,"prefix",5016,1005);
  SimulatedQuorumFenceV1 other(diverged,scope,"prefix",5016,1005);
  assert(first.initialize() && old.initialize() && other.initialize());
  const auto receiver=first.grant_receiver(0,111,1);
  const auto writer=first.grant_writer(0,222,2);
  assert(receiver && writer && first.effect_snapshot());
  assert(old.grant_receiver(0,111,1) && old.grant_writer(0,222,2));
  const auto r=other.grant_receiver(0,111,1);
  const auto w=other.grant_writer(0,222,2);
  assert(r && w && other.effect_snapshot());
  assert(first.submit(*receiver,*writer,3,"original")==SimulatedFenceSubmitV1::Applied);
  const auto identity=first.identity();
  assert(identity && identity->highest_effect_count==1);
  assert(other.submit(*r,*w,3,"different")==SimulatedFenceSubmitV1::Applied);
  assert(other.submit(*r,*w,4,"later")==SimulatedFenceSubmitV1::Applied);
  for (int i=0;i<10;++i) {
    const QuorumTxnRequestV1 bump{{},
        {{QuorumTxnOpV1::Kind::Put,"/unrelated",std::to_string(i)}},{}};
    assert(empty.transact(bump)->succeeded);
  }
  SimulatedQuorumFenceV1 rollback(empty,*identity);
  assert(!rollback.recover() && !rollback.identity());
  SimulatedQuorumFenceV1 forked(diverged,*identity);
  assert(forked.recover());
  assert(!forked.effect_snapshot() && !forked.identity());
  transport.store=&diverged;
  assert(first.submit(*receiver,*writer,5,"blocked")==SimulatedFenceSubmitV1::Unavailable);
}

class BeforeEffect final : public QuorumTxnTransportV1 {
  InMemoryQuorumTxnStoreV1& store_;
public:
  std::function<void()> action;
  explicit BeforeEffect(InMemoryQuorumTxnStoreV1& store):store_(store) {}
  std::optional<QuorumTxnReplyV1> transact(
      const QuorumTxnRequestV1& request) override {
    if (action && !request.success.empty() &&
        request.success[0].kind==QuorumTxnOpV1::Kind::Put &&
        request.success[0].key.find("/effect/")!=std::string::npos) {
      auto run=std::move(action);
      action={};
      run();
    }
    return store_.transact(request);
  }
  std::optional<QuorumRangeReplyV1> range(
      const QuorumRangeRequestV1& request) override {
    return store_.range(request);
  }
};

static void concurrent_effects_require_a_verified_cut() {
  using R=SimulatedFenceSubmitV1;
  const SimulatedFenceScopeV1 scope{71,72,73};
  InMemoryQuorumTxnStoreV1 store(5017);
  BeforeEffect transport(store);
  SimulatedQuorumFenceV1 first(transport,scope,"race",5017,1006);
  assert(first.initialize());
  const auto receiver=first.grant_receiver(0,111,1);
  const auto writer=first.grant_writer(0,222,2);
  const auto identity=first.identity();
  assert(receiver && writer && identity && first.effect_snapshot());
  SimulatedQuorumFenceV1 second(store,*identity);
  assert(second.recover() && second.effect_snapshot());
  transport.action=[&] {
    assert(second.submit(*receiver,*writer,3,"first")==R::Applied);
  };
  assert(first.submit(*receiver,*writer,4,"second")==R::Unavailable);
  assert(first.submit(*receiver,*writer,3,"first")==R::Unavailable);
  const auto cut=first.effect_snapshot(1);
  assert(cut && cut->size()==1 && (*cut)[0].value=="first");
  assert(first.submit(*receiver,*writer,3,"first")==R::Replay);
  assert(first.submit(*receiver,*writer,4,"second")==R::Applied);
  const auto final=first.effect_snapshot(1);
  assert(final && final->size()==2 && (*final)[1].value=="second");
}

static void head_rewrite_cannot_authorize_an_effect() {
  const SimulatedFenceScopeV1 scope{71,72,73};
  for (const bool race:{false,true}) {
    InMemoryQuorumTxnStoreV1 store(5019);
    RewriteBeforeTxn transport(store);
    SimulatedQuorumFenceV1 actor(transport,scope,"head",5019,1008);
    assert(actor.initialize());
    const auto receiver=actor.grant_receiver(0,111,1);
    const auto writer=actor.grant_writer(0,222,2);
    assert(receiver && writer && actor.effect_snapshot());
    const std::string key="/gtrader/simulated-quorum/v1/head/71/72/73/effect-head";
    auto end=key; end.push_back('\0');
    const auto original=store.range({key,end,0,1});
    assert(original && original->records.size()==1);
    const auto value=original->records[0].value;
    if (race) transport.arm(key,value,"/effect/");
    else {
      const QuorumTxnRequestV1 rewrite{{},{{QuorumTxnOpV1::Kind::Put,key,value}},{}};
      assert(store.transact(rewrite)->succeeded);
    }
    assert(actor.submit(*receiver,*writer,3,"blocked")==
           SimulatedFenceSubmitV1::Unavailable);
    assert(!actor.identity());
  }
}
int main() {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest{};
  if (!plugin_sha256_bytes_v1(probe,digest)) {
    InMemoryQuorumTxnStoreV1 store(5018);
    SimulatedQuorumFenceV1 actor(store,{71,72,73},"no-crypto",5018,1007);
    assert(actor.initialize());
    const auto receiver=actor.grant_receiver(0,111,1);
    const auto writer=actor.grant_writer(0,222,2);
    assert(receiver && writer && actor.effect_snapshot());
    assert(actor.submit(*receiver,*writer,3,"blocked")==
           SimulatedFenceSubmitV1::Unavailable);
    return 77; // CTest reports the digest-dependent suite as skipped.
  }
  missing_effect_cannot_be_recovered_or_reapplied();
  effect_prefix_cannot_roll_back_or_diverge();
  concurrent_effects_require_a_verified_cut();
  head_rewrite_cannot_authorize_an_effect();
  authority_lineage();
  observed_grants_do_not_roll_back();
  immutable_results_do_not_replay_after_rewrite();
  grant_responses_retain_both_terms();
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
  const auto recovered_effect=uncertain.effect_snapshot();
  assert(recovered_effect && recovered_effect->size()==1);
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
         loaded->highest_writer_term==identity->highest_writer_term &&
         loaded->highest_effect_count==identity->highest_effect_count &&
         loaded->highest_effect_digest==identity->highest_effect_digest);
  auto higher=*identity;
  ++higher.highest_revision;
  assert(SimulatedQuorumIdentityFileV1::append(witness,higher));
  assert(!SimulatedQuorumIdentityFileV1::append(witness,*identity));
  auto lower_witness_term=higher;
  ++lower_witness_term.highest_revision;
  --lower_witness_term.highest_receiver_term;
  assert(!SimulatedQuorumIdentityFileV1::append(witness,lower_witness_term));
  auto altered_digest=higher;
  altered_digest.highest_effect_digest[0]^=1;
  assert(!SimulatedQuorumIdentityFileV1::append(witness,altered_digest));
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
