#include <gtrader/execution_flow/materialized_baseline_format_v1.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMaxFile=8*1024*1024;
constexpr std::size_t kSealSize=16;
constexpr std::size_t kMaxSources=256,kMaxCorrections=4096;
constexpr std::size_t kMaxLots=65535,kMaxScopes=65535,kMaxTokens=65535;
constexpr std::size_t kMaxIdentities=65535;

bool valid_path(const std::filesystem::path& path) {
  return !path.empty() && path.is_absolute() &&
      path.lexically_normal()==path && path.native().size()<=4096 &&
      path.native().find('\0')==std::string::npos;
}
void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    bytes.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint32_t crc32(const std::uint8_t* data,std::size_t size) {
  std::uint32_t running=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return ~running;
}
bool same_stat(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
      a.st_size==b.st_size &&
#ifdef __APPLE__
      a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
      a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool named(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat at_path{};
  return ::fstat(fd,&info)==0 && S_ISREG(info.st_mode) &&
      ::lstat(path.c_str(),&at_path)==0 && S_ISREG(at_path.st_mode) &&
      info.st_dev==at_path.st_dev && info.st_ino==at_path.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),
                      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::write(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool put_path(Bytes& bytes,const std::filesystem::path& path) {
  if (!valid_path(path)) return false;
  const auto& name=path.native();
  put(bytes,name.size(),2);
  bytes.insert(bytes.end(),name.begin(),name.end());
  return true;
}
void put_cut(Bytes& bytes,const MaterializedCutV1& cut) {
  for (const auto value:cut) put(bytes,value,8);
}
bool put_bound(Bytes& bytes,const MaterializedBoundFileV1& file) {
  if (!put_path(bytes,file.path)) return false;
  put_cut(bytes,file.cut);
  return true;
}
struct Reader {
  const Bytes& bytes;
  std::size_t at{},end{};
  bool okay{true};
  std::uint64_t integer(std::size_t width) {
    if (!okay || width>8 || at>end || width>end-at) {
      okay=false;return 0;
    }
    std::uint64_t result{};
    for (std::size_t i=0;i<width;++i) result=(result<<8U)|bytes[at++];
    return result;
  }
  std::filesystem::path path() {
    const auto size=integer(2);
    if (!okay || !size || size>4096 || size>end-at) {
      okay=false;return {};
    }
    const std::string name(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+size));
    at+=static_cast<std::size_t>(size);
    std::filesystem::path result(name);
    if (!valid_path(result)) okay=false;
    return result;
  }
  MaterializedCutV1 cut() {
    MaterializedCutV1 result{};
    for (auto& value:result) value=integer(8);
    return result;
  }
  MaterializedBoundFileV1 bound() { return {path(),cut()}; }
};
bool valid_bound(const MaterializedBoundFileV1& file) {
  return valid_path(file.path) && file.cut[0] && file.cut[1] &&
      file.cut[2]<=static_cast<std::uint64_t>(LLONG_MAX) &&
      file.cut[3]<=UINT32_MAX;
}
bool matches_prefix(const MaterializedBoundFileV1& file) {
  if (!valid_bound(file)) return false;
  const int fd=::open(file.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  bool okay=named(fd,file.path,before) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_dev)==file.cut[0] &&
      static_cast<std::uint64_t>(before.st_ino)==file.cut[1] &&
      static_cast<std::uint64_t>(before.st_size)>=file.cut[2];
  std::array<std::uint8_t,8192> buffer{};
  std::uint64_t offset{};
  std::uint32_t running=0xffffffffU;
  while (okay && offset<file.cut[2]) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),file.cut[2]-offset));
    const auto n=::pread(fd,buffer.data(),count,static_cast<off_t>(offset));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { okay=false;break; }
    for (ssize_t i=0;i<n;++i) {
      running^=buffer[static_cast<std::size_t>(i)];
      for (int bit=0;bit<8;++bit)
        running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
    }
    offset+=static_cast<std::uint64_t>(n);
  }
  okay=okay && named(fd,file.path,after) && same_stat(before,after) &&
      ~running==static_cast<std::uint32_t>(file.cut[3]);
  ::close(fd);
  return okay;
}
auto source_key(const ActiveSourcePrefixCutV1& source) {
  return std::tuple{source.stream.tenant_id,source.stream.producer_id,
      source.stream.partition_key,source.stream.epoch,source.path,
      source.device,source.inode,source.byte_size,source.crc32,
      source.classified_sequence};
}
bool valid_payload(const MaterializedBaselinePayloadV1& payload) {
  if (!valid_bound(payload.risk_checkpoint) ||
      !valid_bound(payload.position_checkpoint) ||
      !valid_bound(payload.oms) || !valid_bound(payload.risk) ||
      payload.correction_evidence.size()>kMaxCorrections ||
      payload.lots.size()>kMaxLots ||
      payload.execution_identities.size()>kMaxIdentities ||
      payload.correction_identities.size()>kMaxIdentities ||
      payload.correction_revisions.size()>kMaxIdentities ||
      payload.risk_scopes.size()>kMaxScopes ||
      payload.risk_tokens.size()>kMaxTokens)
    return false;
  std::filesystem::path prior;
  for (const auto& file:payload.correction_evidence) {
    if (!valid_bound(file) || (!prior.empty() && prior>=file.path))
      return false;
    prior=file.path;
  }
  std::set<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>> scopes;
  for (std::size_t i=0;i<payload.lots.size();++i) {
    const auto& item=payload.lots[i];
    const auto key=std::tuple{item.tenant_id,item.account_id,item.instrument_id};
    if (!item.tenant_id || !item.account_id || !item.instrument_id ||
        (i && !(std::tuple{payload.lots[i-1].tenant_id,
                          payload.lots[i-1].account_id,
                          payload.lots[i-1].instrument_id}<key)))
      return false;
  }
  const auto valid_identities=[](
      const std::vector<MaterializedFactIdentityV1>& identities) {
    for (std::size_t i=0;i<identities.size();++i) {
      const auto& item=identities[i];
      if (!item.tenant_id || !item.venue_id || !item.venue_session_id ||
          !item.fact_id || (i && !(identities[i-1]<item))) return false;
    }
    return true;
  };
  if (!valid_identities(payload.execution_identities) ||
      !valid_identities(payload.correction_identities)) return false;
  for (std::size_t i=0;i<payload.correction_revisions.size();++i) {
    const auto& item=payload.correction_revisions[i];
    if (!item.tenant_id || !item.venue_id || !item.venue_session_id ||
        !item.execution_id || !item.correction_id ||
        item.predecessor_revision>=item.revision ||
        (i && !(payload.correction_revisions[i-1]<item))) return false;
  }
  for (std::size_t i=0;i<payload.risk_scopes.size();++i) {
    const auto& item=payload.risk_scopes[i];
    const auto key=std::tuple{item.tenant_id,item.account_id,item.instrument_id};
    if (!item.tenant_id || !item.account_id || !item.instrument_id ||
        !item.maximum_lots ||
        (i && !(std::tuple{payload.risk_scopes[i-1].tenant_id,
                        payload.risk_scopes[i-1].account_id,
                        payload.risk_scopes[i-1].instrument_id}<key)))
      return false;
    scopes.insert(key);
  }
  for (std::size_t i=0;i<payload.risk_tokens.size();++i) {
    const auto& item=payload.risk_tokens[i];
    if (!item.token || !item.tenant_id || !item.account_id ||
        !item.instrument_id || !item.command_id || !item.intent_id ||
        !item.open_lots || item.remaining_lots>item.open_lots ||
        item.cancelled_pending_late_fill>item.open_lots ||
        (i && payload.risk_tokens[i-1].token>=item.token) ||
        !scopes.contains({item.tenant_id,item.account_id,item.instrument_id}))
      return false;
  }
  return true;
}
bool evidence_matches(const MaterializedBaselinePayloadV1& payload) {
  if (!matches_prefix(payload.risk_checkpoint) ||
      !matches_prefix(payload.position_checkpoint) ||
      !matches_prefix(payload.oms) || !matches_prefix(payload.risk))
    return false;
  for (const auto& file:payload.correction_evidence)
    if (!matches_prefix(file)) return false;
  return true;
}
bool proof_matches(const RetiredLineageProofV1& proof,
                   const std::array<MaterializedBoundFileV1,4>& bindings,
                   const std::vector<ActiveSourcePrefixCutV1>& covered) {
  if (bindings[0].path!=proof.transition_path() ||
      bindings[0].cut!=proof.transition_cut() ||
      bindings[1].path!=proof.history_path() ||
      bindings[1].cut!=proof.history_cut() ||
      bindings[2].path!=proof.current_path() ||
      bindings[2].cut!=proof.current_cut() ||
      bindings[3].path!=proof.archive_path() ||
      bindings[3].cut!=proof.archive_cut() ||
      covered.size()!=proof.covered_cuts().size()) return false;
  for (std::size_t i=0;i<covered.size();++i)
    if (source_key(covered[i])!=source_key(proof.covered_cuts()[i]))
      return false;
  return true;
}
void put_source(Bytes& bytes,const ActiveSourcePrefixCutV1& source) {
  for (const auto value:{source.stream.tenant_id,source.stream.producer_id,
                         source.stream.partition_key,source.stream.epoch})
    put(bytes,value,8);
  (void)put_path(bytes,source.path);
  put(bytes,source.device,8);put(bytes,source.inode,8);
  put(bytes,source.byte_size,8);put(bytes,source.crc32,4);
  put(bytes,source.classified_sequence,8);
}
ActiveSourcePrefixCutV1 read_source(Reader& r) {
  ActiveSourcePrefixCutV1 source;
  source.stream={r.integer(8),r.integer(8),r.integer(8),r.integer(8)};
  source.path=r.path();source.device=r.integer(8);source.inode=r.integer(8);
  source.byte_size=r.integer(8);
  source.crc32=static_cast<std::uint32_t>(r.integer(4));
  source.classified_sequence=r.integer(8);
  return source;
}
void put_payload(Bytes& bytes,const MaterializedBaselinePayloadV1& payload) {
  (void)put_bound(bytes,payload.risk_checkpoint);
  (void)put_bound(bytes,payload.position_checkpoint);
  (void)put_bound(bytes,payload.oms);
  (void)put_bound(bytes,payload.risk);
  put(bytes,payload.correction_evidence.size(),2);
  for (const auto& file:payload.correction_evidence)
    (void)put_bound(bytes,file);
  put(bytes,payload.lots.size(),2);
  for (const auto& lot:payload.lots) {
    put(bytes,lot.tenant_id,8);put(bytes,lot.account_id,8);
    put(bytes,lot.instrument_id,8);
    put(bytes,std::bit_cast<std::uint64_t>(lot.lots),8);
  }
  const auto put_identities=[&](
      const std::vector<MaterializedFactIdentityV1>& identities) {
    put(bytes,identities.size(),2);
    for (const auto& item:identities)
      for (const auto value:{item.tenant_id,item.venue_id,
                             item.venue_session_id,item.fact_id})
        put(bytes,value,8);
  };
  put_identities(payload.execution_identities);
  put_identities(payload.correction_identities);
  put(bytes,payload.correction_revisions.size(),2);
  for (const auto& item:payload.correction_revisions)
    for (const auto value:{item.tenant_id,item.venue_id,
                           item.venue_session_id,item.execution_id,
                           item.correction_id,item.predecessor_revision,
                           item.revision}) put(bytes,value,8);
  put(bytes,payload.risk_scopes.size(),2);
  for (const auto& scope:payload.risk_scopes) {
    for (const auto value:{scope.tenant_id,scope.account_id,
                           scope.instrument_id,scope.maximum_lots,
                           scope.reserved_lots}) put(bytes,value,8);
  }
  put(bytes,payload.risk_tokens.size(),2);
  for (const auto& token:payload.risk_tokens) {
    for (const auto value:{token.token,token.tenant_id,token.account_id,
                           token.instrument_id,token.command_id,
                           token.intent_id,token.open_lots,
                           token.remaining_lots,
                           token.cancelled_pending_late_fill,token.order_id,
                           token.order_revision,token.reservation_id,
                           token.cancel_event_id}) put(bytes,value,8);
  }
}
MaterializedBaselinePayloadV1 read_payload(Reader& r) {
  MaterializedBaselinePayloadV1 payload;
  payload.risk_checkpoint=r.bound();
  payload.position_checkpoint=r.bound();
  payload.oms=r.bound();payload.risk=r.bound();
  const auto correction_count=r.integer(2);
  if (correction_count>kMaxCorrections) { r.okay=false;return payload; }
  for (std::size_t i=0;r.okay && i<correction_count;++i)
    payload.correction_evidence.push_back(r.bound());
  const auto lot_count=r.integer(2);
  if (lot_count>kMaxLots) { r.okay=false;return payload; }
  for (std::size_t i=0;r.okay && i<lot_count;++i) {
    MaterializedLotV1 lot;
    lot.tenant_id=r.integer(8);lot.account_id=r.integer(8);
    lot.instrument_id=r.integer(8);
    lot.lots=std::bit_cast<std::int64_t>(r.integer(8));
    payload.lots.push_back(lot);
  }
  const auto read_identities=[&](
      std::vector<MaterializedFactIdentityV1>& identities) {
    const auto count=r.integer(2);
    if (count>kMaxIdentities) { r.okay=false;return; }
    for (std::size_t i=0;r.okay && i<count;++i)
      identities.push_back({r.integer(8),r.integer(8),r.integer(8),
                            r.integer(8)});
  };
  read_identities(payload.execution_identities);
  read_identities(payload.correction_identities);
  const auto revision_count=r.integer(2);
  if (revision_count>kMaxIdentities) { r.okay=false;return payload; }
  for (std::size_t i=0;r.okay && i<revision_count;++i)
    payload.correction_revisions.push_back({r.integer(8),r.integer(8),
        r.integer(8),r.integer(8),r.integer(8),r.integer(8),r.integer(8)});
  const auto scope_count=r.integer(2);
  if (scope_count>kMaxScopes) { r.okay=false;return payload; }
  for (std::size_t i=0;r.okay && i<scope_count;++i) {
    MaterializedRiskScopeV1 scope;
    scope.tenant_id=r.integer(8);scope.account_id=r.integer(8);
    scope.instrument_id=r.integer(8);scope.maximum_lots=r.integer(8);
    scope.reserved_lots=r.integer(8);
    payload.risk_scopes.push_back(scope);
  }
  const auto token_count=r.integer(2);
  if (token_count>kMaxTokens) { r.okay=false;return payload; }
  for (std::size_t i=0;r.okay && i<token_count;++i) {
    MaterializedRiskTokenV1 token;
    token.token=r.integer(8);token.tenant_id=r.integer(8);
    token.account_id=r.integer(8);token.instrument_id=r.integer(8);
    token.command_id=r.integer(8);token.intent_id=r.integer(8);
    token.open_lots=r.integer(8);token.remaining_lots=r.integer(8);
    token.cancelled_pending_late_fill=r.integer(8);
    token.order_id=r.integer(8);token.order_revision=r.integer(8);
    token.reservation_id=r.integer(8);token.cancel_event_id=r.integer(8);
    payload.risk_tokens.push_back(token);
  }
  return payload;
}

