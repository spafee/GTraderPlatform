#include <gtrader/runtime/simulated_quorum_fence_v1.hpp>

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace gtrader::runtime {
namespace {
using Compare=QuorumTxnCompareV1;
using Op=QuorumTxnOpV1;
using Reply=QuorumTxnReplyV1;
using Record=QuorumTxnRecordV1;

void append_u64(std::string& bytes,std::uint64_t value) {
  for (int shift=56;shift>=0;shift-=8)
    bytes.push_back(static_cast<char>(value>>shift));
}
std::uint64_t read_u64(std::string_view bytes,std::size_t at) {
  std::uint64_t value{};
  for (int i=0;i<8;++i)
    value=(value<<8)|static_cast<unsigned char>(bytes[at+i]);
  return value;
}
std::string state_bytes(std::uint64_t term,std::uint64_t id) {
  std::string value;
  append_u64(value,term); append_u64(value,id);
  return value;
}
bool immutable_record(const Record& record,std::uint64_t revision) {
  return record.version==1 && record.create_revision &&
      record.create_revision==record.mod_revision &&
      record.mod_revision<=revision;
}
bool valid_state(const Record& record,std::uint64_t genesis_revision,
                 std::uint64_t revision) {
  if (record.value.size()!=16 || !genesis_revision ||
      record.create_revision!=genesis_revision ||
      record.mod_revision<record.create_revision ||
      record.mod_revision>revision) return false;
  const auto term=read_u64(record.value,0);
  const auto owner=read_u64(record.value,8);
  // Each grant writes exactly once and advances the term by one.
  if (term==std::numeric_limits<std::uint64_t>::max() ||
      (term==0)!=(owner==0) || record.version!=term+1 ||
      record.mod_revision-record.create_revision<term) return false;
  return term ? record.mod_revision>record.create_revision :
                record.mod_revision==record.create_revision;
}
bool valid_result(const Reply& reply,const QuorumTxnRequestV1& request) {
  const auto& operations=reply.succeeded ? request.success : request.failure;
  if (reply.results.size()!=operations.size()) return false;
  for (std::size_t i=0;i<operations.size();++i)
    if (reply.results[i].kind!=operations[i].kind ||
        (operations[i].kind==Op::Kind::Put && reply.results[i].record))
      return false;
  return true;
}
bool valid_namespace(std::string_view value) {
  if (value.empty() || value.size()>64) return false;
  for (unsigned char c:value)
    if (!(c>='0' && c<='9') && !(c>='A' && c<='Z') &&
        !(c>='a' && c<='z') && c!='-' && c!='_') return false;
  return true;
}
std::string key(std::string_view prefix,std::string_view suffix) {
  return std::string(prefix)+std::string(suffix);
}
Compare version_zero(std::string name) {
  return {Compare::Target::Version,std::move(name),0,{}};
}
Compare version_equals(std::string name,std::uint64_t version) {
  return {Compare::Target::Version,std::move(name),version,{}};
}
Compare value_equals(std::string name,std::string value) {
  return {Compare::Target::Value,std::move(name),0,std::move(value)};
}
Compare create_equals(std::string name,std::uint64_t revision) {
  return {Compare::Target::CreateRevision,std::move(name),revision,{}};
}
Op get(std::string name) { return {Op::Kind::Get,std::move(name),{}}; }
Op put(std::string name,std::string value) {
  return {Op::Kind::Put,std::move(name),std::move(value)};
}
bool exact_record(const QuorumTxnOpResultV1& result,
                  std::string_view expected_key) {
  return result.kind==Op::Kind::Get && result.record &&
      result.record->key==expected_key && result.record->version &&
      result.record->create_revision && result.record->mod_revision;
}
} // namespace

std::optional<Reply> InMemoryQuorumTxnStoreV1::transact(
    const QuorumTxnRequestV1& request) {
  const std::lock_guard lock(mutex_);
  bool matched=true;
  for (const auto& compare:request.compares) {
    if (compare.key.empty()) return std::nullopt;
    const auto found=records_.find(compare.key);
    const auto number=found==records_.end() ? 0 :
        compare.target==Compare::Target::Version ? found->second.version :
        found->second.create_revision;
    if (compare.target==Compare::Target::Value) {
      if (found==records_.end() || found->second.value!=compare.value)
        matched=false;
    } else if (number!=compare.number) matched=false;
  }
  const auto& operations=matched ? request.success : request.failure;
  bool writes=false;
  for (const auto& operation:operations) {
    if (operation.key.empty()) return std::nullopt;
    writes|=operation.kind==Op::Kind::Put;
  }
  if (writes && revision_==std::numeric_limits<std::uint64_t>::max())
    return std::nullopt;
  if (writes) ++revision_;
  Reply reply{cluster_id_,revision_,matched,{}};
  for (const auto& operation:operations) {
    if (operation.kind==Op::Kind::Put) {
      const auto found=records_.find(operation.key);
      if (found==records_.end())
        records_.emplace(operation.key,Record{operation.key,operation.value,
                                             1,revision_,revision_});
      else {
        found->second.value=operation.value;
        ++found->second.version;
        found->second.mod_revision=revision_;
      }
      reply.results.push_back({Op::Kind::Put,std::nullopt});
    } else {
      const auto found=records_.find(operation.key);
      reply.results.push_back({Op::Kind::Get,
          found==records_.end() ? std::nullopt :
          std::optional<Record>{found->second}});
    }
  }
  if (writes) history_[revision_]=records_;
  return reply;
}

std::optional<QuorumRangeReplyV1> InMemoryQuorumTxnStoreV1::range(
    const QuorumRangeRequestV1& request) {
  const std::lock_guard lock(mutex_);
  if (request.begin.empty() || request.end<=request.begin ||
      !request.limit || request.limit>4096 ||
      request.revision>revision_) return std::nullopt;
  const auto revision=request.revision ? request.revision : revision_;
  const auto history=history_.find(revision);
  if (history==history_.end()) return std::nullopt;
  const auto& records=history->second;
  QuorumRangeReplyV1 reply{cluster_id_,revision,0,false,{}};
  for (auto it=records.lower_bound(request.begin);
       it!=records.end() && it->first<request.end;++it) {
    ++reply.count;
    if (reply.records.size()<request.limit) reply.records.push_back(it->second);
    else reply.more=true;
  }
  return reply;
}

bool InMemoryQuorumTxnStoreV1::erase_for_test(std::string_view name) {
  const std::lock_guard lock(mutex_);
  if (revision_==std::numeric_limits<std::uint64_t>::max() ||
      records_.erase(std::string(name))!=1) return false;
  history_[++revision_]=records_;
  return true;
}

SimulatedQuorumFenceV1::SimulatedQuorumFenceV1(
    QuorumTxnTransportV1& transport,SimulatedFenceScopeV1 scope,
    std::string_view namespace_id,std::uint64_t cluster_id,
    std::uint64_t genesis_nonce,Persist persist)
    :transport_(transport),persist_(std::move(persist)),scope_(scope),
     namespace_id_(namespace_id),
     genesis_nonce_(genesis_nonce),cluster_id_(cluster_id) {
  healthy_=valid_namespace(namespace_id) && scope.tenant_id &&
      scope.producer_id && scope.partition_key && cluster_id && genesis_nonce;
  if (!healthy_) return;
  prefix_="/gtrader/simulated-quorum/v1/"+std::string(namespace_id)+"/"+
      std::to_string(scope.tenant_id)+"/"+
      std::to_string(scope.producer_id)+"/"+
      std::to_string(scope.partition_key)+"/";
  append_u64(genesis_,scope.tenant_id);
  append_u64(genesis_,scope.producer_id);
  append_u64(genesis_,scope.partition_key);
  append_u64(genesis_,genesis_nonce);
}

SimulatedQuorumFenceV1::SimulatedQuorumFenceV1(
    QuorumTxnTransportV1& transport,const SimulatedQuorumIdentityV1& identity,
    Persist persist)
    :SimulatedQuorumFenceV1(transport,identity.scope,identity.namespace_id,
                            identity.cluster_id,identity.genesis_nonce,
                            std::move(persist)) {
  if (!identity.genesis_create_revision || !identity.highest_revision ||
      identity.highest_revision<identity.genesis_create_revision)
    healthy_=false;
  genesis_create_revision_=identity.genesis_create_revision;
  observed_revision_=identity.highest_revision;
  observed_receiver_term_=identity.highest_receiver_term;
  observed_writer_term_=identity.highest_writer_term;
}

bool SimulatedQuorumFenceV1::accept(const Reply& reply) {
  if (!healthy_ || reply.cluster_id!=cluster_id_ || !reply.revision ||
      reply.revision<observed_revision_) {
    healthy_=false; return false;
  }
  observed_revision_=reply.revision;
  return true;
}

bool SimulatedQuorumFenceV1::persist_identity() {
  if (!healthy_ || !genesis_create_revision_) return false;
  if (!persist_) return true; // Deterministic protocol tests only.
  const SimulatedQuorumIdentityV1 value{scope_,namespace_id_,cluster_id_,
      genesis_nonce_,genesis_create_revision_,observed_revision_,
      observed_receiver_term_,observed_writer_term_};
  if (persist_(value)) return true;
  healthy_=false;
  return false;
}

bool SimulatedQuorumFenceV1::reconcile_initialization() {
  if (!healthy_ || genesis_create_revision_) return false;
  const QuorumTxnRequestV1 request{{},
      {get(key(prefix_,"genesis")),get(key(prefix_,"receiver")),
       get(key(prefix_,"writer"))},{}};
  const auto reply=transport_.transact(request);
  if (!reply) return false;
  if (!accept(*reply) || !valid_result(*reply,request) ||
      !reply->succeeded ||
      !exact_record(reply->results[0],key(prefix_,"genesis")) ||
      !exact_record(reply->results[1],key(prefix_,"receiver")) ||
      !exact_record(reply->results[2],key(prefix_,"writer"))) {
    healthy_=false; return false;
  }
  const auto& genesis=*reply->results[0].record;
  const auto& receiver=*reply->results[1].record;
  const auto& writer=*reply->results[2].record;
  if (genesis.value!=genesis_ || !immutable_record(genesis,reply->revision) ||
      receiver.create_revision!=genesis.create_revision ||
      writer.create_revision!=genesis.create_revision ||
      receiver.version!=1 || writer.version!=1 ||
      receiver.mod_revision!=genesis.create_revision ||
      writer.mod_revision!=genesis.create_revision ||
      receiver.value!=state_bytes(0,0) ||
      writer.value!=state_bytes(0,0)) {
    healthy_=false; return false;
  }
  genesis_create_revision_=genesis.create_revision;
  return persist_identity();
}

bool SimulatedQuorumFenceV1::initialize() {
  if (!healthy_ || genesis_create_revision_) return false;
  const auto genesis_key=key(prefix_,"genesis");
  const auto receiver_key=key(prefix_,"receiver");
  const auto writer_key=key(prefix_,"writer");
  const QuorumTxnRequestV1 request{
      {version_zero(genesis_key),version_zero(receiver_key),
       version_zero(writer_key)},
      {put(genesis_key,genesis_),put(receiver_key,state_bytes(0,0)),
       put(writer_key,state_bytes(0,0))},{}};
  const auto reply=transport_.transact(request);
  if (!reply) return reconcile_initialization();
  if (!accept(*reply) || !valid_result(*reply,request)) {
    healthy_=false; return false;
  }
  if (!reply->succeeded) return reconcile_initialization();
  genesis_create_revision_=reply->revision;
  return persist_identity();
}

bool SimulatedQuorumFenceV1::recover() {
  return read_state().has_value();
}

std::optional<SimulatedQuorumIdentityV1>
SimulatedQuorumFenceV1::identity() const {
  if (!healthy_ || !genesis_create_revision_) return std::nullopt;
  return SimulatedQuorumIdentityV1{scope_,namespace_id_,cluster_id_,
      genesis_nonce_,genesis_create_revision_,observed_revision_,
      observed_receiver_term_,observed_writer_term_};
}

std::optional<std::vector<Record>> SimulatedQuorumFenceV1::read_state() {
  if (!healthy_ || !genesis_create_revision_) return std::nullopt;
  const QuorumTxnRequestV1 request{{},
      {get(key(prefix_,"genesis")),get(key(prefix_,"receiver")),
       get(key(prefix_,"writer"))},{}};
  const auto reply=transport_.transact(request);
  if (!reply || !accept(*reply) || !valid_result(*reply,request) ||
      !reply->succeeded ||
      !exact_record(reply->results[0],key(prefix_,"genesis")) ||
      !exact_record(reply->results[1],key(prefix_,"receiver")) ||
      !exact_record(reply->results[2],key(prefix_,"writer"))) {
    healthy_=false; return std::nullopt;
  }
  const auto& genesis=*reply->results[0].record;
  if (genesis.value!=genesis_ ||
      !immutable_record(genesis,reply->revision) ||
      genesis.create_revision!=genesis_create_revision_ ||
      !valid_state(*reply->results[1].record,genesis_create_revision_,reply->revision) ||
      !valid_state(*reply->results[2].record,genesis_create_revision_,reply->revision)) {
    healthy_=false; return std::nullopt;
  }
  const auto receiver_term=read_u64(reply->results[1].record->value,0);
  const auto writer_term=read_u64(reply->results[2].record->value,0);
  if (receiver_term<observed_receiver_term_ ||
      writer_term<observed_writer_term_) {
    healthy_=false; return std::nullopt;
  }
  observed_receiver_term_=receiver_term;
  observed_writer_term_=writer_term;
  if (!persist_identity()) return std::nullopt;
  return std::vector<Record>{genesis,*reply->results[1].record,
                             *reply->results[2].record};
}

std::optional<SimulatedFenceTokenV1>
SimulatedQuorumFenceV1::grant_receiver_or_writer(
    bool receiver,std::uint64_t expected_term,std::uint64_t id,
    std::uint64_t request_id) {
  if (!healthy_ || !genesis_create_revision_ || !id || !request_id ||
      expected_term>=std::numeric_limits<std::uint64_t>::max()-1)
    return std::nullopt;
  const auto state=read_state();
  if (!state) return std::nullopt;
  const auto& current=(*state)[receiver ? 1 : 2];
  const auto new_state=state_bytes(expected_term+1,id);
  const auto state_key=key(prefix_,receiver ? "receiver" : "writer");
  const auto other_key=key(prefix_,receiver ? "writer" : "receiver");
  const auto& other=(*state)[receiver ? 2 : 1];
  const auto observe_pair=[&](const Record& current_state,
                              const Record& other_state) {
    const auto current_term=read_u64(current_state.value,0);
    const auto other_term=read_u64(other_state.value,0);
    observed_receiver_term_=receiver ? current_term : other_term;
    observed_writer_term_=receiver ? other_term : current_term;
    return persist_identity();
  };
  const auto result_key=key(prefix_,receiver ? "grant/receiver/" :
                                    "grant/writer/")+std::to_string(request_id);
  if (read_u64(current.value,0)!=expected_term) {
    const QuorumTxnRequestV1 lookup{{},
        {get(key(prefix_,"genesis")),get(state_key),get(result_key),
         get(other_key)},{}};
    const auto previous=transport_.transact(lookup);
    if (!previous || !accept(*previous) ||
        !valid_result(*previous,lookup) || !previous->succeeded ||
        !exact_record(previous->results[0],key(prefix_,"genesis")) ||
        !exact_record(previous->results[1],state_key) ||
        !exact_record(previous->results[3],other_key)) {
      healthy_=false; return std::nullopt;
    }
    const auto& genesis=*previous->results[0].record;
    if (genesis.value!=genesis_ || !immutable_record(genesis,previous->revision) ||
        genesis.create_revision!=genesis_create_revision_ ||
        !valid_state(*previous->results[1].record,genesis_create_revision_,
                     previous->revision) ||
        !valid_state(*previous->results[3].record,genesis_create_revision_,
                     previous->revision) ||
        read_u64(previous->results[1].record->value,0)<
            (receiver ? observed_receiver_term_ : observed_writer_term_) ||
        read_u64(previous->results[3].record->value,0)<
            (receiver ? observed_writer_term_ : observed_receiver_term_)) {
      healthy_=false; return std::nullopt;
    }
    if (!observe_pair(*previous->results[1].record,
                      *previous->results[3].record)) return std::nullopt;
    const auto& result=previous->results[2].record;
    if (result && (result->key!=result_key ||
                   !immutable_record(*result,previous->revision))) {
      healthy_=false; return std::nullopt;
    }
    if (!result || result->value!=new_state ||
        previous->results[1].record->value!=new_state)
      return std::nullopt;
    return SimulatedFenceTokenV1{scope_,expected_term+1,id};
  }
  const QuorumTxnRequestV1 request{
      {value_equals(key(prefix_,"genesis"),genesis_),
       create_equals(key(prefix_,"genesis"),genesis_create_revision_),
       version_equals(key(prefix_,"genesis"),1),
       create_equals(state_key,genesis_create_revision_),
       version_equals(state_key,current.version),
       value_equals(state_key,current.value),
       create_equals(other_key,genesis_create_revision_),
       version_equals(other_key,other.version),
       value_equals(other_key,other.value),version_zero(result_key)},
      {put(state_key,new_state),put(result_key,new_state)},
      {get(key(prefix_,"genesis")),get(state_key),get(result_key),get(other_key)}};
  const auto reply=transport_.transact(request);
  if (!reply) return std::nullopt;
  if (!accept(*reply) || !valid_result(*reply,request)) {
    healthy_=false; return std::nullopt;
  }
  if (!reply->succeeded) {
    const auto genesis_key=key(prefix_,"genesis");
    if (!exact_record(reply->results[0],genesis_key) ||
        !exact_record(reply->results[1],state_key) ||
        !exact_record(reply->results[3],other_key) ||
        reply->results[0].record->value!=genesis_ ||
        reply->results[0].record->create_revision!=genesis_create_revision_ ||
        !immutable_record(*reply->results[0].record,reply->revision) ||
        !valid_state(*reply->results[1].record,genesis_create_revision_,reply->revision) ||
        !valid_state(*reply->results[3].record,genesis_create_revision_,reply->revision) ||
        read_u64(reply->results[1].record->value,0)<
            (receiver ? observed_receiver_term_ : observed_writer_term_) ||
        read_u64(reply->results[3].record->value,0)<
            (receiver ? observed_writer_term_ : observed_receiver_term_) ||
        (reply->results[2].record &&
         (reply->results[2].record->key!=result_key ||
          !immutable_record(*reply->results[2].record,reply->revision))))
      healthy_=false;
    else
      (void)observe_pair(*reply->results[1].record,*reply->results[3].record);
    return std::nullopt;
  }
  if (receiver) observed_receiver_term_=expected_term+1;
  else observed_writer_term_=expected_term+1;
  if (!persist_identity()) return std::nullopt;
  return SimulatedFenceTokenV1{scope_,expected_term+1,id};
}

std::optional<SimulatedFenceTokenV1> SimulatedQuorumFenceV1::grant_receiver(
    std::uint64_t expected_term,std::uint64_t receiver_id,
    std::uint64_t request_id) {
  return grant_receiver_or_writer(true,expected_term,receiver_id,request_id);
}

std::optional<SimulatedWriterFenceTokenV1> SimulatedQuorumFenceV1::grant_writer(
    std::uint64_t expected_term,std::uint64_t writer_id,
    std::uint64_t request_id) {
  const auto result=grant_receiver_or_writer(false,expected_term,writer_id,
                                              request_id);
  if (!result) return std::nullopt;
  return SimulatedWriterFenceTokenV1{result->scope,result->term,
                                    result->owner_id};
}

SimulatedFenceSubmitV1 SimulatedQuorumFenceV1::submit(
    const SimulatedFenceTokenV1& receiver,
    const SimulatedWriterFenceTokenV1& writer,
    std::uint64_t operation_id,std::string_view payload) {
  using Result=SimulatedFenceSubmitV1;
  if (!healthy_ || !genesis_create_revision_ ||
      receiver.scope!=scope_ || writer.scope!=scope_ ||
      !receiver.term || receiver.term==std::numeric_limits<std::uint64_t>::max() ||
      !receiver.owner_id || !writer.term ||
      writer.term==std::numeric_limits<std::uint64_t>::max() ||
      !writer.writer_id || !operation_id || payload.empty() ||
      payload.size()>1024) return Result::Unavailable;
  // A restored authority must never revive a grant older than this
  // actor's independently retained witness, even if its revision increased.
  if (receiver.term<observed_receiver_term_ ||
      writer.term<observed_writer_term_) return Result::Fenced;
  if (receiver.term!=prepared_receiver_term_ ||
      receiver.owner_id!=prepared_receiver_id_) {
    const auto state=read_state();
    if (!state) return Result::Unavailable;
    return (*state)[1].value!=state_bytes(receiver.term,receiver.owner_id) ?
        Result::Fenced : Result::Unavailable;
  }
  const auto genesis_key=key(prefix_,"genesis");
  const auto receiver_key=key(prefix_,"receiver");
  const auto writer_key=key(prefix_,"writer");
  const auto effect_key=key(prefix_,"effect/")+std::to_string(operation_id);
  const QuorumTxnRequestV1 request{
      {value_equals(genesis_key,genesis_),
       create_equals(genesis_key,genesis_create_revision_),
       version_equals(genesis_key,1),
       create_equals(receiver_key,genesis_create_revision_),
       version_equals(receiver_key,receiver.term+1),
       value_equals(receiver_key,state_bytes(receiver.term,receiver.owner_id)),
       create_equals(writer_key,genesis_create_revision_),
       version_equals(writer_key,writer.term+1),
       value_equals(writer_key,state_bytes(writer.term,writer.writer_id)),
       version_zero(effect_key)},
      {put(effect_key,std::string(payload))},
      {get(genesis_key),get(receiver_key),get(writer_key),get(effect_key)}};
  const auto reply=transport_.transact(request);
  if (!reply) return Result::Unavailable;
  if (!accept(*reply) || !valid_result(*reply,request)) {
    healthy_=false; return Result::Unavailable;
  }
  if (reply->succeeded) {
    observed_receiver_term_=std::max(observed_receiver_term_,receiver.term);
    observed_writer_term_=std::max(observed_writer_term_,writer.term);
    return persist_identity() ? Result::Applied : Result::Unavailable;
  }
  if (!exact_record(reply->results[0],genesis_key) ||
      !exact_record(reply->results[1],receiver_key) ||
      !exact_record(reply->results[2],writer_key)) {
    healthy_=false; return Result::Unavailable;
  }
  if (reply->results[0].record->value!=genesis_ ||
      reply->results[0].record->create_revision!=genesis_create_revision_ ||
      !immutable_record(*reply->results[0].record,reply->revision) ||
      !valid_state(*reply->results[1].record,genesis_create_revision_,reply->revision) ||
      !valid_state(*reply->results[2].record,genesis_create_revision_,reply->revision)) {
    healthy_=false; return Result::Unavailable;
  }
  const auto receiver_term=read_u64(reply->results[1].record->value,0);
  const auto writer_term=read_u64(reply->results[2].record->value,0);
  if (receiver_term<observed_receiver_term_ ||
      writer_term<observed_writer_term_) {
    healthy_=false; return Result::Unavailable;
  }
  observed_receiver_term_=receiver_term;
  observed_writer_term_=writer_term;
  if (!persist_identity()) return Result::Unavailable;
  if (reply->results[1].record->value!=
          state_bytes(receiver.term,receiver.owner_id) ||
      reply->results[2].record->value!=
          state_bytes(writer.term,writer.writer_id)) return Result::Fenced;
  const auto& prior=reply->results[3].record;
  if (!prior) return Result::Unavailable;
  if (prior->key!=effect_key || !immutable_record(*prior,reply->revision)) {
    healthy_=false; return Result::Unavailable;
  }
  return prior->value==payload ? Result::Replay : Result::Conflict;
}

std::optional<std::vector<Record>> SimulatedQuorumFenceV1::effect_snapshot(
    std::uint64_t page_limit,std::uint64_t max_effects) {
  if (!healthy_ || !genesis_create_revision_ || !page_limit ||
      page_limit>512 || !max_effects || max_effects>65536)
    return std::nullopt;
  const auto state=read_state();
  if (!state) return std::nullopt;
  const auto receiver_state=(*state)[1].value;
  const auto revision=observed_revision_;
  const auto effect_prefix=key(prefix_,"effect/");
  const auto end=key(prefix_,"effect0");
  std::string begin=effect_prefix;
  std::vector<Record> effects;
  for (;;) {
    const auto reply=transport_.range({begin,end,revision,page_limit});
    if (!reply || reply->cluster_id!=cluster_id_ ||
        reply->revision<revision || reply->records.size()>page_limit ||
        reply->count<reply->records.size() ||
        (reply->more && (reply->records.size()!=page_limit ||
                         reply->count<=reply->records.size())) ||
        (!reply->more && reply->count!=reply->records.size())) {
      healthy_=false; return std::nullopt;
    }
    for (const auto& record:reply->records) {
      if (record.key.size()<=effect_prefix.size()) {
        healthy_=false; return std::nullopt;
      }
      const auto suffix=std::string_view(record.key).substr(effect_prefix.size());
      std::uint64_t operation_id{};
      const auto parsed=std::from_chars(suffix.data(),
                                        suffix.data()+suffix.size(),
                                        operation_id);
      if (record.key<begin || record.key>=end ||
          record.key.rfind(effect_prefix,0)!=0 ||
          suffix.empty() || suffix.front()=='0' || !operation_id ||
          parsed.ec!=std::errc{} ||
          parsed.ptr!=suffix.data()+suffix.size() ||
          record.version!=1 || !record.create_revision ||
          record.mod_revision!=record.create_revision ||
          record.mod_revision>revision || record.value.empty() ||
          record.value.size()>1024 || effects.size()>=max_effects ||
          (!effects.empty() && record.key<=effects.back().key)) {
        healthy_=false; return std::nullopt;
      }
      effects.push_back(record);
    }
    if (!reply->more) break;
    if (reply->records.empty()) { healthy_=false; return std::nullopt; }
    begin=reply->records.back().key;
    begin.push_back('\0');
  }
  // A genesis replacement after the fixed-revision read must not be accepted.
  const auto after=read_state();
  if (!after || (*after)[1].value!=receiver_state) return std::nullopt;
  std::sort(effects.begin(),effects.end(),[](const Record& a,const Record& b) {
    return a.mod_revision<b.mod_revision;
  });
  for (std::size_t i=1;i<effects.size();++i)
    if (effects[i-1].mod_revision>=effects[i].mod_revision) {
      healthy_=false; return std::nullopt;
    }
  prepared_receiver_term_=read_u64(receiver_state,0);
  prepared_receiver_id_=read_u64(receiver_state,8);
  return effects;
}

} // namespace gtrader::runtime
