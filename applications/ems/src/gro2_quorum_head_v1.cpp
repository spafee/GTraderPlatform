#include "gro2_quorum_head_v1.hpp"

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/simulated_etcd_gateway_txn_v1.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sys/random.h>
#include <unistd.h>

namespace gtrader::ems::detail {
namespace {
using Head=Gro2QuorumHeadV1;
using Word=Head::Word;
using Image=Head::Image;
using Digest=Head::Digest;
using Op=runtime::QuorumTxnOpV1;
using Compare=runtime::QuorumTxnCompareV1;
using Target=Compare::Target;
using Kind=Op::Kind;
constexpr auto frame_size=Gro2FrameV1{}.size();
constexpr std::size_t token_offset=4+Image{}.size();
constexpr std::size_t idle_size=token_offset+Digest{}.size();

Word word(const Image& image,std::size_t start) noexcept {
  Word result{};
  for (std::size_t i=0;i<8;++i) result=(result<<8)|image[start+i];
  return result;
}

bool hash_matches(std::span<const std::uint8_t> input) noexcept {
  Digest digest{};
  return runtime::plugin_sha256_bytes_v1(input.first(input.size()-digest.size()),digest) &&
         std::equal(digest.begin(),digest.end(),input.end()-digest.size());
}

// G2H1 is constructed only from the verified manifest and selected cut.
// Independently check the two digests, domain, alignment and advance here.
bool bound(const Image& image,const Digest& root) noexcept {
  const auto view=std::span(image);
  const auto base=word(image,104),length=word(image,128);
  return root!=Digest{} && std::memcmp(image.data(),"G2H1\0\0\0\0",8)==0 &&
      std::equal(root.begin(),root.end(),image.begin()+8) &&
      std::memcmp(image.data()+80,"G2C1\0\0\0\0",8)==0 &&
      base && base%frame_size==0 && length%frame_size==0 &&
      length<=16384*frame_size && base<=UINT64_MAX-length &&
      (length || std::all_of(image.begin()+136,image.begin()+168,[](auto v){return !v;})) &&
      hash_matches(view.subspan<80,120>()) && hash_matches(view);
}
bool transition(Head::Change action,const Image& a,const Image& b) noexcept {
  const auto generation=word(a,40);
  if (action==Head::Change::Append)
    return std::equal(a.begin(),a.begin()+128,b.begin()) &&
           word(b,128)==word(a,128)+frame_size;
  return action==Head::Change::Rotate && generation<UINT64_MAX &&
      word(b,40)==generation+1 && word(a,128) && !word(b,128) &&
      word(b,104)==word(a,104)+word(a,128) &&
      !std::equal(a.begin()+48,a.begin()+80,b.begin()+48);
}
std::string bytes(std::span<const std::uint8_t> data) {
  return {reinterpret_cast<const char*>(data.data()),data.size()};
}
std::string namespace_key(const Digest& nonce) {
  std::string key="/gtrader/offline/gro2/v1/";
  constexpr char hex[]="0123456789abcdef";
  for (const auto byte:nonce) {
    key+=hex[byte>>4];
    key+=hex[byte&15];
  }
  return key;
}
std::unique_ptr<Head::Transport> loopback_transport(Word port) {
  runtime::EtcdGatewayConfigV1 gateway{};
  gateway.endpoint="http://127.0.0.1:"+std::to_string(port);
  gateway.allow_insecure_loopback=true;
  gateway.reuse_loopback_connection=true;
  gateway.timeout_ms=1000;
  return std::make_unique<runtime::EtcdGatewayTxnTransportV1>(std::move(gateway));
}
} // namespace

Gro2QuorumHeadV1::Gro2QuorumHeadV1(const Gro2QuorumConfigV1& config,
    const Digest& root,std::unique_ptr<Transport> transport)
    :config_(config),root_(root),transport_(std::move(transport)),
     key_(namespace_key(config.nonce)),owner_(::getpid()),
     valid_(valid(config) && root!=Digest{} && transport_!=nullptr) {}

bool Gro2QuorumHeadV1::valid(const Gro2QuorumConfigV1& config) noexcept {
  return config.cluster_id && config.port && config.port<=65535 && config.nonce!=Digest{} &&
      (!config.archive_window_ms || (!config.reserved_append && config.archive_window_ms==5000));
}

std::unique_ptr<Gro2QuorumHeadV1> Gro2QuorumHeadV1::loopback(
    const Gro2QuorumConfigV1& config,const Digest& root) {
  if (!valid(config) || config.reserved_append) return {};
  return std::make_unique<Gro2QuorumHeadV1>(config,root,loopback_transport(config.port));
}

bool Gro2QuorumHeadV1::check() const noexcept {
  return valid_ && owner_==::getpid() && !runtime::HotPathIoScopeV1::active();
}

std::optional<Gro2QuorumHeadV1::Reply> Gro2QuorumHeadV1::transact(
    const Request& request,[[maybe_unused]] Phase phase) {
  if (!check()) return std::nullopt;
  valid_=false;
  ++transactions_;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const auto start=std::chrono::steady_clock::now();
#endif
  auto reply=transport_->transact(request);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  account_gro2_quorum_transport_v1(phase,std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now()-start).count());
#endif
  if (!reply || reply->cluster_id!=config_.cluster_id || !reply->revision ||
      reply->revision<revision_ || !reply->succeeded ||
      reply->results.size()!=request.success.size()) return std::nullopt;
  for (std::size_t i=0;i<reply->results.size();++i) {
    const auto& op=request.success[i];
    const auto& result=reply->results[i];
    if (op.kind!=result.kind) return std::nullopt;
    if (op.kind==Kind::Put) {
      if (result.record || reply->revision<=revision_) return std::nullopt;
    } else {
      const auto& record=result.record;
      if (!record || record->key!=op.key || !record->version || !record->create_revision ||
          record->create_revision>record->mod_revision || record->mod_revision>reply->revision)
        return std::nullopt;
    }
  }
  revision_=reply->revision;
  valid_=true;
  return reply;
}