std::optional<MaterializedBaselineFrameV1> inspect_immutable_frame(
    const std::filesystem::path& path,
    std::optional<MaterializedCutV1> expected_cut) {
  if (!valid_path(path)) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  bool okay=named(fd,path,before) && before.st_size>=static_cast<off_t>(34) &&
      before.st_size<=static_cast<off_t>(kMaxFile);
  Bytes bytes;
  if (okay) {
    bytes.resize(static_cast<std::size_t>(before.st_size));
    okay=read_all(fd,bytes) && named(fd,path,after) &&
        same_stat(before,after);
  }
  ::close(fd);
  if (!okay || bytes[0]!='G' || bytes[1]!='H' ||
      bytes[2]!='B' || bytes[3]!='1') return std::nullopt;
  const MaterializedCutV1 self{
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      crc32(bytes.data(),bytes.size())};
  if (expected_cut && *expected_cut!=self) return std::nullopt;
  Reader header{bytes,4,bytes.size()};
  const auto frame_size=header.integer(4),version=header.integer(2);
  if (!header.okay || version!=1 || frame_size<18 ||
      frame_size+kSealSize!=bytes.size()) return std::nullopt;
  Reader trailer{bytes,static_cast<std::size_t>(frame_size-8),
                 static_cast<std::size_t>(frame_size)};
  const auto checksum=trailer.integer(4),marker=trailer.integer(4);
  Reader seal{bytes,static_cast<std::size_t>(frame_size),bytes.size()};
  const auto s0=seal.integer(1),s1=seal.integer(1),
      s2=seal.integer(1),s3=seal.integer(1);
  if (!trailer.okay || checksum!=crc32(bytes.data(),frame_size-8) ||
      marker!=kMarker || s0!='G' || s1!='H' || s2!='B' || s3!='S' ||
      seal.integer(4)!=checksum || seal.integer(4)!=frame_size ||
      seal.integer(4)!=kMarker || !seal.okay) return std::nullopt;
  Reader r{bytes,10,static_cast<std::size_t>(frame_size-8)};
  std::array<MaterializedBoundFileV1,4> lineage;
  for (auto& file:lineage) file=r.bound();
  const auto source_count=r.integer(2);
  if (!r.okay || !source_count || source_count>kMaxSources)
    return std::nullopt;
  std::vector<ActiveSourcePrefixCutV1> covered;
  for (std::size_t i=0;r.okay && i<source_count;++i)
    covered.push_back(read_source(r));
  auto payload=read_payload(r);
  if (!r.okay || r.at!=r.end || !valid_payload(payload))
    return std::nullopt;
  for (const auto& file:lineage)
    if (!valid_bound(file)) return std::nullopt;
  for (const auto& source:covered)
    if (!valid_path(source.path) || !source.device || !source.inode ||
        !source.stream.tenant_id || !source.stream.producer_id ||
        !source.stream.partition_key || !source.stream.epoch)
      return std::nullopt;
  return MaterializedBaselineFrameV1{
      self,std::move(lineage),std::move(covered),std::move(payload)};
}
} // namespace

