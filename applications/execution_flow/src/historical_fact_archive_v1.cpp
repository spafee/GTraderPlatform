#include <gtrader/execution_flow/historical_fact_archive_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {

using Bytes=std::vector<std::uint8_t>;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMaxFile=64*1024*1024;
constexpr std::size_t kMaxSources=1024;
constexpr std::size_t kMaxFacts=1000000;
constexpr std::size_t kMaxPath=4096;
constexpr std::size_t kSealSize=16;

void u8(Bytes& b,std::uint8_t v) { b.push_back(v); }
void u16(Bytes& b,std::uint16_t v) {
  u8(b,static_cast<std::uint8_t>(v>>8));
  u8(b,static_cast<std::uint8_t>(v));
}
void u32(Bytes& b,std::uint32_t v) {
  for (int n=24;n>=0;n-=8) u8(b,static_cast<std::uint8_t>(v>>n));
}
void u64(Bytes& b,std::uint64_t v) {
  for (int n=56;n>=0;n-=8) u8(b,static_cast<std::uint8_t>(v>>n));
}
void i64(Bytes& b,std::int64_t v) {
  std::uint64_t bits{};
  static_assert(sizeof(bits)==sizeof(v));
  std::memcpy(&bits,&v,sizeof(bits));
  u64(b,bits);
}
std::uint32_t crc32(const std::uint8_t* data,std::size_t length) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<length;++i) {
    crc^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  return ~crc;
}
struct Reader {
  const Bytes& bytes;
  std::size_t at{},end{};
  bool okay{true};
  std::uint8_t u8() {
    if (at>=end) { okay=false; return 0; }
    return bytes[at++];
  }
  std::uint16_t u16() {
    std::uint16_t v{};
    for (int i=0;i<2;++i) v=static_cast<std::uint16_t>((v<<8)|u8());
    return v;
  }
  std::uint32_t u32() {
    std::uint32_t v{};
    for (int i=0;i<4;++i) v=(v<<8)|u8();
    return v;
  }
  std::uint64_t u64() {
    std::uint64_t v{};
    for (int i=0;i<8;++i) v=(v<<8)|u8();
    return v;
  }
  std::int64_t i64() {
    const auto bits=u64();
    std::int64_t v{};
    std::memcpy(&v,&bits,sizeof(v));
    return v;
  }
  std::string string() {
    const auto length=u16();
    if (!okay || length==0 || length>kMaxPath || length>end-at) {
      okay=false; return {};
    }
    std::string value(bytes.begin()+static_cast<std::ptrdiff_t>(at),
                      bytes.begin()+static_cast<std::ptrdiff_t>(at+length));
    at+=length;
    return value;
  }
};
bool valid_path(const std::filesystem::path& path) {
  const auto text=path.string();
  return path.is_absolute() && path.lexically_normal()==path &&
         !text.empty() && text.size()<=kMaxPath &&
         text.find('\0')==std::string::npos;
}
std::optional<std::array<std::uint64_t,4>> wal_times(
    const ActiveSourcePrefixCutV1& cut) {
  struct stat info{};
  if (::lstat(cut.path.c_str(),&info)!=0 || !S_ISREG(info.st_mode) ||
      info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_dev)!=cut.device ||
      static_cast<std::uint64_t>(info.st_ino)!=cut.inode ||
      static_cast<std::uint64_t>(info.st_size)<cut.byte_size)
    return std::nullopt;
#ifdef __APPLE__
  return std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(info.st_mtimespec.tv_sec),
      static_cast<std::uint64_t>(info.st_mtimespec.tv_nsec),
      static_cast<std::uint64_t>(info.st_ctimespec.tv_sec),
      static_cast<std::uint64_t>(info.st_ctimespec.tv_nsec)};
#else
  return std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(info.st_mtim.tv_sec),
      static_cast<std::uint64_t>(info.st_mtim.tv_nsec),
      static_cast<std::uint64_t>(info.st_ctim.tv_sec),
      static_cast<std::uint64_t>(info.st_ctim.tv_nsec)};