Gro2QuorumHeadV1::Word Gro2QuorumHeadV1::create(const Image& genesis) noexcept try {
  if (!check() || transactions_ || !bound(genesis,root_) ||
      word(genesis,40) || word(genesis,128)) { valid_=false; return 0; }
  // A read before provisioning detects a wrong endpoint before sending any Put.
  // A fresh namespace is never provisioned by the reopen path.
  const auto probe=transport_->transact({{},{{Kind::Get,key_,{}}},{}});
  ++transactions_;
  if (!probe || probe->cluster_id!=config_.cluster_id || !probe->succeeded ||
      probe->results.size()!=1 || probe->results[0].kind!=Kind::Get ||
      probe->results[0].record) { valid_=false; return 0; }
  revision_=probe->revision;
  const std::string initial="G2Q1"+bytes(genesis)+bytes(Digest{});
  const auto created=transact({{{Target::Version,key_,0,{}},
      {Target::Version,key_+"/fault",0,{}}},
      {{Kind::Put,key_,initial}},{{Kind::Get,key_,{}}}});
  valid_=false;
  return created ? created->revision : 0;
} catch (...) { valid_=false; return 0; }

bool Gro2QuorumHeadV1::matches(const Image& image) const noexcept {
  return state_.size()>=idle_size && state_.compare(0,4,"G2Q1")==0 &&
      std::memcmp(state_.data()+4,image.data(),image.size())==0;
}

bool Gro2QuorumHeadV1::open(Word creation,const Image& expected,bool writer) noexcept try {
  if (!check() || transactions_ || !creation || !bound(expected,root_)) {
    valid_=false;
    return false;
  }
  Request request{{{Target::CreateRevision,key_,creation,{}},
      {Target::Version,key_+"/fault",0,{}}},
      {{Kind::Get,key_,{}}},{{Kind::Get,key_,{}}}};
  if (config_.archive_window_ms)
    request.compares.push_back({Target::Version,key_+"/review",0,{}});
  const auto reply=transact(request);
  if (!reply) return false;
  const auto& record=*reply->results[0].record;
  state_=record.value;
  if (record.create_revision!=creation || state_.size()!=idle_size || !matches(expected)) {
    valid_=false;
    return false;
  }
  creation_=creation;
  version_=record.version;
  modified_=record.mod_revision;
  if (!writer) return true;
  Digest token{};
  if (::getentropy(token.data(),token.size())!=0 || token==Digest{} ||
      std::memcmp(state_.data()+token_offset,token.data(),token.size())==0) {
    valid_=false;
    return false;
  }
  if (!replace(state_.substr(0,token_offset)+bytes(token))) return false;
  writer_=true;
  return true;
} catch (...) { valid_=false; return false; }