std::optional<MaterializedBaselineFrameV1>
MaterializedBaselineFormatV1::inspect_frame(
    const std::filesystem::path& path,
    std::optional<MaterializedCutV1> expected_cut) {
  return inspect_immutable_frame(path,expected_cut);
}

bool MaterializedBaselineFormatV1::verify_payload_evidence(
    const MaterializedBaselinePayloadV1& payload) {
  return valid_payload(payload) && evidence_matches(payload);
}

std::optional<MaterializedBaselineFormatV1>
MaterializedBaselineFormatV1::publish(
    const std::filesystem::path& path,
    const RetiredLineageProofV1& proof,
    const MaterializedBaselinePayloadV1& payload,
    const HistoricalFactArchiveV1& archive,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& current_manifest,
    std::function<int(int)> before_sync) {
  if (!valid_path(path) || !valid_payload(payload) ||
      !evidence_matches(payload) || proof.covered_cuts().empty() ||
      proof.covered_cuts().size()>kMaxSources)
    return std::nullopt;
  const std::array<MaterializedBoundFileV1,4> lineage{{
      {proof.transition_path(),proof.transition_cut()},
      {proof.history_path(),proof.history_cut()},
      {proof.current_path(),proof.current_cut()},
      {proof.archive_path(),proof.archive_cut()}}};
  for (const auto& file:lineage)
    if (!valid_bound(file)) return std::nullopt;
  Bytes body{'G','H','B','1'};
  put(body,0,4);put(body,1,2);
  for (const auto& file:lineage)
    if (!put_bound(body,file)) return std::nullopt;
  put(body,proof.covered_cuts().size(),2);
  for (const auto& source:proof.covered_cuts()) {
    if (!valid_path(source.path)) return std::nullopt;
    put_source(body,source);
  }
  put_payload(body,payload);
  if (body.size()>kMaxFile-kSealSize-8 ||
      body.size()>std::numeric_limits<std::uint32_t>::max()-8)
    return std::nullopt;
  const auto frame_size=static_cast<std::uint32_t>(body.size()+8);
  for (int shift=24,index=4;shift>=0;shift-=8,++index)
    body[static_cast<std::size_t>(index)]=
        static_cast<std::uint8_t>(frame_size>>shift);
  const auto checksum=crc32(body.data(),body.size());
  put(body,checksum,4);put(body,kMarker,4);
  Bytes seal{'G','H','B','S'};
  put(seal,checksum,4);put(seal,frame_size,4);put(seal,kMarker,4);
  const int fd=::open(path.c_str(),
                      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  if (fd<0) return std::nullopt;
  bool okay=write_all(fd,body) &&
      (!before_sync || before_sync(fd)==0) && ::fsync(fd)==0 &&
      sync_parent(path);
  // The fault hook runs before exposing seal bytes. A rejected second phase
  // must remain an unsealed file even if the first frame was durable.
  if (okay) okay=(!before_sync || before_sync(fd)==0) &&
      write_all(fd,seal) && ::fsync(fd)==0 &&
      sync_parent(path);
  struct stat info{};
  okay=okay && named(fd,path,info) && info.st_size>=0 &&
      static_cast<std::uint64_t>(info.st_size)==body.size()+seal.size();
  okay=okay && evidence_matches(payload);
  std::optional<MaterializedBaselineFormatV1> result;
  if (okay) {
    const auto self=MaterializedCutV1{
        static_cast<std::uint64_t>(info.st_dev),
        static_cast<std::uint64_t>(info.st_ino),body.size()+seal.size(),0};
    result=recover(path,{},proof,archive,registry,current_manifest);
    okay=result && result->self_[0]==self[0] &&
        result->self_[1]==self[1] && result->self_[2]==self[2];
  }
  if (!okay) {
    // A failed post-seal check must not leave a complete recoverable seal.
    // On an actual I/O failure invalidation is best-effort.
    if (::ftruncate(fd,static_cast<off_t>(body.size()))==0 &&
        ::fsync(fd)==0) (void)sync_parent(path);
  }
  ::close(fd);
  if (!okay) return std::nullopt;
  return result;
}

std::optional<MaterializedBaselineFormatV1>
MaterializedBaselineFormatV1::recover(
    const std::filesystem::path& path,
    std::optional<MaterializedCutV1> expected_cut,
    const RetiredLineageProofV1& proof,
    const HistoricalFactArchiveV1& archive,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& current_manifest,
    RetiredWalAccessV1 retired_wal_access) {
  const auto live=RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,current_manifest,proof.current_cut(),{},
      retired_wal_access);
  if (!live || live->transition_cut()!=proof.transition_cut() ||
      live->history_cut()!=proof.history_cut() ||
      live->archive_path()!=proof.archive_path() ||
      live->archive_cut()!=proof.archive_cut()) return std::nullopt;
  auto frame=inspect_frame(path,expected_cut);
  if (!frame || !proof_matches(*live,frame->lineage,frame->covered) ||
      !evidence_matches(frame->payload)) return std::nullopt;
  const auto final_proof=RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,current_manifest,proof.current_cut(),{},
      retired_wal_access);
  if (!final_proof || !proof_matches(*final_proof,frame->lineage,
                                     frame->covered) ||
      !evidence_matches(frame->payload)) return std::nullopt;
  MaterializedBaselineFormatV1 result;
  result.path_=path;result.self_=frame->self_cut;
  result.transition_=frame->lineage[0].cut;
  result.history_=frame->lineage[1].cut;
  result.current_=frame->lineage[2].cut;
  result.reference_={frame->lineage[3].path,frame->lineage[3].cut,
                     path,frame->self_cut};
  result.reference_.archive_version=archive.format_version();
  result.payload_=std::move(frame->payload);
  result.covered_=std::move(frame->covered);
  return result;
}

} // namespace gtrader::execution_flow