#endif
}
void put_path(Bytes& b,const std::filesystem::path& value) {
  const auto text=value.string();
  u16(b,static_cast<std::uint16_t>(text.size()));
  b.insert(b.end(),text.begin(),text.end());
}
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return a.tenant_id==b.tenant_id && a.producer_id==b.producer_id &&
         a.partition_key==b.partition_key && a.epoch==b.epoch;
}
void stream(Bytes& b,const execution::IngressStreamV1& value) {
  u64(b,value.tenant_id); u64(b,value.producer_id);
  u64(b,value.partition_key); u64(b,value.epoch);
}
execution::IngressStreamV1 stream(Reader& r) {
  return {r.u64(),r.u64(),r.u64(),r.u64()};
}
void envelope(Bytes& b,const runtime::EventEnvelopeV1& e) {
  u64(b,e.event_id); u64(b,e.tenant_id); u64(b,e.partition_key);
  u64(b,e.producer_id); u64(b,e.producer_sequence);
  u64(b,e.correlation_id); u64(b,e.causation_id);
  u32(b,e.schema_version);
}
runtime::EventEnvelopeV1 envelope(Reader& r) {
  return {r.u64(),r.u64(),r.u64(),r.u64(),r.u64(),r.u64(),r.u64(),r.u32()};
}
void key(Bytes& b,const execution::SourceEventKeyV2& k) {
  u64(b,k.tenant_id);u64(b,k.producer_id);u64(b,k.partition_key);
  u64(b,k.epoch);u64(b,k.event_id);
}
execution::SourceEventKeyV2 key(Reader& r) {
  return {r.u64(),r.u64(),r.u64(),r.u64(),r.u64()};
}
void target(Bytes& b,const execution::ExecutionTargetKeyV2& k) {
  u64(b,k.tenant_id);u64(b,k.venue_id);
  u64(b,k.venue_session_id);u64(b,k.execution_id);
}
execution::ExecutionTargetKeyV2 target(Reader& r) {
  return {r.u64(),r.u64(),r.u64(),r.u64()};
}
void write_all(int fd,const Bytes& bytes,bool& okay) {
  std::size_t at{};
  while (okay && at<bytes.size()) {
    const auto n=::write(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { okay=false; break; }
    at+=static_cast<std::size_t>(n);
  }
}
bool sync_parent(const std::filesystem::path& value) {
  const auto parent=value.parent_path();
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool same_file(int fd,const std::filesystem::path& value) {
  struct stat held{},named{};
  return ::fstat(fd,&held)==0 && ::lstat(value.c_str(),&named)==0 &&
         S_ISREG(held.st_mode) && S_ISREG(named.st_mode) &&
         held.st_dev==named.st_dev && held.st_ino==named.st_ino;
}
bool read_exact(int fd,Bytes& out) {
  std::size_t at{};
  while (at<out.size()) {
    const auto n=::pread(fd,out.data()+at,out.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool same_stat(const struct stat& a,const struct stat& b) {
#ifdef __APPLE__
  const auto& am=a.st_mtimespec;
  const auto& bm=b.st_mtimespec;
  const auto& ac=a.st_ctimespec;
  const auto& bc=b.st_ctimespec;
#else
  const auto& am=a.st_mtim;
  const auto& bm=b.st_mtim;
  const auto& ac=a.st_ctim;
  const auto& bc=b.st_ctim;
#endif
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
         a.st_size==b.st_size &&
         am.tv_sec==bm.tv_sec && am.tv_nsec==bm.tv_nsec &&
         ac.tv_sec==bc.tv_sec && ac.tv_nsec==bc.tv_nsec;
}
std::optional<std::uint32_t> named_prefix_crc(
    const std::filesystem::path& file,
    const std::array<std::uint64_t,3>& cut) {
  if (!valid_path(file) || !cut[0] || !cut[1] || !cut[2] ||
      cut[2]>static_cast<std::uint64_t>(LLONG_MAX))
    return std::nullopt;
  const int fd=::open(file.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{},named{};
  bool okay=::fstat(fd,&before)==0 && S_ISREG(before.st_mode) &&
      static_cast<std::uint64_t>(before.st_dev)==cut[0] &&
      static_cast<std::uint64_t>(before.st_ino)==cut[1] &&
      before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_size)>=cut[2];
  std::array<std::uint8_t,4096> buffer{};
  std::uint64_t offset{};
  std::uint32_t crc=0xffffffffU;
  while (okay && offset<cut[2]) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),cut[2]-offset));
    const auto n=::pread(fd,buffer.data(),count,
                         static_cast<off_t>(offset));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { okay=false; break; }
    for (ssize_t i=0;i<n;++i) {
      crc^=buffer[static_cast<std::size_t>(i)];
      for (int bit=0;bit<8;++bit) {
        const auto mask=0U-(crc&1U);
        crc=(crc>>1U)^(0xedb88320U&mask);
      }
    }
    offset+=static_cast<std::uint64_t>(n);
  }
  okay=okay && ::fstat(fd,&after)==0 && same_stat(before,after) &&
      ::lstat(file.c_str(),&named)==0 && S_ISREG(named.st_mode) &&
      named.st_dev==after.st_dev && named.st_ino==after.st_ino;
  ::close(fd);
  return okay ? std::optional<std::uint32_t>(~crc) : std::nullopt;
}

void encode_fact_value(Bytes& b,const HistoricalArchiveValueV1& value) {
  if (const auto* trade=std::get_if<execution::TradeReportV1>(&value)) {
    envelope(b,trade->envelope);
    u64(b,trade->execution_id);u64(b,trade->order_id);
    u64(b,trade->order_revision);u64(b,trade->account_id);
    u64(b,trade->venue_session_id);u64(b,trade->venue_id);
    u64(b,trade->instrument_id);
    u8(b,static_cast<std::uint8_t>(trade->side));
    u64(b,trade->quantity_lots);i64(b,trade->price_ticks);
  } else if (const auto* cancel=
                 std::get_if<contracts::ExternalCancelConfirmedV1>(
                     &value)) {
    envelope(b,cancel->envelope);
    u64(b,cancel->venue_id);u64(b,cancel->venue_session_id);
    u64(b,cancel->cancel_ack_id);u64(b,cancel->cancel_request_id);
    u64(b,cancel->account_id);u64(b,cancel->order_id);
    u64(b,cancel->order_revision);u64(b,cancel->reservation_id);
    u64(b,cancel->instrument_id);
    u8(b,static_cast<std::uint8_t>(cancel->side));
    u64(b,cancel->cancelled_lots);
  } else if (const auto* correction=
                 std::get_if<execution::ExecutionCorrectionV2>(&value)) {
    u64(b,correction->source_event_id);
    u64(b,correction->tenant_id);u64(b,correction->venue_id);
    u64(b,correction->producer_id);u64(b,correction->source_epoch);
    u64(b,correction->producer_sequence);
    u64(b,correction->correction_id);
    u64(b,correction->target_source_event_id);
    target(b,correction->target);
    u64(b,correction->predecessor_revision);
    u64(b,correction->revision);
    u8(b,static_cast<std::uint8_t>(correction->kind));
    key(b,correction->source_key);
    key(b,correction->target_source_key);
    u8(b,correction->replacement ? 1 : 0);
    if (correction->replacement) {
      const auto& replacement=*correction->replacement;
      u64(b,replacement.account_id);u64(b,replacement.instrument_id);
      u8(b,static_cast<std::uint8_t>(replacement.side));
      u64(b,replacement.order_id);u64(b,replacement.order_revision);
      u64(b,replacement.quantity_lots);i64(b,replacement.price_ticks);
    }
  } else {
    envelope(b,std::get<runtime::EventEnvelopeV1>(value));
  }
}

void encode_fact(Bytes& b,const HistoricalArchiveFactV1& fact,
                 std::uint16_t version) {
  u32(b,static_cast<std::uint32_t>(fact.source_index));
  u8(b,static_cast<std::uint8_t>(fact.value.index()));
  u64(b,fact.sequence);
  encode_fact_value(b,fact.value);
  if (version==3 && std::holds_alternative<execution::TradeReportV1>(fact.value))
    u64(b,fact.reconciled_reservation_id);
  if (std::holds_alternative<execution::ExecutionCorrectionV2>(fact.value)) {
    for (const auto cut:fact.correction_cut) u64(b,cut);
    put_path(b,fact.correction_path);
    u32(b,fact.correction_crc32);
  }
}

std::optional<HistoricalArchiveFactV1> decode_fact(
    Reader& r,std::uint16_t version) {
  HistoricalArchiveFactV1 fact;
  fact.source_index=r.u32();
  const auto kind=r.u8();
  fact.sequence=r.u64();
  if (kind==0) {
    execution::TradeReportV1 trade;
    trade.envelope=envelope(r);
    trade.execution_id=r.u64();trade.order_id=r.u64();
    trade.order_revision=r.u64();trade.account_id=r.u64();
    trade.venue_session_id=r.u64();trade.venue_id=r.u64();
    trade.instrument_id=r.u64();
    trade.side=static_cast<contracts::Side>(r.u8());
    trade.quantity_lots=r.u64();trade.price_ticks=r.i64();
    if (version==3) fact.reconciled_reservation_id=r.u64();
    fact.value=trade;
  } else if (kind==1) {
    contracts::ExternalCancelConfirmedV1 cancel;
    cancel.envelope=envelope(r);
    cancel.venue_id=r.u64();cancel.venue_session_id=r.u64();
    cancel.cancel_ack_id=r.u64();cancel.cancel_request_id=r.u64();
    cancel.account_id=r.u64();cancel.order_id=r.u64();
    cancel.order_revision=r.u64();cancel.reservation_id=r.u64();
    cancel.instrument_id=r.u64();
    cancel.side=static_cast<contracts::Side>(r.u8());
    cancel.cancelled_lots=r.u64();
    fact.value=cancel;
  } else if (kind==2) {
    execution::ExecutionCorrectionV2 correction;
    correction.source_event_id=r.u64();
    correction.tenant_id=r.u64();correction.venue_id=r.u64();
    correction.producer_id=r.u64();correction.source_epoch=r.u64();
    correction.producer_sequence=r.u64();
    correction.correction_id=r.u64();
    correction.target_source_event_id=r.u64();
    correction.target=target(r);
    correction.predecessor_revision=r.u64();
    correction.revision=r.u64();
    correction.kind=static_cast<execution::CorrectionKindV2>(r.u8());
    correction.source_key=key(r);
    correction.target_source_key=key(r);
    const auto has_replacement=r.u8();
    if (has_replacement>1) return std::nullopt;
    if (has_replacement) {
      contracts::ReplacementTradeV2 replacement;
      replacement.account_id=r.u64();replacement.instrument_id=r.u64();
      replacement.side=static_cast<contracts::Side>(r.u8());
      replacement.order_id=r.u64();replacement.order_revision=r.u64();
      replacement.quantity_lots=r.u64();replacement.price_ticks=r.i64();
      correction.replacement=replacement;
    }
    for (auto& cut:fact.correction_cut) cut=r.u64();
    fact.correction_path=r.string();
    fact.correction_crc32=r.u32();
    fact.value=correction;
  } else if (kind==3) {
    fact.value=envelope(r);
  } else {
    return std::nullopt;
  }
  return r.okay ? std::optional<HistoricalArchiveFactV1>(std::move(fact))
                : std::nullopt;
}

runtime::EventEnvelopeV1 fact_envelope(const HistoricalArchiveFactV1& fact) {
  if (const auto* trade=std::get_if<execution::TradeReportV1>(&fact.value))
    return trade->envelope;
  if (const auto* cancel=
          std::get_if<contracts::ExternalCancelConfirmedV1>(&fact.value))
    return cancel->envelope;
  if (const auto* correction=
          std::get_if<execution::ExecutionCorrectionV2>(&fact.value))
    return {correction->source_event_id,correction->tenant_id,
            correction->source_key.partition_key,correction->producer_id,
            correction->producer_sequence,1,1,1};
  return std::get<runtime::EventEnvelopeV1>(fact.value);
}

bool valid_facts(const std::vector<HistoricalArchiveSourceV1>& sources,
                 const std::vector<HistoricalArchiveFactV1>& facts) {
  if (sources.empty() || sources.size()>kMaxSources ||
      facts.empty() || facts.size()>kMaxFacts)
    return false;
  std::set<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,
                      std::uint64_t>> streams;
  for (const auto& source:sources) {
    const auto& p=source.prefix;
    if (!p.stream.tenant_id || !p.stream.producer_id ||
        !p.stream.partition_key || !p.stream.epoch ||
        !valid_path(p.path) || !p.device || !p.inode ||
        (p.classified_sequence ?
             !p.byte_size :
             !execution::ExecutionIngressJournal::valid_source_genesis_cut(
                 p.stream,{0,p.byte_size,p.crc32})) ||
        !streams.emplace(p.stream.tenant_id,p.stream.producer_id,
                         p.stream.partition_key,p.stream.epoch).second)
      return false;
  }
  std::vector<std::uint64_t> previous(sources.size());
  std::vector<bool> seen(sources.size());
  std::set<execution::SourceEventKeyV2> event_keys;
  execution::ExecutionCorrectionLedgerV2 chains;
  std::vector<execution::ExecutionCorrectionV2> corrections;
  std::size_t prior_source{};
  for (const auto& fact:facts) {
    if (fact.source_index>=sources.size() ||
        fact.source_index<prior_source || !fact.sequence)
      return false;
    prior_source=fact.source_index;
    const auto& source=sources[fact.source_index].prefix;
    const auto event=fact_envelope(fact);
    if (!event.valid() || event.tenant_id!=source.stream.tenant_id ||
        event.producer_id!=source.stream.producer_id ||
        event.partition_key!=source.stream.partition_key ||
        event.producer_sequence!=fact.sequence ||
        (seen[fact.source_index] &&
         (previous[fact.source_index]==UINT64_MAX ||
          fact.sequence!=previous[fact.source_index]+1)) ||
        !event_keys.insert({event.tenant_id,event.producer_id,
                            event.partition_key,source.stream.epoch,
                            event.event_id}).second)
      return false;
    previous[fact.source_index]=fact.sequence;
    seen[fact.source_index]=true;
    if (const auto* trade=std::get_if<execution::TradeReportV1>(&fact.value)) {
      if (!trade->execution_id || !trade->order_id ||
          !trade->order_revision || !trade->account_id ||
          !trade->venue_session_id || !trade->venue_id ||
          !trade->instrument_id || !trade->quantity_lots ||
          trade->price_ticks<=0 ||
          (trade->side!=contracts::Side::Buy &&
           trade->side!=contracts::Side::Sell) ||
          chains.append_original(
              {event.tenant_id,trade->venue_id,
               trade->venue_session_id,trade->execution_id},
              trade->quantity_lots,
              {event.tenant_id,event.producer_id,event.partition_key,
               source.stream.epoch,event.event_id})!=
              execution::CorrectionStatusV2::Applied)
        return false;
    } else if (const auto* cancel=
                   std::get_if<contracts::ExternalCancelConfirmedV1>(
                       &fact.value)) {
      if (!cancel->valid()) return false;
    } else if (const auto* correction=
                   std::get_if<execution::ExecutionCorrectionV2>(
                       &fact.value)) {
      if (!execution::ExecutionCorrectionLedgerV2::valid_event(*correction) ||
          correction->source_key.epoch!=source.stream.epoch ||
          correction->source_key.partition_key!=
              source.stream.partition_key ||
          fact.correction_cut[0]==0 || fact.correction_cut[1]==0 ||
          fact.correction_cut[2]==0 ||
          !valid_path(fact.correction_path))
        return false;
      corrections.push_back(*correction);
    }
  }
  for (std::size_t i=0;i<sources.size();++i)
    if (seen[i] ?
          previous[i]!=sources[i].prefix.classified_sequence :
          sources[i].prefix.classified_sequence!=0)
      return false;
  std::sort(corrections.begin(),corrections.end(),
      [](const auto& a,const auto& b) {
        return std::tie(a.target.tenant_id,a.target.venue_id,
                        a.target.venue_session_id,a.target.execution_id,
                        a.revision)<
               std::tie(b.target.tenant_id,b.target.venue_id,
                        b.target.venue_session_id,b.target.execution_id,
                        b.revision);
      });
  for (const auto& correction:corrections)
    if (chains.apply(correction)!=execution::CorrectionStatusV2::Applied)
      return false;
  return true;
}
bool correction_evidence_matches(
    const std::vector<HistoricalArchiveFactV1>& facts) {
  for (const auto& fact:facts) {
    if (!std::holds_alternative<execution::ExecutionCorrectionV2>(
            fact.value))
      continue;
    const auto actual=named_prefix_crc(fact.correction_path,
                                       fact.correction_cut);
    if (!actual || *actual!=fact.correction_crc32)
      return false;
  }
  return true;
}

} // namespace