bool Gro2QuorumHeadV1::replace(std::string value) {
  if (!check() || !creation_ || version_>=INT64_MAX) { valid_=false; return false; }
  // One linearization point for writer fencing, namespace-wide quarantine,
  // generation and previous head. No read-then-unconditional-Put sequence.
  Request request{{{Target::CreateRevision,key_,creation_,{}},
      {Target::Version,key_,version_,{}},{Target::Value,key_,0,state_},
      {Target::Version,key_+"/fault",0,{}}},
      {{Kind::Put,key_,value}},{{Kind::Get,key_,{}}}};
  // A delayed patrol notice can commit after open's Get without changing
  // the head. Check it atomically with the token grant. Unlike /fault,
  // /review does not revoke an already accepted handoff.
  if (!writer_ && (config_.archive_window_ms || config_.reserved_append))
    request.compares.push_back({Target::Version,key_+"/review",0,{}});
  const auto reply=transact(request,writer_ ? Phase::Prepare : Phase::Other);
  if (!reply) return false;
  ++version_;
  modified_=reply->revision;
  state_=std::move(value);
  return true;
}

bool Gro2QuorumHeadV1::current() noexcept try {
  if (!check() || !creation_ || pending_) return false;
  if (config_.archive_window_ms || config_.reserved_append) {
    // Read the head and veto at one fresh linearizable revision. The NUL
    // makes /fault inclusive. /op/, /reservation/ and the reopen-only /review
    // sort later. G2W6 reads the entire state including the receipt digest.
    // This read never grants a write, releases a lock or advances a head.
    // Reject extra keys as well as partial, stale or cross-cluster replies.
    valid_=false;
    ++transactions_;
    const runtime::QuorumRangeRequestV1 request{key_,key_+"/fault"+'\0',0,2};
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    const auto start=std::chrono::steady_clock::now();
#endif
    const auto reply=transport_->range(request);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    account_gro2_quorum_transport_v1(Phase::Observe,std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-start).count());
#endif
    if (!reply || reply->cluster_id!=config_.cluster_id || reply->revision<revision_ ||
        reply->more || reply->count!=1 || reply->records.size()!=1) return false;
    const auto& record=reply->records.front();
    if (record.key!=key_ || record.create_revision!=creation_ ||
        record.version!=version_ || record.mod_revision!=modified_ ||
        record.value!=state_) return false;
    revision_=reply->revision;
    valid_=true;
    return true;
  }
  const auto reply=transact({{{Target::Version,key_+"/fault",0,{}}},
      {{Kind::Get,key_,{}}},{{Kind::Get,key_,{}}}},Phase::Observe);
  if (!reply) return false;
  const auto& record=*reply->results[0].record;
  valid_=record.value==state_ && record.version==version_ &&
      record.create_revision==creation_ && record.mod_revision==modified_;
  return valid_;
} catch (...) { valid_=false; return false; }

bool Gro2QuorumHeadV1::prepare(Change change,std::span<const std::uint8_t> frame) noexcept try {
  if (!check() || !writer_ || pending_ || state_.size()!=idle_size) return false;
  if (change==Change::Append) {
    if (!decode_gro2(frame)) return false;
  } else if (change!=Change::Rotate || !frame.empty()) return false;
  auto intent=state_;
  intent+=static_cast<char>(change);
  if (!frame.empty()) intent+=bytes(frame);
  if (!replace(std::move(intent))) return false;
  change_=change;
  pending_=true;
  return true;
} catch (...) { valid_=false; return false; }

bool Gro2QuorumHeadV1::commit(Change change,const Image& previous,const Image& next) noexcept try {
  if (!check() || !writer_ || !pending_ || version_>=INT64_MAX ||
      change!=change_ || !matches(previous) ||
      !bound(next,root_) || !transition(change,previous,next)) {
    valid_=false;
    return false;
  }
  // The serialized WAL verifies the full active prefix and checks the
  // supplied frame byte-for-byte. At an empty cut the intent alone also
  // determines the complete new prefix digest.
  if (change==Change::Append && !word(previous,128)) {
    const auto* frame=reinterpret_cast<const std::uint8_t*>(state_.data()+idle_size+1);
    Digest digest{};
    if (state_.size()!=idle_size+1+frame_size ||
        !runtime::plugin_sha256_bytes_v1({frame,frame_size},digest) ||
        !std::equal(digest.begin(),digest.end(),next.begin()+136)) {
      valid_=false;
      return false;
    }
  }
  // Keep the immutable operation and advance the remote head in the same Txn.
  // The version of the intent is unique even across writer takeovers.
  const auto entry=key_+"/op/"+std::to_string(version_);
  auto updated=state_.substr(0,idle_size);
  std::memcpy(updated.data()+4,next.data(),next.size());
  const auto reply=transact({{{Target::CreateRevision,key_,creation_,{}},
      {Target::Version,key_,version_,{}},{Target::Value,key_,0,state_},
      {Target::Version,key_+"/fault",0,{}},{Target::Version,entry,0,{}}},
      {{Kind::Put,entry,state_+bytes(next)},{Kind::Put,key_,updated}},
      {{Kind::Get,key_,{}}}},Phase::Commit);
  if (!reply) return false;
  ++version_;
  modified_=reply->revision;
  state_=std::move(updated);
  pending_=false;
  return true;
} catch (...) { valid_=false; return false; }

