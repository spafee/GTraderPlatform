#include <gtrader/settlement/durable_settlement_inbox_v1.hpp>
#include <gtrader/execution_projection/causal_settlement_evidence_v1.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <span>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <type_traits>
#include <unistd.h>

namespace gtrader::settlement {
namespace {

using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;
using Fields=std::span<const std::uint8_t>;
using Source=positions::PositionSnapshotSourceV2;
using Token=positions::PositionSnapshotTokenV2;
constexpr std::uint64_t kFileMagic=0x31495347; // GSI1
constexpr std::uint64_t kCausalFileMagic=0x32495347; // GSI2
constexpr std::uint64_t kFrameMagic=0x31565347; // GSV1
constexpr std::uint64_t kCommit=0x31524347; // GCR1
constexpr std::size_t kWord=8;
constexpr std::size_t kFrameHeaderSize=3*kWord;
constexpr std::size_t kFrameTailSize=2*kWord;
constexpr std::size_t kMaxPayload=4*1024*1024;
constexpr std::size_t kMaxInbox=64*1024*1024;
constexpr std::size_t kMaxSources=1024;
constexpr std::size_t kMaxLines=8192;

class OpenDescriptor {
  int value_;
public:
  explicit OpenDescriptor(int value):value_(value) {}
  ~OpenDescriptor() { if (value_>=0) ::close(value_); }
  OpenDescriptor(const OpenDescriptor&)=delete;
  OpenDescriptor& operator=(const OpenDescriptor&)=delete;
  int get() const { return value_; }
  int release() { return std::exchange(value_,-1); }
};

void put(Bytes& out,std::uint64_t value) {
  for (unsigned i=0;i<kWord;++i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}

std::uint64_t get(Fields bytes) {
  std::uint64_t value{};
  for (unsigned i=0;i<kWord;++i)
    value|=static_cast<std::uint64_t>(bytes[i])<<(i*8);
  return value;
}

std::uint32_t crc(Fields bytes) {
  std::uint32_t value=~std::uint32_t{0};
  for (const auto byte:bytes) {
    value^=byte;
    for (unsigned bit=0;bit<8;++bit)
      value=(value>>1)^((value&1) ? 0xedb88320U : 0);
  }
  return ~value;
}

struct Reader {
  Fields remaining;

  template<class T>
  bool read(T& value) {
    if constexpr (std::is_enum_v<T>) {
      std::underlying_type_t<T> raw{};
      if (!read(raw)) return false;
      value=static_cast<T>(raw);
    } else {
      if (remaining.size()<kWord) return false;
      const auto raw=get(remaining);
      remaining=remaining.subspan(kWord);
      if constexpr (std::is_same_v<T,std::int64_t>) {
        value=std::bit_cast<std::int64_t>(raw);
      } else {
        if (raw>std::numeric_limits<T>::max()) return false;
        value=static_cast<T>(raw);
      }
    }
    return true;
  }
};

template<class Tuple>
void encode(Bytes& out,const Tuple& fields) {
  std::apply([&](const auto&... value) {
    (put(out,static_cast<std::uint64_t>(value)),...);
  },fields);
}

template<class Tuple>
bool decode(Reader& reader,const Tuple& fields) {
  return std::apply([&](auto&... value) {
    return (reader.read(value) && ...);
  },fields);
}

template<class T>
auto trade_fields(T& trade) {
  auto& e=trade.envelope;
  return std::tie(e.event_id,e.tenant_id,e.partition_key,e.producer_id,
      e.producer_sequence,e.correlation_id,e.causation_id,e.schema_version,
      trade.execution_id,trade.order_id,trade.order_revision,trade.account_id,
      trade.venue_session_id,trade.venue_id,trade.instrument_id,trade.side,
      trade.quantity_lots,trade.price_ticks);
}

template<class T>
auto correction_fields(T& c) {
  auto& s=c.source_key;
  auto& t=c.target_source_key;
  return std::tie(c.source_event_id,c.tenant_id,c.venue_id,c.producer_id,
      c.source_epoch,c.producer_sequence,c.correction_id,
      c.target_source_event_id,c.target.tenant_id,c.target.venue_id,
      c.target.venue_session_id,c.target.execution_id,c.predecessor_revision,
      c.revision,c.kind,s.tenant_id,s.producer_id,s.partition_key,s.epoch,
      s.event_id,t.tenant_id,t.producer_id,t.partition_key,t.epoch,t.event_id);
}

template<class T>
auto replacement_fields(T& t) {
  return std::tie(t.account_id,t.instrument_id,t.side,t.order_id,
      t.order_revision,t.quantity_lots,t.price_ticks);
}

template<class T>
auto token_fields(T& t) {
  return std::tie(t.manifest_generation,t.manifest_device,t.manifest_inode,
      t.oms_device,t.oms_inode,t.oms_size);
}

auto stream_key(const execution::IngressStreamV1& s) {
  return std::tuple{s.tenant_id,s.producer_id,s.partition_key,s.epoch};
}

template<class T>
auto source_fields(T& s) {
  return std::tie(s.stream.tenant_id,s.stream.producer_id,s.stream.partition_key,
      s.stream.epoch,s.device,s.inode,s.durable_sequence,s.classified_sequence,
      s.fact_count,s.correction_id,s.correction_device,s.correction_inode,
      s.reconciled);
}

execution::ExecutionTargetKeyV2 target(const execution::TradeReportV1& trade) {
  return {trade.envelope.tenant_id,trade.venue_id,trade.venue_session_id,
          trade.execution_id};
}

execution::SourceEventKeyV2 origin(const SettlementExecutionLineV1& line) {
  const auto& e=line.original.envelope;
  return {e.tenant_id,e.producer_id,e.partition_key,line.source_epoch,e.event_id};
}

bool valid_view(const Cut& cut,const Token& token,
                const std::vector<SettlementExecutionLineV1>& lines) {
  if (!cut[1] || !cut[2] || cut[3]>UINT32_MAX || !token.manifest_generation ||
      !token.manifest_inode || !token.oms_inode || token.sources.empty() ||
      token.sources.size()>kMaxSources || lines.size()>kMaxLines) return false;
  struct ObservedSource {
    const Source* proof;
    std::uint64_t facts{};
    bool correction{};
  };
  using StreamKey=decltype(stream_key(token.sources.front().stream));
  std::map<StreamKey,ObservedSource> sources;
  for (const auto& source:token.sources) {
    const auto& stream=source.stream;
    const auto key=stream_key(stream);
    const bool reconciled_tail=source.reconciled &&
        source.durable_sequence>source.classified_sequence &&
        source.durable_sequence-source.classified_sequence==1;
    const bool correction_metadata=source.reconciled
        ? source.correction_id && source.correction_inode
        : !source.correction_id && !source.correction_inode &&
            !source.correction_device;
    if (!stream.tenant_id || !stream.producer_id || !stream.partition_key ||
        !stream.epoch || !source.inode ||
        (source.durable_sequence!=source.classified_sequence && !reconciled_tail) ||
        !correction_metadata ||
        (!sources.empty() && !(sources.rbegin()->first<key))) return false;
    sources.emplace(key,ObservedSource{&source});
  }
  execution::ExecutionCorrectionLedgerV2 chain;
  std::optional<execution::ExecutionTargetKeyV2> previous;
  for (const auto& line:lines) {
    const auto& trade=line.original;
    const auto& e=trade.envelope;
    const auto key=target(trade);
    const auto source=sources.find({e.tenant_id,e.producer_id,e.partition_key,
                                    line.source_epoch});
    if ((previous && !(*previous<key)) || !e.valid() ||
        source==sources.end() ||
        e.producer_sequence>source->second.proof->classified_sequence ||
        !trade.order_id || !trade.order_revision || !trade.account_id ||
        !trade.instrument_id || trade.price_ticks<=0 ||
        (trade.side!=contracts::Side::Buy && trade.side!=contracts::Side::Sell) ||
        chain.append_original(key,trade.quantity_lots,origin(line))!=
            execution::CorrectionStatusV2::Applied) return false;
    ++source->second.facts;
    previous=key;
  }
  for (const auto& line:lines) {
    std::uint64_t lots=line.original.quantity_lots;
    auto price=line.original.price_ticks;
    if (line.correction) {
      const auto& correction=*line.correction;
      const auto& source=correction.source_key;
      const auto found=sources.find({source.tenant_id,source.producer_id,
                                     source.partition_key,source.epoch});
      if (found==sources.end() || found->second.correction ||
          !found->second.proof->reconciled ||
          found->second.proof->correction_id!=correction.correction_id ||
          correction.target.tie()!=target(line.original).tie() ||
          correction.target_source_key.tie()!=origin(line).tie() ||
          chain.apply(correction)!=execution::CorrectionStatusV2::Applied)
        return false;
      const auto& proof=*found->second.proof;
      if (proof.durable_sequence!=proof.classified_sequence) {
        // Position also accepts one same-source tail reconciled by OMS/GTR
        // before the older source receives a separate classification frame.
        const auto target_source=origin(line);
        if (correction.producer_sequence!=proof.durable_sequence ||
            StreamKey{target_source.tenant_id,target_source.producer_id,
                      target_source.partition_key,target_source.epoch}!=
                found->first) return false;
      } else if (correction.producer_sequence>proof.classified_sequence) {
        return false;
      }
      found->second.correction=true;
      if (correction.replacement) {
        const auto& replacement=*correction.replacement;
        const auto& original=line.original;
        if (std::tie(replacement.account_id,replacement.instrument_id,
                replacement.side,replacement.order_id,replacement.order_revision)!=
            std::tie(original.account_id,original.instrument_id,original.side,
                original.order_id,original.order_revision)) return false;
        lots=replacement.quantity_lots;
        price=replacement.price_ticks;
      } else {
        lots=0;
        price=0;
      }
    }
    if (line.effective_lots!=lots ||
        line.effective_price_ticks.has_value()!=(price>0) ||
        line.effective_price_ticks.value_or(0)!=price)
      return false;
  }
  for (const auto& [key,source]:sources) {
    (void)key;
    if (source.proof->fact_count!=source.facts ||
        source.proof->reconciled!=source.correction) return false;
  }
  return true;
}

Bytes payload(const Cut& cut,const Token& token,
              const std::vector<SettlementExecutionLineV1>& lines) {
  Bytes out;
  encode(out,cut);
  encode(out,token_fields(token));
  put(out,token.sources.size());
  for (const auto& source:token.sources) encode(out,source_fields(source));
  put(out,lines.size());
  for (const auto& line:lines) {
    encode(out,trade_fields(line.original));
    put(out,line.source_epoch);
    put(out,line.correction.has_value());
    if (!line.correction) continue;
    const auto& c=*line.correction;
    encode(out,correction_fields(c));
    put(out,c.replacement.has_value());
    if (c.replacement) encode(out,replacement_fields(*c.replacement));
  }
  return out;
}

struct View {
  Cut cut{};
  std::vector<SettlementExecutionLineV1> lines;
};

std::optional<View> parse_payload(Fields bytes) {
  Reader reader{bytes};
  View view;
  Token token;
  std::uint64_t count{};
  for (auto& word:view.cut)
    if (!reader.read(word)) return std::nullopt;
  if (!decode(reader,token_fields(token)) || !reader.read(count) ||
      count>kMaxSources) return std::nullopt;
  token.sources.resize(count);
  for (auto& source:token.sources)
    if (!decode(reader,source_fields(source))) return std::nullopt;
  if (!reader.read(count) || count>kMaxLines) return std::nullopt;
  view.lines.resize(count);
  for (auto& line:view.lines) {
    bool corrected{};
    if (!decode(reader,trade_fields(line.original)) ||
        !reader.read(line.source_epoch) || !reader.read(corrected))
      return std::nullopt;
    line.effective_lots=line.original.quantity_lots;
    line.effective_price_ticks=line.original.price_ticks;
    if (!corrected) continue;
    auto& c=line.correction.emplace();
    bool replacement{};
    if (!decode(reader,correction_fields(c)) || !reader.read(replacement))
      return std::nullopt;
    if (replacement) {
      auto& value=c.replacement.emplace();
      if (!decode(reader,replacement_fields(value))) return std::nullopt;
      line.effective_lots=value.quantity_lots;
      line.effective_price_ticks=value.price_ticks;
    } else {
      line.effective_lots=0;
      line.effective_price_ticks.reset();
    }
  }
  if (!reader.remaining.empty() || !valid_view(view.cut,token,view.lines))
    return std::nullopt;
  return view;
}

// The causal payload preserves source prefixes in producer order and the exact
// verified route frames. Paths and the partition/source binding stay fixed.
constexpr auto kCausalPrefixSize=2*kWord;
constexpr auto kCausalFillSize=22*kWord+2*ems::Gro2FrameV1{}.size()+
                               trading_sim::Grc2FrameV1{}.size();
constexpr auto kMaxCausalBinding=32*1024;

struct CausalParts {
  Cut cut{};
  std::uint64_t sequence{};
  Fields binding,prefixes,fills;
};

Fields take(Reader& reader,std::size_t count) {
  if (reader.remaining.size()<count) return {};
  const auto value=reader.remaining.first(count);
  reader.remaining=reader.remaining.subspan(count);
  return value;
}

std::optional<CausalParts> causal_parts(Fields body) {
  Reader reader{body};
  CausalParts parts;
  for (auto& word:parts.cut)
    if (!reader.read(word)) return std::nullopt;
  std::uint64_t binding_size{},count{};
  if (!parts.cut[1] || !parts.cut[2] || parts.cut[3]>UINT32_MAX ||
      !reader.read(parts.sequence) || !parts.sequence ||
      parts.sequence>kMaxPayload/kCausalPrefixSize ||
      !reader.read(binding_size) || !binding_size || binding_size>kMaxCausalBinding)
    return std::nullopt;
  parts.binding=take(reader,static_cast<std::size_t>(binding_size));
  parts.prefixes=take(reader,static_cast<std::size_t>(parts.sequence)*kCausalPrefixSize);
  if (parts.binding.empty() || parts.prefixes.empty() ||
      !reader.read(count) || !count || count>kMaxLines ||
      count>kMaxPayload/kCausalFillSize ||
      reader.remaining.size()!=count*kCausalFillSize) return std::nullopt;
  parts.fills=reader.remaining;
  return parts;
}

bool put_path(Bytes& out,const std::filesystem::path& path) {
  const auto& name=path.native();
  if (name.empty() || name.size()>4096 || name.find('\0')!=std::string::npos)
    return false;
  put(out,name.size());
  out.insert(out.end(),name.begin(),name.end());
  return true;
}

std::optional<Bytes> causal_payload(
    const execution_projection::CausalSettlementEvidenceBatchV1& evidence) {
  const auto& cut=evidence.source_cut();
  const auto fills=evidence.fills();
  const auto prefixes=evidence.prefixes();
  // The existing causal receipt format has no correction records.
  if (!evidence.corrections().empty() ||
      prefixes.size()!=cut.sequence || !cut.sequence ||
      prefixes.size()>kMaxPayload/kCausalPrefixSize ||
      fills.empty() || fills.size()>kMaxLines ||
      fills.size()>kMaxPayload/kCausalFillSize)
    return std::nullopt;

  const auto& binding=evidence.binding();
  const auto& predecessor=binding.predecessor;
  const auto& authority=binding.source_authority;
  const auto& first=fills.front().route;
  Bytes bound;
  encode(bound,std::tuple{binding.identity.partition,binding.identity.epoch,
      binding.identity.preload_fingerprint,predecessor.file.device,
      predecessor.file.inode,predecessor.sequence,predecessor.byte_size,
      predecessor.prefix_crc32,authority.manifest_generation,authority.manifest_device,
      authority.manifest_inode,authority.manifest_checksum,authority.registry_device,
      authority.registry_inode,authority.registry_byte_size,authority.registry_prefix_crc32,
      authority.manifest_path_hash,authority.registry_path_hash});
  for (const auto* path:{&evidence.ingress_path(),&evidence.grc2_path(),
                        &evidence.source_witness_path(),&evidence.manifest_path(),
                        &evidence.registry_path(),&first.gro2.path,&first.decision.path,
                        &first.decision.reference_cut.path}) {
    if (!put_path(bound,*path)) return std::nullopt;
  }
  if (bound.size()>kMaxCausalBinding || 7*kWord+bound.size()+
      prefixes.size()*kCausalPrefixSize+fills.size()*kCausalFillSize>kMaxPayload)
    return std::nullopt;

  Bytes out;
  encode(out,std::tuple{cut.file.device,cut.file.inode,cut.byte_size,cut.prefix_crc32,
                       cut.sequence,bound.size()});
  out.insert(out.end(),bound.begin(),bound.end());
  for (std::size_t i=0;i<prefixes.size();++i) {
    const auto& prefix=prefixes[i];
    if (prefix.sequence!=i+1) return std::nullopt;
    encode(out,std::tuple{prefix.byte_size,prefix.crc32});
  }
  put(out,fills.size());
  for (const auto& fill:fills) {
    const auto& route=fill.route;
    const auto& receipt=route.decision;
    const auto& fields=route.gro2.ready.fields;
    const auto sequence=fill.report.envelope.producer_sequence;
    if (!sequence || sequence>prefixes.size() ||
        fill.source.prefix.sequence!=sequence ||
        fill.source.prefix.byte_size!=prefixes[sequence-1].byte_size ||
        fill.source.prefix.crc32!=prefixes[sequence-1].crc32 ||
        route.gro2.path!=first.gro2.path || receipt.path!=first.decision.path ||
        receipt.reference_cut.path!=first.decision.reference_cut.path ||
        fields[17]!=route.causal.byte_cut || fields[18]!=route.causal.device ||
        fields[19]!=route.causal.inode || fields[20]!=route.causal.frame_crc ||
        fields[21]!=route.causal.prefix_crc || fields[24]!=receipt.device ||
        fields[25]!=receipt.inode || fields[26]!=receipt.record_index ||
        fields[27]!=receipt.frame_crc ||
        fields[28]!=strategy_sim::candidate_receipt_fingerprint(receipt))
      return std::nullopt;
    const auto grc2=trading_sim::encode_grc2(route.causal.record);
    const auto ready=ems::encode_gro2(route.gro2.ready);
    const auto unknown=ems::encode_gro2(route.gro2.unknown);
    if (!grc2 || !ready || !unknown) return std::nullopt;
    encode(out,trade_fields(fill.report));
    encode(out,std::tuple{route.gro2.device,route.gro2.inode,
                          route.gro2.ready_offset,route.gro2.unknown_offset});
    out.insert(out.end(),grc2->begin(),grc2->end());
    out.insert(out.end(),ready->begin(),ready->end());
    out.insert(out.end(),unknown->begin(),unknown->end());
  }
  return out;
}

bool valid_causal_route(Reader& fill,const execution::TradeReportV1& report,
    const CausalSettlementInboxSourceV1& source,Fields prefixes) {
  std::array<std::uint64_t,4> gro2{};
  for (auto& word:gro2)
    if (!fill.read(word)) return false;
  constexpr auto kGro2Size=ems::Gro2FrameV1{}.size();
  const auto grc2=take(fill,trading_sim::Grc2FrameV1{}.size());
  const auto ready=ems::decode_gro2(take(fill,kGro2Size));
  const auto unknown=ems::decode_gro2(take(fill,kGro2Size));
  if (!gro2[1] || gro2[2]>=gro2[3] || gro2[2]%kGro2Size || gro2[3]%kGro2Size ||
      !ready || !unknown || ready->kind!=ems::Gro2KindV1::Ready ||
      unknown->kind!=ems::Gro2KindV1::Unknown ||
      (ready->version!=3 && ready->version!=ems::kGro2LiveProofVersion &&
       ready->version!=ems::kGro2PromotedProofVersion) ||
      unknown->version!=ready->version ||
      ready->fields[0]!=unknown->fields[0]) return false;
  const auto& f=ready->fields;
  if (ready->version==ems::kGro2PromotedProofVersion ? !f[47] : f[47])
    return false;
  const auto record=trading_sim::decode_grc2(grc2,{f[13],f[14],f[15]},f[16]);
  const auto& event=report.envelope;
  if (!record || record->prepared_status!=trading_sim::RiskOmsStatusV1::Ready ||
      record->prospective_token!=f[10] ||
      stream_key(record->ingress.stream)!=stream_key(source.stream) ||
      record->ingress.file.device!=source.file.device ||
      record->ingress.file.inode!=source.file.inode ||
      !record->ingress.sequence || record->ingress.sequence>=event.producer_sequence ||
      f[0]!=event.correlation_id || f[2]!=event.tenant_id ||
      f[3]!=report.account_id || f[4]!=report.order_id ||
      f[5]!=report.order_revision || f[7]!=report.venue_id ||
      f[8]!=report.instrument_id || f[9]<report.quantity_lots ||
      f[11]!=static_cast<std::uint8_t>(report.side) ||
      f[46]!=report.venue_session_id) return false;
  const auto& command=record->command;
  const auto& intent=command.intent;
  const auto price=std::bit_cast<std::int64_t>(f[12]);
  if (f[1]!=intent.intent_id || f[2]!=intent.tenant_id || f[3]!=intent.account_id ||
      f[4]!=command.order_id || f[5]!=command.order_revision ||
      f[6]!=command.reservation_id || f[7]!=intent.venue_id ||
      f[8]!=intent.instrument_id || f[9]!=intent.open_quantity_lots ||
      f[11]!=static_cast<std::uint8_t>(intent.side) || price!=intent.limit_price_ticks ||
      f[22]!=command.risk_command_id || f[23]!=command.oms_command_id ||
      (report.side==contracts::Side::Buy ? report.price_ticks>price
                                        : report.price_ticks<price))
    return false;
  const auto admission_prefix=prefixes.subspan(
      static_cast<std::size_t>(record->ingress.sequence-1)*kCausalPrefixSize);
  return get(admission_prefix)==record->ingress.byte_size &&
         get(admission_prefix.subspan(kWord))==record->ingress.prefix_crc32;
}

std::optional<View> parse_causal_view(Fields body,
    const CausalSettlementInboxSourceV1& source) {
  const auto parts=causal_parts(body);
  if (!parts || parts->cut[0]!=source.file.device || parts->cut[1]!=source.file.inode)
    return std::nullopt;
  std::uint64_t offset{};
  auto prefixes=parts->prefixes;
  while (!prefixes.empty()) {
    const auto size=get(prefixes);
    const auto checksum=get(prefixes.subspan(kWord));
    if (size<=offset || checksum>UINT32_MAX) return std::nullopt;
    offset=size;
    prefixes=prefixes.subspan(kCausalPrefixSize);
    if (prefixes.empty() && (size!=parts->cut[2] || checksum!=parts->cut[3]))
      return std::nullopt;
  }

  View view{parts->cut,{}};
  view.lines.reserve(parts->fills.size()/kCausalFillSize);
  Reader fills{parts->fills};
  std::uint64_t last_sequence{};
  while (!fills.remaining.empty()) {
    Reader row{take(fills,kCausalFillSize)};
    execution::TradeReportV1 report;
    if (!decode(row,trade_fields(report))) return std::nullopt;
    const auto& e=report.envelope;
    if (!e.valid() || e.tenant_id!=source.stream.tenant_id ||
        e.producer_id!=source.stream.producer_id ||
        e.partition_key!=source.stream.partition_key ||
        e.producer_sequence<=last_sequence || e.producer_sequence>parts->sequence ||
        !report.execution_id || !report.quantity_lots || report.price_ticks<=0 ||
        (report.side!=contracts::Side::Buy && report.side!=contracts::Side::Sell) ||
        !valid_causal_route(row,report,source,parts->prefixes)) return std::nullopt;
    last_sequence=e.producer_sequence;
    view.lines.push_back({report,source.stream.epoch,report.quantity_lots,
                          report.price_ticks,{}});
  }

  const auto key=[](const SettlementExecutionLineV1& line) {
    return target(line.original);
  };
  std::ranges::sort(view.lines,std::less<>{},key);
  if (std::ranges::adjacent_find(view.lines,[](const auto& left,const auto& right) {
        return left.tie()==right.tie();
      },key)!=view.lines.end()) return std::nullopt;
  return view;
}

bool causal_follows(Fields before,Fields after) {
  const auto old=causal_parts(before);
  const auto next=causal_parts(after);
  if (!old || !next || old->sequence>=next->sequence ||
      !std::ranges::equal(old->binding,next->binding) ||
      !std::ranges::equal(old->prefixes,next->prefixes.first(old->prefixes.size())) ||
      old->fills.size()>next->fills.size() ||
      !std::ranges::equal(old->fills,next->fills.first(old->fills.size())))
    return false;
  if (old->fills.size()==next->fills.size()) return true;
  Reader first_new{next->fills.subspan(old->fills.size(),kCausalFillSize)};
  execution::TradeReportV1 report;
  return decode(first_new,trade_fields(report)) &&
         report.envelope.producer_sequence>old->sequence;
}

bool follows(const std::vector<SettlementExecutionLineV1>& older,
             const std::vector<SettlementExecutionLineV1>& newer) {
  auto next=newer.begin();
  for (const auto& prior:older) {
    const auto key=target(prior.original);
    next=std::lower_bound(next,newer.end(),key,[](const auto& line,const auto& id) {
      return target(line.original)<id;
    });
    if (next==newer.end() || target(next->original).tie()!=key.tie() ||
        trade_fields(prior.original)!=trade_fields(next->original) ||
        prior.source_epoch!=next->source_epoch ||
        (prior.correction && (!next->correction ||
         prior.correction->tie()!=next->correction->tie()))) return false;
    ++next;
  }
  return true;
}

Bytes file_header(std::uint64_t consumer,
                  const std::array<std::uint64_t,2>& checkpoint,
                  const std::array<std::uint64_t,2>& inbox,
                  const std::optional<CausalSettlementInboxSourceV1>& causal) {
  Bytes header;
  encode(header,std::tuple{causal ? kCausalFileMagic : kFileMagic,
                          causal ? std::uint64_t{2} : std::uint64_t{1},consumer,
                          checkpoint[0],checkpoint[1],inbox[0],inbox[1]});
  if (causal) encode(header,stream_key(causal->stream));
  put(header,crc(header));
  return header;
}

bool partial_frame_header(Fields bytes) {
  Bytes expected;
  put(expected,kFrameMagic);
  if (bytes.size()<=kWord)
    return std::ranges::equal(bytes,Fields(expected).first(bytes.size()));
  if (!std::ranges::equal(bytes.first(kWord),expected)) return false;
  if (bytes.size()<2*kWord) {
    Bytes length(kWord);
    std::ranges::copy(bytes.subspan(kWord),length.begin());
    return get(length)<=kMaxPayload;
  }
  const auto length=get(bytes.subspan(kWord));
  if (!length || length>kMaxPayload) return false;
  put(expected,length);
  put(expected,crc(expected));
  return std::ranges::equal(bytes,Fields(expected).first(bytes.size()));
}

bool partial_frame_body(Fields remaining,std::size_t length) {
  if (remaining.size()<kFrameHeaderSize+length) return true;
  const auto body=remaining.subspan(kFrameHeaderSize,length);
  const auto tail=remaining.subspan(kFrameHeaderSize+length);
  Bytes expected;
  put(expected,crc(body));
  put(expected,kCommit);
  return std::ranges::equal(tail,Fields(expected).first(tail.size()));
}

bool read_at(int fd,std::size_t position,std::span<std::uint8_t> output) {
  while (!output.empty()) {
    const auto count=::pread(fd,output.data(),output.size(),
                             static_cast<off_t>(position));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    position+=static_cast<std::size_t>(count);
    output=output.subspan(static_cast<std::size_t>(count));
  }
  return true;
}

bool write_all(int fd,Fields bytes) {
  while (!bytes.empty()) {
    const auto count=::write(fd,bytes.data(),bytes.size());
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    bytes=bytes.subspan(static_cast<std::size_t>(count));
  }
  return true;
}

std::optional<std::size_t> named_size(int fd,const std::filesystem::path& path) {
  struct stat held{},named{};
  if (::fstat(fd,&held)!=0 || ::lstat(path.c_str(),&named)!=0 ||
      !S_ISREG(held.st_mode) || !S_ISREG(named.st_mode) ||
      held.st_dev!=named.st_dev || held.st_ino!=named.st_ino ||
      held.st_size!=named.st_size || held.st_size<0 ||
      static_cast<std::uintmax_t>(held.st_size)>kMaxInbox) return std::nullopt;
  return static_cast<std::size_t>(held.st_size);
}

bool matches_bytes(int fd,const std::filesystem::path& path,Fields prefix,
                   Fields suffix={}) {
  const auto size=prefix.size()+suffix.size();
  if (named_size(fd,path)!=size) return false;
  std::array<std::uint8_t,8192> buffer{};
  std::size_t offset{};
  for (auto bytes:{prefix,suffix}) {
    while (!bytes.empty()) {
      const auto count=std::min(bytes.size(),buffer.size());
      const auto chunk=std::span(buffer).first(count);
      if (!read_at(fd,offset,chunk) ||
          !std::ranges::equal(chunk,bytes.first(count))) return false;
      offset+=count;
      bytes=bytes.subspan(count);
    }
  }
  return named_size(fd,path)==size;
}

bool named_directory(int fd,const std::filesystem::path& path) {
  struct stat held{},named{};
  return ::fstat(fd,&held)==0 && ::stat(path.c_str(),&named)==0 &&
      S_ISDIR(held.st_mode) && S_ISDIR(named.st_mode) &&
      held.st_dev==named.st_dev && held.st_ino==named.st_ino;
}

} // namespace

DurableSettlementInboxV1::DurableSettlementInboxV1(
    std::filesystem::path path,std::uint64_t consumer_id,
    std::array<std::uint64_t,2> checkpoint_identity,
    SettlementInboxOpenModeV1 mode,
    std::function<int(int)> before_sync)
    : path_(std::move(path)),checkpoint_identity_(checkpoint_identity),
      before_sync_(std::move(before_sync)) {
  open_inbox(consumer_id,mode);
}

DurableSettlementInboxV1::DurableSettlementInboxV1(
    std::filesystem::path path,std::uint64_t consumer_id,
    CausalSettlementInboxSourceV1 source,SettlementInboxOpenModeV1 mode,
    std::function<int(int)> before_sync)
    :path_(std::move(path)),checkpoint_identity_{source.file.device,source.file.inode},
     causal_source_(source),before_sync_(std::move(before_sync)) {
  const auto& stream=source.stream;
  if (stream.tenant_id && stream.producer_id && stream.partition_key && stream.epoch)
    open_inbox(consumer_id,mode);
}

void DurableSettlementInboxV1::open_inbox(std::uint64_t consumer_id,
    SettlementInboxOpenModeV1 mode) {
  if (path_.empty() || !consumer_id || !checkpoint_identity_[1]) return;
  runtime::RetirementPublicationFenceV1 fence(owner_pid_);
  const bool create=mode==SettlementInboxOpenModeV1::CreateNew;
  const auto flags=O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK;
  OpenDescriptor inbox(create ? ::open(path_.c_str(),flags|O_CREAT|O_EXCL,0600) :
                                ::open(path_.c_str(),flags));
  descriptor_=inbox.get();
  if (descriptor_<0) return;
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)==0 && open_file(consumer_id,create)) {
    const auto parent=path_.has_parent_path() ? path_.parent_path() :
                                               std::filesystem::path{"."};
    OpenDescriptor directory(::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
    const auto fd=directory.get();
    if (fd>=0)
      ready_=named_directory(fd,parent) && sync(fd) &&
          named_directory(fd,parent) && matches_disk();
  }
  descriptor_=ready_ ? inbox.release() : -1;
}

DurableSettlementInboxV1::~DurableSettlementInboxV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

bool DurableSettlementInboxV1::sync(int fd) const {
  try {
    if (before_sync_ && before_sync_(fd)!=0) return false;
  } catch (...) {
    return false;
  }
  return ::fsync(fd)==0;
}

bool DurableSettlementInboxV1::matches_disk() const {
  return matches_bytes(descriptor_,path_,committed_);
}

bool DurableSettlementInboxV1::open_file(std::uint64_t consumer_id,bool created) {
  const auto size=named_size(descriptor_,path_);
  struct stat held{};
  if (!size || ::fstat(descriptor_,&held)!=0) return false;
  const auto expected_header=file_header(consumer_id,checkpoint_identity_,
      {static_cast<std::uint64_t>(held.st_dev),
       static_cast<std::uint64_t>(held.st_ino)},causal_source_);
  const auto header_size=expected_header.size();
  if (created) {
    if (*size!=0 || !write_all(descriptor_,expected_header) ||
        !sync(descriptor_))
      return false;
    committed_=expected_header;
    return matches_disk();
  }
  if (*size<header_size) return false;
  committed_.resize(*size);
  if (!read_at(descriptor_,0,committed_) || !matches_disk() ||
      !std::ranges::equal(Fields(committed_).first(header_size),expected_header))
    return false;
  std::size_t offset=header_size;
  while (offset<committed_.size()) {
    const auto remaining=Fields(committed_).subspan(offset);
    if (remaining.size()<kFrameHeaderSize) {
      if (!partial_frame_header(remaining)) return false;
      break;
    }
    const auto length=get(remaining.subspan(kWord));
    if (get(remaining)!=kFrameMagic || !length || length>kMaxPayload ||
        crc(remaining.first(2*kWord))!=get(remaining.subspan(2*kWord)))
      return false;
    const auto frame_size=kFrameHeaderSize+length+kFrameTailSize;
    if (remaining.size()<frame_size) {
      if (!partial_frame_body(remaining,length)) return false;
      break;
    }
    const auto body=remaining.subspan(kFrameHeaderSize,length);
    const auto tail=remaining.subspan(kFrameHeaderSize+length);
    if (crc(body)!=get(tail) || get(tail.subspan(kWord))!=kCommit)
      return false;
    auto view=causal_source_ ? parse_causal_view(body,*causal_source_) : parse_payload(body);
    if (!view || view->cut[0]!=checkpoint_identity_[0] ||
        view->cut[1]!=checkpoint_identity_[1] ||
        (!receipts_.empty() && view->cut[2]<=receipts_.rbegin()->first) ||
        !follows(latest_lines_,view->lines) || !preserves_causal_prefix(body)) return false;
    receipts_.emplace(view->cut[2],std::pair{offset+kFrameHeaderSize,length});
    latest_lines_=std::move(view->lines);
    offset+=frame_size;
  }
  if (offset<committed_.size()) {
    if (!matches_disk() || ::ftruncate(descriptor_,static_cast<off_t>(offset))!=0)
      return false;
    committed_.resize(offset);
  }
  return sync(descriptor_) && matches_disk();
}

SettlementInboxResultV1 DurableSettlementInboxV1::deliver(
    const SettlementFactHandoffV1& handoff) {
  if (causal_source_ || owner_pid_!=::getpid()) return {};
  runtime::RetirementPublicationFenceV1 fence(owner_pid_);
  if (!ready_ || !matches_disk()) {
    ready_=false;
    return {};
  }
  const auto cut=handoff.checkpoint_cut();
  const auto& token=handoff.snapshot_token();
  const auto& lines=handoff.lines();
  if (token.sources.size()>kMaxSources || lines.size()>kMaxLines) return {};
  if (cut[0]!=checkpoint_identity_[0] || cut[1]!=checkpoint_identity_[1] ||
      !valid_view(cut,token,lines))
    return {SettlementInboxStatusV1::Conflict,{}};
  const auto status=commit_view(cut[2],payload(cut,token,lines),lines);
  return {status,status==SettlementInboxStatusV1::Committed ||
                 status==SettlementInboxStatusV1::Replay ? std::optional{cut} : std::nullopt};
}

CausalSettlementInboxResultV1 DurableSettlementInboxV1::deliver(
    const execution_projection::CausalSettlementEvidenceBatchV1& evidence) {
  if (!causal_source_ || owner_pid_!=::getpid()) return {};
  runtime::RetirementPublicationFenceV1 fence(owner_pid_);
  if (!ready_ || !matches_disk()) {
    ready_=false;
    return {};
  }
  const auto& cut=evidence.source_cut();
  if (stream_key(cut.stream)!=stream_key(causal_source_->stream) ||
      cut.file.device!=causal_source_->file.device ||
      cut.file.inode!=causal_source_->file.inode)
    return {SettlementInboxStatusV1::Conflict,{}};
  auto body=causal_payload(evidence);
  if (!body || body->size()>kMaxPayload) return {};
  auto view=parse_causal_view(*body,*causal_source_);
  if (!view) return {SettlementInboxStatusV1::Conflict,{}};
  const auto status=commit_view(cut.byte_size,*body,view->lines);
  return {status,status==SettlementInboxStatusV1::Committed ||
                 status==SettlementInboxStatusV1::Replay ? std::optional{cut} : std::nullopt};
}

bool DurableSettlementInboxV1::preserves_causal_prefix(Fields next) const {
  if (!causal_source_ || receipts_.empty()) return true;
  const auto [offset,size]=receipts_.rbegin()->second;
  return causal_follows(Fields(committed_).subspan(offset,size),next);
}

SettlementInboxStatusV1 DurableSettlementInboxV1::commit_view(std::uint64_t cut_offset,
    const Bytes& body,const std::vector<SettlementExecutionLineV1>& lines) {
  using Status=SettlementInboxStatusV1;
  if (const auto previous=receipts_.find(cut_offset); previous!=receipts_.end()) {
    const auto [offset,size]=previous->second;
    return std::ranges::equal(Fields(committed_).subspan(offset,size),body)
        ? Status::Replay : Status::Conflict;
  }
  if ((!receipts_.empty() && cut_offset<=receipts_.rbegin()->first) ||
      !follows(latest_lines_,lines) || !preserves_causal_prefix(body))
    return Status::Conflict;
  if (body.size()>kMaxPayload ||
      committed_.size()+kFrameHeaderSize+body.size()+kFrameTailSize>kMaxInbox)
    return Status::Unavailable;

  auto applied_lines=lines;
  Bytes frame;
  put(frame,kFrameMagic);
  put(frame,body.size());
  put(frame,crc(frame));
  frame.insert(frame.end(),body.begin(),body.end());
  put(frame,crc(body));
  put(frame,kCommit);
  const auto prepared=Fields(frame).first(frame.size()-kWord);
  const auto marker=Fields(frame).last(kWord);
  ready_=false;
  if (!write_all(descriptor_,prepared) || !sync(descriptor_) ||
      !matches_bytes(descriptor_,path_,committed_,prepared) ||
      !write_all(descriptor_,marker) || !sync(descriptor_) ||
      !matches_bytes(descriptor_,path_,committed_,frame)) return Status::Unavailable;
  receipts_.emplace(cut_offset,
      std::pair{committed_.size()+kFrameHeaderSize,body.size()});
  committed_.insert(committed_.end(),frame.begin(),frame.end());
  latest_lines_=std::move(applied_lines);
  ready_=true;
  return Status::Committed;
}

std::optional<std::vector<SettlementExecutionLineV1>>
DurableSettlementInboxV1::latest_lines() const {
  if (owner_pid_!=::getpid()) return std::nullopt;
  runtime::RetirementPublicationFenceV1 fence(owner_pid_);
  if (!ready_ || !matches_disk() || receipts_.empty()) return std::nullopt;
  return latest_lines_;
}

} // namespace gtrader::settlement