std::optional<HistoricalFactArchiveV1> HistoricalFactArchiveV1::publish(
    const std::filesystem::path& file,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<HistoricalArchiveSourceInputV1>& inputs,
    std::function<int(int)> before_sync) {
  if (!valid_path(file) || !valid_path(registry.path()) ||
      !valid_path(manifest.path()) || !manifest.healthy() ||
      !manifest.matches(registry) ||
      inputs.empty() || inputs.size()!=registry.sources().size() ||
      inputs.size()>kMaxSources)
    return std::nullopt;
  const auto registry_cut=registry.capture_cut();
  if (!registry_cut || registry_cut->sources.size()!=inputs.size())
    return std::nullopt;
  HistoricalFactArchiveV1 candidate;
  candidate.path_=file;
  candidate.format_version_=2;
  candidate.registry_path_=registry.path();
  candidate.registry_cut_=*registry_cut;
  candidate.manifest_path_=manifest.path();
  candidate.manifest_file_=manifest.file_identity();
  candidate.manifest_generation_=manifest.generation();
  for (std::size_t i=0;i<inputs.size();++i) {
    const auto& input=inputs[i];
    if (!input.ingress ||
        !same_stream(input.ingress->stream(),
                     registry_cut->sources[i].stream))
      return std::nullopt;
    const auto cut=capture_active_source_prefix_v1(registry,*input.ingress);
    if (!cut) return std::nullopt;
    const auto times=wal_times(*cut);
    if (!times) return std::nullopt;
    candidate.sources_.push_back({*cut,*times});
    const auto add=[&](std::uint64_t sequence,HistoricalArchiveValueV1 value,
                       std::array<std::uint64_t,3> correction_cut={}) {
      candidate.facts_.push_back({i,sequence,std::move(value),
                                  correction_cut,{},0});
    };
    for (const auto& trade:input.ingress->ledger().snapshot()) {
      const auto sequence=trade.envelope.producer_sequence;
      add(sequence,trade);
      if (input.ingress->recovered_via_reconciliation(sequence)) {
        const auto reservation=input.ingress->reconciled_external_reservation(
            trade);
        if (!reservation) return std::nullopt;
        candidate.facts_.back().reconciled_reservation_id=*reservation;
        candidate.format_version_=3;
      }
    }
    for (const auto& cancel:input.ingress->cancel_facts_snapshot())
      add(cancel.envelope.producer_sequence,cancel);
    for (const auto& event:input.ingress->non_economic_snapshot())
      add(event.producer_sequence,event);
    for (const auto& correction:input.ingress->raw_corrections()) {
      const auto classified=
          input.ingress->validated_classification_cut(correction);
      const auto durable=input.corrections ?
          input.corrections->validated_durable_cut(correction) :
          std::nullopt;
      if (!classified || !durable ||
          (*classified)[0]!=(*durable)[0] ||
          (*classified)[1]!=(*durable)[1] ||
          (*classified)[2]>(*durable)[2])
        return std::nullopt;
      const auto correction_path=input.corrections->path();
      const auto correction_crc=named_prefix_crc(
          correction_path,*classified);
      if (!correction_crc) return std::nullopt;
      candidate.facts_.push_back({
          i,correction.producer_sequence,correction,*classified,
          correction_path,*correction_crc});
    }
  }
  if (candidate.facts_.size()>kMaxFacts)
    return std::nullopt;
  std::stable_sort(candidate.facts_.begin(),candidate.facts_.end(),
      [](const auto& a,const auto& b) {
        return std::tie(a.source_index,a.sequence)<
               std::tie(b.source_index,b.sequence);
      });
  if (!valid_facts(candidate.sources_,candidate.facts_) ||
      !correction_evidence_matches(candidate.facts_))
    return std::nullopt;

  Bytes body{'G','H','A','1'};
  u32(body,0); // frame length
  u16(body,candidate.format_version_);
  u32(body,static_cast<std::uint32_t>(candidate.sources_.size()));
  u32(body,static_cast<std::uint32_t>(candidate.facts_.size()));
  put_path(body,candidate.registry_path_);
  u64(body,candidate.registry_cut_.device);
  u64(body,candidate.registry_cut_.inode);
  u64(body,candidate.registry_cut_.byte_size);
  u32(body,candidate.registry_cut_.prefix_crc32);
  put_path(body,candidate.manifest_path_);
  u64(body,candidate.manifest_file_.first);
  u64(body,candidate.manifest_file_.second);
  u64(body,candidate.manifest_generation_);
  for (const auto& source:candidate.sources_) {
    const auto& cut=source.prefix;
    stream(body,cut.stream);
    put_path(body,cut.path);
    u64(body,cut.device);u64(body,cut.inode);u64(body,cut.byte_size);
    u32(body,cut.crc32);u64(body,cut.classified_sequence);
    for (const auto value:source.wal_times) u64(body,value);
  }
  for (const auto& fact:candidate.facts_)
    encode_fact(body,fact,candidate.format_version_);
  if (body.size()>kMaxFile-kSealSize-8 ||
      body.size()>std::numeric_limits<std::uint32_t>::max()-8)
    return std::nullopt;
  const auto frame_size=static_cast<std::uint32_t>(body.size()+8);
  for (int shift=24,j=4;shift>=0;shift-=8,++j)
    body[static_cast<std::size_t>(j)]=
        static_cast<std::uint8_t>(frame_size>>shift);
  const auto body_crc=crc32(body.data(),body.size());
  u32(body,body_crc);u32(body,kMarker);
  Bytes seal{'G','H','A','S'};
  u32(seal,body_crc);u32(seal,frame_size);u32(seal,kMarker);
  const int fd=::open(file.c_str(),
                      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  if (fd<0) return std::nullopt;
  bool okay=true;
  write_all(fd,body,okay);
  okay=okay && (!before_sync || before_sync(fd)==0) &&
       ::fsync(fd)==0 && same_file(fd,file) && sync_parent(file);
  const auto sources_match=[&] {
    if (!registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) ||
        !manifest.matches(registry) ||
        !correction_evidence_matches(candidate.facts_))
      return false;
    for (std::size_t i=0;i<inputs.size();++i)
      if (!candidate.verify_source_prefix(registry,i,*inputs[i].ingress,true) ||
          wal_times(candidate.sources_[i].prefix)!=
              candidate.sources_[i].wal_times)
        return false;
    return std::all_of(candidate.sources_.begin(),candidate.sources_.end(),
        [&](const auto& source) {
          return wal_times(source.prefix)==source.wal_times;
        }) && registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) &&
        manifest.matches(registry) && correction_evidence_matches(candidate.facts_);
  };
  okay=okay && (!before_sync || before_sync(fd)==0) &&
       sources_match() && same_file(fd,file);
  const bool seal_attempted=okay;
  if (seal_attempted) write_all(fd,seal,okay);
  okay=okay && ::fsync(fd)==0 && same_file(fd,file) && sync_parent(file);
  struct stat info{};
  okay=okay && ::fstat(fd,&info)==0 && info.st_size>=0 &&
       static_cast<std::uint64_t>(info.st_size)==body.size()+seal.size();
  const HistoricalFactArchiveCutV1 expected{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(body.size()+seal.size()),0};
  const auto recovered=okay && sources_match() ? recover(file) : std::nullopt;
  okay=recovered && recovered->self_[0]==expected[0] &&
      recovered->self_[1]==expected[1] && recovered->self_[2]==expected[2] &&
      recovered->format_version_==candidate.format_version_;
  if (!okay && seal_attempted &&
      ::ftruncate(fd,static_cast<off_t>(body.size()))==0 &&
      ::fsync(fd)==0) (void)sync_parent(file);
  ::close(fd);
  return okay ? recovered : std::nullopt;
}