void Gro2QuorumHeadV1::block_reopen() noexcept {
  if (!check() || !(config_.archive_window_ms || config_.reserved_append) || !writer_) return;
  try {
    (void)transact({{{Target::CreateRevision,key_,creation_,{}}},
        {{Kind::Put,key_+"/review","G2A1"+bytes(root_)}},{{Kind::Get,key_,{}}}});
  } catch (...) { valid_=false; }
}

void Gro2QuorumHeadV1::quarantine() noexcept {
  if (!check() || !writer_) return;
  // Do not acquire the parent publisher's lock here. It may already be
  // waiting for this request. Only the pinned, previously confirmed cluster
  // and immutable namespace can receive this veto.
  try {
    (void)transact({{{Target::CreateRevision,key_,creation_,{}}},
        {{Kind::Put,key_+"/fault","G2F1"+bytes(root_)}},{{Kind::Get,key_,{}}}});
  } catch (...) {}
  valid_=false;
}

bool Gro2QuorumHeadV1::fault(Word creation) noexcept try {
  if (!check() || transactions_ || !creation) return false;
  // Verify cluster and immutable namespace before writing. The creation
  // revision is stable across terms, so a concurrent change of writer or
  // head cannot win a race against a range-wide fault.
  const auto read=transact({{{Target::CreateRevision,key_,creation,{}}},
      {{Kind::Get,key_,{}}},{{Kind::Get,key_,{}}}});
  if (!read) return false;
  const auto& record=*read->results[0].record;
  if (record.create_revision!=creation || record.value.size()<idle_size ||
      record.value.compare(0,4,"G2Q1")!=0 ||
      std::memcmp(record.value.data()+12,root_.data(),root_.size())!=0) {
    valid_=false;
    return false;
  }
  // Invalidate even an in-flight intent. No operation removes this key.
  const auto reply=transact({{{Target::CreateRevision,key_,creation,{}}},
      {{Kind::Put,key_+"/fault","G2F1"+bytes(root_)}},{{Kind::Get,key_,{}}}});
  valid_=false;
  return reply.has_value();
} catch (...) { valid_=false; return false; }

std::unique_ptr<Gro2ReservedAppendV1> Gro2ReservedAppendV1::loopback(
    const Gro2QuorumConfigV1& config,const Digest& root) {
  if (!Head::valid(config) || !config.reserved_append) return {};
  return std::make_unique<Gro2ReservedAppendV1>(config,root,loopback_transport(config.port));
}

Gro2ReservedAppendV1::Gro2ReservedAppendV1(const Gro2QuorumConfigV1& config,
    const Digest& root,std::unique_ptr<Head::Transport> transport)
    :head_(config,root,std::move(transport)) {
  head_.key_="/gtrader/offline/gro2/reserved/v1/"+head_.key_.substr(head_.key_.rfind('/')+1);
  if (config.archive_window_ms) head_.valid_=false;
}

bool Gro2ReservedAppendV1::open(Word creation,const Image& expected,
    const Digest& receipt,bool writer) noexcept try {
  auto& h=head_;
  if (!h.check() || h.transactions_ || !creation || !bound(expected,h.root_))
    return reject();
  const auto reply=h.transact({{{Target::CreateRevision,h.key_,creation,{}},
      {Target::Version,h.key_+"/fault",0,{}},{Target::Version,h.key_+"/review",0,{}}},
      {{Kind::Get,h.key_,{}}},{{Kind::Get,h.key_,{}}}});
  if (!reply) return reject();
  const auto& record=*reply->results[0].record;
  h.state_=record.value;
  if (record.create_revision!=creation || !h.matches(expected)) return reject();
  if (word(expected,128)) {
    Digest digest{};
    if (receipt==Digest{} || h.state_.size()!=idle_size+digest.size() ||
        !runtime::plugin_sha256_bytes_v1(receipt,digest) ||
        h.state_.compare(idle_size,digest.size(),bytes(digest))!=0) return reject();
  } else if (receipt!=Digest{} || h.state_.size()!=idle_size) return reject();
  h.creation_=creation;
  h.version_=record.version;
  h.modified_=record.mod_revision;
  if (writer) {
    Digest token{};
    if (::getentropy(token.data(),token.size())!=0 || token==Digest{} ||
        h.state_.compare(token_offset,token.size(),bytes(token))==0) return reject();
    auto grant=h.state_;
    grant.replace(token_offset,token.size(),bytes(token));
    if (!h.replace(std::move(grant))) return reject();
    h.writer_=true;
  }
  stage_=Stage::Idle;
  return true;
} catch (...) { return reject(); }