std::optional<HistoricalFactArchiveV1> HistoricalFactArchiveV1::recover(
    const std::filesystem::path& file,
    std::optional<HistoricalFactArchiveCutV1> expected_cut) {
  if (!valid_path(file)) return std::nullopt;
  const int fd=::open(file.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat info{};
  bool okay=::fstat(fd,&info)==0 && S_ISREG(info.st_mode) &&
      info.st_size>=static_cast<off_t>(18+8+kSealSize) &&
      static_cast<std::uint64_t>(info.st_size)<=kMaxFile &&
      same_file(fd,file);
  Bytes bytes;
  if (okay) {
    bytes.resize(static_cast<std::size_t>(info.st_size));
    okay=read_exact(fd,bytes);
  }
  struct stat after{};
  okay=okay && ::fstat(fd,&after)==0 &&
      info.st_dev==after.st_dev && info.st_ino==after.st_ino &&
      info.st_size==after.st_size && same_file(fd,file);
  ::close(fd);
  if (!okay) return std::nullopt;
  HistoricalFactArchiveV1 result;
  result.path_=file;
  result.self_={
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(bytes.size()),
      crc32(bytes.data(),bytes.size())};
  if (expected_cut && result.self_!=*expected_cut)
    return std::nullopt;
  if (bytes.size()<18+8+kSealSize ||
      bytes[0]!='G' || bytes[1]!='H' ||
      bytes[2]!='A' || bytes[3]!='1')
    return std::nullopt;
  Reader header{bytes,4,bytes.size()};
  const auto frame_size=header.u32();
  const auto version=header.u16();
  const auto source_count=header.u32();
  const auto fact_count=header.u32();
  if (!header.okay || (version!=1 && !supports_retired_metadata(version)) || !source_count ||
      source_count>kMaxSources || !fact_count ||
      fact_count>kMaxFacts ||
      frame_size<26 || frame_size+kSealSize!=bytes.size())
    return std::nullopt;
  result.format_version_=version;
  Reader trailer{bytes,frame_size-8,frame_size};
  const auto stored_crc=trailer.u32();
  const auto marker=trailer.u32();
  Reader seal{bytes,frame_size,bytes.size()};
  if (stored_crc!=crc32(bytes.data(),frame_size-8) ||
      marker!=kMarker ||
      seal.u8()!='G' || seal.u8()!='H' ||
      seal.u8()!='A' || seal.u8()!='S' ||
      seal.u32()!=stored_crc ||
      seal.u32()!=frame_size || seal.u32()!=kMarker)
    return std::nullopt;
  Reader r{bytes,18,frame_size-8};
  result.registry_path_=r.string();
  result.registry_cut_.device=r.u64();
  result.registry_cut_.inode=r.u64();
  result.registry_cut_.byte_size=r.u64();
  result.registry_cut_.prefix_crc32=r.u32();
  result.manifest_path_=r.string();
  result.manifest_file_.first=r.u64();
  result.manifest_file_.second=r.u64();
  result.manifest_generation_=r.u64();
  if (!r.okay || !valid_path(result.registry_path_) ||
      !valid_path(result.manifest_path_) ||
      !result.registry_cut_.device || !result.registry_cut_.inode ||
      !result.registry_cut_.byte_size || !result.manifest_file_.first ||
      !result.manifest_file_.second || !result.manifest_generation_)
    return std::nullopt;
  for (std::uint32_t i=0;i<source_count;++i) {
    HistoricalArchiveSourceV1 source;
    source.prefix.stream=stream(r);
    source.prefix.path=r.string();
    source.prefix.device=r.u64();source.prefix.inode=r.u64();
    source.prefix.byte_size=r.u64();source.prefix.crc32=r.u32();
    source.prefix.classified_sequence=r.u64();
    if (supports_retired_metadata(version)) {
      for (auto& value:source.wal_times) value=r.u64();
      if (source.wal_times[0]==0 || source.wal_times[2]==0 ||
          source.wal_times[1]>=1000000000ULL ||
          source.wal_times[3]>=1000000000ULL) return std::nullopt;
    }
    if (!r.okay) return std::nullopt;
    result.registry_cut_.sources.push_back({
        source.prefix.stream,source.prefix.path,source.prefix.device,
        source.prefix.inode});
    result.sources_.push_back(std::move(source));
  }
  for (std::uint32_t i=0;i<fact_count;++i) {
    const auto fact=decode_fact(r,version);
    if (!fact) return std::nullopt;
    result.facts_.push_back(*fact);
  }
  if (!r.okay || r.at!=r.end ||
      !valid_facts(result.sources_,result.facts_) ||
      !correction_evidence_matches(result.facts_))
    return std::nullopt;
  return result;
}

bool HistoricalFactArchiveV1::verify_source_prefix(
    const DurableIngressSourceRegistry& registry,
    std::size_t source_index,
    const execution::ExecutionIngressJournal& source,
    bool require_v9_attestations) const {
  if (source_index>=sources_.size() ||
      registry.path()!=registry_path_ ||
      !registry.verify_cut(registry_cut_,SourceCutMatchMode::Prefix))
    return false;
  const auto cut=source.validated_wal_cut();
  const auto& prefix=sources_[source_index].prefix;
  if (!cut || !verify_active_source_prefix_v1(
          registry,prefix,source))
    return false;
  const auto first=std::lower_bound(facts_.begin(),facts_.end(),source_index,
      [](const auto& fact,std::size_t index) { return fact.source_index<index; });
  const auto last=std::lower_bound(first,facts_.end(),source_index+1,
      [](const auto& fact,std::size_t index) { return fact.source_index<index; });
  if (format_version_==3 || require_v9_attestations) {
    for (auto it=first;it!=last;++it) {
      const auto& fact=*it;
      const auto* trade=std::get_if<execution::TradeReportV1>(&fact.value);
      if (!trade) continue;
      if (source.recovered_via_reconciliation(fact.sequence)) {
        const auto reservation=source.reconciled_external_reservation(*trade);
        if (!reservation || *reservation!=fact.reconciled_reservation_id)
          return false;
      } else if (fact.reconciled_reservation_id) {
        return false;
      }
    }
  }
  // The framed CRC is not an independent proof of the replayed records.
  // Compare the complete archived sequence range, ignoring a later live tail.
  const auto count=static_cast<std::size_t>(last-first);
  std::size_t matched{};
  Bytes expected,actual;
  const auto compare=[&](std::uint64_t sequence,
                        const HistoricalArchiveValueV1& value) {
    if (sequence>prefix.classified_sequence) return true;
    if (first==last || sequence<first->sequence ||
        sequence-first->sequence>=count) return false;
    const auto& fact=first[static_cast<std::ptrdiff_t>(sequence-first->sequence)];
    if (fact.sequence!=sequence || fact.value.index()!=value.index())
      return false;
    expected.clear();
    actual.clear();
    encode_fact_value(expected,fact.value);
    encode_fact_value(actual,value);
    if (expected!=actual) return false;
    if (std::holds_alternative<execution::ExecutionCorrectionV2>(value) &&
        source.observed_classification_cut(sequence)!=fact.correction_cut)
      return false;
    ++matched;
    return true;
  };
  for (const auto& trade:source.ledger().snapshot())
    if (!compare(trade.envelope.producer_sequence,trade)) return false;
  for (const auto& cancel:source.cancel_facts_snapshot())
    if (!compare(cancel.envelope.producer_sequence,cancel)) return false;
  for (const auto& event:source.non_economic_snapshot())
    if (!compare(event.producer_sequence,event)) return false;
  for (const auto& correction:source.raw_corrections())
    if (!compare(correction.producer_sequence,correction)) return false;
  return matched==count && source.observed_wal_matches_disk(*cut) &&
         registry.verify_cut(registry_cut_,SourceCutMatchMode::Prefix);
}

} // namespace gtrader::execution_flow