bool Gro2ReservedAppendV1::reserve(const Image& previous,std::span<const std::uint8_t> proposed,
    const Image& next) noexcept try {
  if (!head_.check() || !head_.writer_ || stage_!=Stage::Idle ||
      proposed.size()<frame_size || proposed.size()>16384*frame_size ||
      proposed.size()!=word(next,128)) return reject();
  Digest digest{};
  const auto prefix=proposed.first(proposed.size()-frame_size);
  if ((!prefix.empty() && (!runtime::plugin_sha256_bytes_v1(prefix,digest) ||
       !std::equal(digest.begin(),digest.end(),previous.begin()+136))) ||
      !runtime::plugin_sha256_bytes_v1(proposed,digest) ||
      !std::equal(digest.begin(),digest.end(),next.begin()+136)) return reject();
  return reserve_bound(previous,proposed.last(frame_size),next);
} catch (...) { return reject(); }

bool Gro2ReservedAppendV1::reserve_bound(const Image& previous,
    std::span<const std::uint8_t> frame,const Image& next) noexcept try {
  auto& h=head_;
  if (!h.check() || !h.writer_ || stage_!=Stage::Idle || h.version_>=INT64_MAX ||
      !h.matches(previous) || !bound(next,h.root_) ||
      !transition(Head::Change::Append,previous,next) || frame.size()!=frame_size ||
      !decode_gro2(frame)) return reject();
  Digest digest{};
  if (::getentropy(receipt_.data(),receipt_.size())!=0 || receipt_==Digest{} ||
      !runtime::plugin_sha256_bytes_v1(receipt_,digest)) return reject();
  const auto entry=h.key_+"/reservation/"+std::to_string(h.version_+1);
  auto updated=h.state_.substr(0,idle_size);
  std::memcpy(updated.data()+4,next.data(),next.size());
  updated+=bytes(digest);
  // A reservation is evidence of an attempt, never a completed operation.
  // Both the immutable attempt and its head contain only the receipt digest.
  const auto reply=h.transact({{{Target::CreateRevision,h.key_,h.creation_,{}},
      {Target::Version,h.key_,h.version_,{}},{Target::Value,h.key_,0,h.state_},
      {Target::Version,h.key_+"/fault",0,{}},{Target::Version,entry,0,{}}},
      {{Kind::Put,entry,h.state_+bytes(frame)+updated},
       {Kind::Put,h.key_,updated}},{{Kind::Get,h.key_,{}}}},Head::Phase::Prepare);
  if (!reply) return reject();
  ++h.version_;
  h.modified_=reply->revision;
  h.state_=std::move(updated);
  stage_=Stage::Reserved;
  return true;
} catch (...) { return reject(); }

std::optional<Gro2ReservedAppendV1::Digest>
Gro2ReservedAppendV1::release(const Image& durable) noexcept {
  if (stage_!=Stage::Reserved || !head_.matches(durable) || !head_.current()) {
    reject();
    return std::nullopt;
  }
  stage_=Stage::Released;
  return receipt_;
}

bool Gro2ReservedAppendV1::confirm(const Digest& readback) noexcept {
  if (stage_!=Stage::Released || readback!=receipt_ || !head_.current()) return reject();
  receipt_={};
  stage_=Stage::Idle;
  return true;
}

bool Gro2ReservedAppendV1::prepare_rotation(const Image& previous) noexcept try {
  auto& h=head_;
  if (!h.check() || !h.writer_ || stage_!=Stage::Idle || !h.matches(previous) ||
      !word(previous,128) || h.state_.size()!=idle_size+Digest{}.size()) return reject();
  // Retain the previous receipt binding in the intent. This extra byte
  // prevents an opener from treating the intent as a reserved append.
  if (!h.replace(h.state_+static_cast<char>(Head::Change::Rotate))) return reject();
  h.pending_=true;
  h.change_=Head::Change::Rotate;
  stage_=Stage::Rotating;
  return true;
} catch (...) { return reject(); }

bool Gro2ReservedAppendV1::commit_rotation(const Image& previous,const Image& next) noexcept {
  // The ordinary two-phase commit installs the exact empty successor.
  // Its first reservation must issue an entirely new receipt.
  if (stage_!=Stage::Rotating || !head_.commit(Head::Change::Rotate,previous,next) ||
      !head_.current()) return reject();
  stage_=Stage::Idle;
  return true;
}
} // namespace gtrader::ems::detail
