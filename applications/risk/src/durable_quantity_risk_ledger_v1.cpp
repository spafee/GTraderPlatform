#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>
#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::risk {
namespace {
constexpr std::size_t kFrame=212;
constexpr std::size_t kCorrectionFrame=436;
constexpr std::uint32_t kMarker=0x434f4d54;
using Bytes=std::vector<std::uint8_t>;
using Fields=std::array<std::uint64_t,24>;
using CorrectionFields=std::array<std::uint64_t,52>;

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8)|bytes[at+static_cast<std::size_t>(i)];
  return value;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size,
                  std::uint32_t running=0xffffffffU) {
  std::uint32_t result=running;
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return ~result;
}
Bytes encode(std::uint16_t type,const Fields& fields) {
  Bytes bytes{'G','R','K','1'};
  put(bytes,kFrame,4); put(bytes,1,2); put(bytes,type,2);
  for (const auto field:fields) put(bytes,field,8);
  put(bytes,crc(bytes.data(),bytes.size()),4); put(bytes,kMarker,4);
  return bytes;
}
bool decode(const Bytes& bytes,std::uint16_t& type,Fields& fields) {
  if (bytes.size()!=kFrame || bytes[0]!='G' || bytes[1]!='R' ||
      bytes[2]!='K' || bytes[3]!='1' || get(bytes,4,4)!=kFrame ||
      get(bytes,8,2)!=1 || get(bytes,kFrame-4,4)!=kMarker ||
      get(bytes,kFrame-8,4)!=crc(bytes.data(),kFrame-8)) return false;
  type=static_cast<std::uint16_t>(get(bytes,10,2));
  if (type<1 || type>9) return false;
  for (std::size_t i=0;i<fields.size();++i)
    fields[i]=get(bytes,12+i*8,8);
  return true;
}
Bytes encode_correction(const CorrectionFields& fields) {
  Bytes bytes{'G','R','K','2'};
  put(bytes,kCorrectionFrame,4); put(bytes,2,2); put(bytes,9,2);
  for (const auto field:fields) put(bytes,field,8);
  put(bytes,crc(bytes.data(),bytes.size()),4); put(bytes,kMarker,4);
  return bytes;
}
bool decode_correction(const Bytes& bytes,CorrectionFields& fields) {
  if (bytes.size()!=kCorrectionFrame || bytes[0]!='G' || bytes[1]!='R' ||
      bytes[2]!='K' || bytes[3]!='2' ||
      get(bytes,4,4)!=kCorrectionFrame || get(bytes,8,2)!=2 ||
      get(bytes,10,2)!=9 || get(bytes,kCorrectionFrame-4,4)!=kMarker ||
      get(bytes,kCorrectionFrame-8,4)!=
          crc(bytes.data(),kCorrectionFrame-8)) return false;
  for (std::size_t i=0;i<fields.size();++i)
    fields[i]=get(bytes,12+i*8,8);
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
std::optional<std::array<std::uint64_t,3>> named_cut(
    const std::filesystem::path& path) {
  struct stat info{};
  if (::lstat(path.c_str(),&info)!=0 || !S_ISREG(info.st_mode) ||
      info.st_size<0) return std::nullopt;
  return std::array<std::uint64_t,3>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size)};
}
std::optional<std::uint32_t> prefix_crc(
    const std::filesystem::path& path,std::uint64_t size,
    std::uint64_t device,std::uint64_t inode) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  if (::fstat(fd,&before)!=0 || !S_ISREG(before.st_mode) ||
      before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=device ||
      static_cast<std::uint64_t>(before.st_ino)!=inode ||
      static_cast<std::uint64_t>(before.st_size)<size ||
      !same_file(fd,path)) {
    ::close(fd); return std::nullopt;
  }
  std::uint32_t result=0xffffffffU;
  std::array<std::uint8_t,4096> buffer{};
  std::uint64_t at{};
  while (at<size) {
    const auto wanted=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),size-at));
    const auto n=::pread(fd,buffer.data(),wanted,static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { ::close(fd); return std::nullopt; }
    for (ssize_t i=0;i<n;++i) {
      result^=buffer[static_cast<std::size_t>(i)];
      for (int bit=0;bit<8;++bit) {
        const auto mask=0U-(result&1U);
        result=(result>>1U)^(0xedb88320U&mask);
      }
    }
    at+=static_cast<std::uint64_t>(n);
  }
  const bool valid=same_file(fd,path) && ::fstat(fd,&after)==0 &&
      after.st_size==before.st_size &&
#ifdef __APPLE__
      after.st_mtimespec.tv_sec==before.st_mtimespec.tv_sec &&
      after.st_mtimespec.tv_nsec==before.st_mtimespec.tv_nsec &&
      after.st_ctimespec.tv_sec==before.st_ctimespec.tv_sec &&
      after.st_ctimespec.tv_nsec==before.st_ctimespec.tv_nsec &&
#else
      after.st_mtim.tv_sec==before.st_mtim.tv_sec &&
      after.st_mtim.tv_nsec==before.st_mtim.tv_nsec &&
      after.st_ctim.tv_sec==before.st_ctim.tv_sec &&
      after.st_ctim.tv_nsec==before.st_ctim.tv_nsec &&
#endif
      after.st_size>=0 &&
      static_cast<std::uint64_t>(after.st_size)>=size;
  ::close(fd);
  return valid ? std::optional<std::uint32_t>(~result) : std::nullopt;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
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
    const auto n=::read(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool same_stream(const execution::IngressStreamV1& stream,
                 const execution::TradeReportV1& report,
                 std::uint64_t epoch) {
  return stream.tenant_id==report.envelope.tenant_id &&
         stream.producer_id==report.envelope.producer_id &&
         stream.partition_key==report.envelope.partition_key &&
         stream.epoch==epoch;
}
bool same_stream(const execution::IngressStreamV1& stream,
                 const contracts::ExternalCancelConfirmedV1& fact,
                 std::uint64_t epoch) {
  return stream.tenant_id==fact.envelope.tenant_id &&
         stream.producer_id==fact.envelope.producer_id &&
         stream.partition_key==fact.envelope.partition_key &&
         stream.epoch==epoch;
}
auto cancel_key(const contracts::ExternalCancelConfirmedV1& fact) {
  return std::tuple{fact.envelope.tenant_id,fact.venue_id,
                    fact.venue_session_id,fact.cancel_ack_id};
}
void encode_cancel(Fields& fields,std::uint64_t token,
                   const contracts::ExternalCancelConfirmedV1& fact,
                   std::uint64_t epoch,std::uint64_t device,
                   std::uint64_t inode,std::uint64_t oms_command_id) {
  const auto& e=fact.envelope;
  fields={token,e.event_id,e.tenant_id,e.partition_key,e.producer_id,
      e.producer_sequence,e.correlation_id,e.causation_id,e.schema_version,
      fact.venue_id,fact.venue_session_id,fact.cancel_ack_id,
      fact.cancel_request_id,fact.account_id,fact.order_id,
      fact.order_revision,fact.reservation_id,fact.instrument_id,
      static_cast<std::uint64_t>(fact.side),fact.cancelled_lots,
      epoch,device,inode,oms_command_id};
}
contracts::ExternalCancelConfirmedV1 decode_cancel(const Fields& fields) {
  return {{fields[1],fields[2],fields[3],fields[4],fields[5],fields[6],
           fields[7],static_cast<std::uint32_t>(fields[8])},
      fields[9],fields[10],fields[11],fields[12],fields[13],
      fields[14],fields[15],fields[16],fields[17],
      static_cast<contracts::Side>(fields[18]),fields[19]};
}
bool confirmed_cancel(const execution::ExecutionIngressJournal& ingress,
                      const contracts::ExternalCancelConfirmedV1& fact) {
  if (!ingress.healthy() || !ingress.path_identity_matches()) return false;
  const auto facts=ingress.cancel_facts_snapshot();
  return std::find(facts.begin(),facts.end(),fact)!=facts.end();
}
bool same_report(const execution::TradeReportV1& a,
                 const execution::TradeReportV1& b) {
  const auto& x=a.envelope;
  const auto& y=b.envelope;
  return std::tie(x.event_id,x.tenant_id,x.partition_key,x.producer_id,
      x.producer_sequence,x.correlation_id,x.causation_id,x.schema_version,
      a.execution_id,a.order_id,a.order_revision,a.account_id,
      a.venue_session_id,a.venue_id,a.instrument_id,a.side,a.quantity_lots,
      a.price_ticks)==
      std::tie(y.event_id,y.tenant_id,y.partition_key,y.producer_id,
      y.producer_sequence,y.correlation_id,y.causation_id,y.schema_version,
      b.execution_id,b.order_id,b.order_revision,b.account_id,
      b.venue_session_id,b.venue_id,b.instrument_id,b.side,b.quantity_lots,
      b.price_ticks);
}
const execution_flow::HistoricalArchiveFactV1* archived_report(
    const execution_flow::HistoricalFactArchiveV1& archive,
    std::size_t source_index,const execution::TradeReportV1& report) {
  const auto found=std::find_if(archive.facts().begin(),archive.facts().end(),
      [&](const auto& fact) {
        const auto* saved=std::get_if<execution::TradeReportV1>(&fact.value);
        return fact.source_index==source_index && saved &&
            same_report(*saved,report);
      });
  return found==archive.facts().end() ? nullptr : &*found;
}
bool archived_cancel(const execution_flow::HistoricalFactArchiveV1& archive,
                     std::size_t source_index,
                     const contracts::ExternalCancelConfirmedV1& cancel) {
  return std::any_of(archive.facts().begin(),archive.facts().end(),
      [&](const auto& fact) {
        const auto* saved=std::get_if<contracts::ExternalCancelConfirmedV1>(
            &fact.value);
        return fact.source_index==source_index && saved && *saved==cancel;
      });
}
bool archived_correction(
    const execution_flow::HistoricalFactArchiveV1& archive,
    std::size_t source_index,
    const execution::ExecutionCorrectionV2& correction) {
  return std::any_of(archive.facts().begin(),archive.facts().end(),
      [&](const auto& fact) {
        const auto* saved=std::get_if<execution::ExecutionCorrectionV2>(
            &fact.value);
        return fact.source_index==source_index &&
            fact.sequence==correction.producer_sequence && saved &&
            saved->tie()==correction.tie();
      });
}
bool same_liabilities(
    const RiskLiabilitySnapshotV1& actual,
    const execution_flow::MaterializedBaselinePayloadV1& expected) {
  std::vector<execution_flow::MaterializedRiskScopeV1> scopes;
  std::vector<execution_flow::MaterializedRiskTokenV1> tokens;
  for (const auto& item:actual.scopes)
    scopes.push_back({item.scope.tenant_id,item.scope.account_id,
        item.scope.instrument_id,item.maximum_lots,item.reserved_lots});
  for (const auto& item:actual.tokens) {
    const auto& intent=item.admission.intent;
    tokens.push_back({item.admission.token,intent.tenant_id,
        intent.account_id,intent.instrument_id,item.admission.command_id,
        intent.intent_id,intent.open_quantity_lots,item.remaining_lots,
        item.cancelled_pending_late_fill,item.order_id,item.order_revision,
        item.reservation_id,item.cancel_fact ?
            item.cancel_fact->envelope.event_id : 0});
  }
  return scopes==expected.risk_scopes && tokens==expected.risk_tokens;
}
auto report_key(const execution::TradeReportV1& report) {
  return std::tuple{report.envelope.tenant_id,report.venue_id,
                    report.venue_session_id,report.execution_id};
}
auto pending_key(const Fields& fields) {
  return std::tuple{fields[3],fields[4],fields[5],fields[2]};
}
Fields pending_fields(std::uint64_t token,
    const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& event,
    std::uint64_t oms_command_id,
    const execution::IngressFileIdentityV1& identity,
    const execution::CorrectionFileIdentityV2& correction_file) {
  Fields fields{};
  fields[0]=token; fields[1]=oms_command_id;
  fields[2]=event.correction_id;
  fields[3]=event.tenant_id; fields[4]=event.venue_id;
  fields[5]=event.target.venue_session_id;
  fields[6]=event.target.execution_id;
  fields[7]=event.source_key.tenant_id;
  fields[8]=event.source_key.producer_id;
  fields[9]=event.source_key.partition_key;
  fields[10]=event.source_key.epoch;
  fields[11]=event.source_key.event_id;
  fields[12]=event.target_source_key.epoch;
  fields[13]=event.target_source_key.event_id;
  fields[14]=static_cast<std::uint64_t>(event.kind);
  fields[15]=event.predecessor_revision; fields[16]=event.revision;
  fields[17]=original.quantity_lots;
  fields[18]=event.kind==execution::CorrectionKindV2::Reverse
      ? 0 : event.replacement->quantity_lots;
  fields[19]=std::bit_cast<std::uint64_t>(original.price_ticks);
  fields[20]=identity.device; fields[21]=identity.inode;
  fields[22]=correction_file.device; fields[23]=correction_file.inode;
  return fields;
}
void encode_report(Fields& fields,std::uint64_t token,
                   const execution::TradeReportV1& report,
                   std::uint64_t epoch,std::uint64_t device,
                   std::uint64_t inode) {
  fields[0]=token;
  fields[1]=report.envelope.event_id;
  fields[2]=report.envelope.tenant_id;
  fields[3]=report.envelope.partition_key;
  fields[4]=report.envelope.producer_id;
  fields[5]=report.envelope.producer_sequence;
  fields[6]=report.envelope.correlation_id;
  fields[7]=report.envelope.causation_id;
  fields[8]=report.envelope.schema_version;
  fields[9]=report.execution_id;
  fields[10]=report.order_id;
  fields[11]=report.order_revision;
  fields[12]=report.account_id;
  fields[13]=report.venue_session_id;
  fields[14]=report.venue_id;
  fields[15]=report.instrument_id;
  fields[16]=static_cast<std::uint64_t>(report.side);
  fields[17]=report.quantity_lots;
  fields[18]=std::bit_cast<std::uint64_t>(report.price_ticks);
  fields[19]=epoch; fields[20]=device; fields[21]=inode;
  fields[22]=static_cast<std::uint64_t>(ConsumeStatusV1::Applied);
}
execution::TradeReportV1 decode_report(const Fields& fields) {
  return {{fields[1],fields[2],fields[3],fields[4],fields[5],fields[6],
           fields[7],static_cast<std::uint32_t>(fields[8])},
          fields[9],fields[10],fields[11],fields[12],fields[13],
          fields[14],fields[15],static_cast<contracts::Side>(fields[16]),
          fields[17],std::bit_cast<std::int64_t>(fields[18])};
}
auto correction_key(const execution::ExecutionCorrectionV2& event) {
  return std::tuple{event.tenant_id,event.venue_id,
                    event.target.venue_session_id,event.correction_id};
}
auto correction_key(const CorrectionFields& fields) {
  return std::tuple{fields[8],fields[9],fields[10],fields[2]};
}
std::optional<CorrectionFields> correction_fields(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::IngressStreamV1& original_stream,
    const execution::ExecutionCorrectionV2& event,
    std::uint64_t oms_command_id,
    const RiskCorrectionEvidenceV1& evidence) {
  const auto* ingress=evidence.correction_ingress;
  const auto* corrections=evidence.corrections;
  const auto* recovery=evidence.recovery;
  const auto* oms=evidence.oms;
  if (!ingress || !corrections || !recovery || !oms || !token ||
      !oms_command_id || !ingress->healthy() || !corrections->healthy() ||
      !recovery->healthy() || !recovery->checkpointed() ||
      !oms->healthy() || !ingress->path_identity_matches() ||
      !corrections->path_identity_matches() ||
      !recovery->path_identity_matches() ||
      !oms->path_identity_matches() ||
      !execution::ExecutionCorrectionLedgerV2::valid_event(event))
    return std::nullopt;
  const auto& binding=recovery->binding();
  const execution::SourceEventKeyV2 original_source{
      original_stream.tenant_id,original_stream.producer_id,
      original_stream.partition_key,original_stream.epoch,
      original.envelope.event_id};
  const execution::ExecutionTargetKeyV2 target{
      original.envelope.tenant_id,original.venue_id,
      original.venue_session_id,original.execution_id};
  if (binding.target.tie()!=target.tie() ||
      binding.original_source.tie()!=original_source.tie() ||
      binding.correction_source.tie()!=event.source_key.tie() ||
      binding.correction_id!=event.correction_id ||
      binding.oms_command_id!=oms_command_id ||
      event.target.tie()!=target.tie() ||
      event.target_source_key.tie()!=original_source.tie())
    return std::nullopt;
  const auto ingress_stream=ingress->stream();
  if (ingress_stream.tenant_id!=event.source_key.tenant_id ||
      ingress_stream.producer_id!=event.source_key.producer_id ||
      ingress_stream.partition_key!=event.source_key.partition_key ||
      ingress_stream.epoch!=event.source_key.epoch ||
      ingress->last_durable_sequence()<event.producer_sequence)
    return std::nullopt;
  const auto& raw=ingress->raw_corrections();
  const auto& recorded=corrections->records();
  if (std::count_if(raw.begin(),raw.end(),[&](const auto& candidate) {
        return candidate.tie()==event.tie();
      })!=1 ||
      std::count_if(recorded.begin(),recorded.end(),[&](const auto& candidate) {
        return candidate.tie()==event.tie();
      })!=1)
    return std::nullopt;
  const auto gtc=corrections->journal_position();
  const auto gtr=recovery->journal_position();
  const auto omj=oms->journal_position();
  const auto wal=ingress->file_identity();
  const auto wal_cut=named_cut(ingress->path());
  const auto raw_cut=ingress->validated_raw_correction_cut(event);
  if (!gtc || !gtr || !omj || !wal ||
      !wal_cut || !raw_cut || (*wal_cut)[0]!=wal->device ||
      (*wal_cut)[1]!=wal->inode || (*wal_cut)[2]<raw_cut->first ||
      binding.correction_file.device!=(*gtc)[0] ||
      binding.correction_file.inode!=(*gtc)[1])
    return std::nullopt;
  const bool oms_recorded=event.kind==execution::CorrectionKindV2::Replace
      ? oms->external_replacement_recorded(oms_command_id,target.tenant_id,
          target.venue_id,target.venue_session_id,target.execution_id,
          event.correction_id,original.quantity_lots,original.price_ticks,
          *event.replacement)
      : oms->external_reverse_command_recorded(oms_command_id,
          target.tenant_id,target.venue_id,target.venue_session_id,
          target.execution_id,event.correction_id,original.quantity_lots) &&
        oms->external_reverse_recorded(target.tenant_id,
          target.execution_id,event.correction_id,original.quantity_lots,
          original.order_id,original.order_revision,original.account_id,
          original.venue_id,original.instrument_id,original.side,
          original.venue_session_id);
  if (!oms_recorded) return std::nullopt;
  CorrectionFields fields{};
  fields[0]=token; fields[1]=oms_command_id;
  fields[2]=event.correction_id;
  fields[3]=event.predecessor_revision; fields[4]=event.revision;
  fields[5]=static_cast<std::uint64_t>(event.kind);
  fields[6]=original.quantity_lots;
  fields[7]=event.kind==execution::CorrectionKindV2::Reverse ? 0 :
      event.replacement->quantity_lots;
  fields[8]=target.tenant_id; fields[9]=target.venue_id;
  fields[10]=target.venue_session_id; fields[11]=target.execution_id;
  fields[12]=event.source_key.tenant_id;
  fields[13]=event.source_key.producer_id;
  fields[14]=event.source_key.partition_key;
  fields[15]=event.source_key.epoch;
  fields[16]=event.source_key.event_id;
  fields[17]=original_source.tenant_id;
  fields[18]=original_source.producer_id;
  fields[19]=original_source.partition_key;
  fields[20]=original_source.epoch;
  fields[21]=original_source.event_id;
  fields[22]=event.producer_sequence;
  if (event.replacement) {
    fields[23]=event.replacement->account_id;
    fields[24]=event.replacement->instrument_id;
    fields[25]=static_cast<std::uint64_t>(event.replacement->side);
    fields[26]=event.replacement->order_id;
    fields[27]=event.replacement->order_revision;
    fields[28]=event.replacement->quantity_lots;
    fields[29]=std::bit_cast<std::uint64_t>(event.replacement->price_ticks);
  }
  for (int i=0;i<3;++i) {
    fields[30+i]=(*gtc)[i]; fields[33+i]=(*gtr)[i];
    fields[36+i]=(*omj)[i];
  }
  fields[39]=wal->device; fields[40]=wal->inode;
  fields[41]=ingress->last_durable_sequence();
  fields[42]=original_stream.epoch;
  fields[43]=std::bit_cast<std::uint64_t>(original.price_ticks);
  const auto wal_crc=prefix_crc(ingress->path(),raw_cut->first,
      (*wal_cut)[0],(*wal_cut)[1]);
  const auto gtc_crc=prefix_crc(corrections->path(),(*gtc)[2],
      (*gtc)[0],(*gtc)[1]);
  const auto gtr_crc=prefix_crc(recovery->path(),(*gtr)[2],
      (*gtr)[0],(*gtr)[1]);
  const auto oms_crc=prefix_crc(oms->path(),(*omj)[2],
      (*omj)[0],(*omj)[1]);
  if (!wal_crc || *wal_crc!=raw_cut->second ||
      !gtc_crc || !gtr_crc || !oms_crc)
    return std::nullopt;
  fields[44]=*wal_crc; fields[45]=*gtc_crc;
  fields[46]=*gtr_crc; fields[47]=*oms_crc;
  fields[48]=raw_cut->first;
  return fields;
}
bool same_correction_record(const CorrectionFields& recorded,
                            const CorrectionFields& current) {
  for (std::size_t i=0;i<recorded.size();++i) {
    if (i==32 || i==35 || i==38 || i==41) {
      if (current[i]<recorded[i]) return false;
    } else if (i>=44 && i<=48) {
      continue;
    } else if (recorded[i]!=current[i]) return false;
  }
  return true;
}
std::array<std::filesystem::path,4> evidence_paths(
    const RiskCorrectionEvidenceV1& evidence) {
  return {evidence.correction_ingress->path(),
          evidence.corrections->path(),evidence.recovery->path(),
          evidence.oms->path()};
}
bool bound_prefixes_match(const CorrectionFields& fields,
    const std::array<std::filesystem::path,4>& paths) {
  const std::array<std::array<std::uint64_t,4>,4> cuts{{
      {fields[39],fields[40],fields[48],fields[44]},
      {fields[30],fields[31],fields[32],fields[45]},
      {fields[33],fields[34],fields[35],fields[46]},
      {fields[36],fields[37],fields[38],fields[47]}}};
  for (std::size_t i=0;i<paths.size();++i) {
    const auto cut=named_cut(paths[i]);
    if (!cut || (*cut)[0]!=cuts[i][0] || (*cut)[1]!=cuts[i][1] ||
        (*cut)[2]<cuts[i][2] ||
        prefix_crc(paths[i],cuts[i][2],cuts[i][0],cuts[i][1])!=cuts[i][3])
      return false;
  }
  return true;
}
using InternalFactKey=std::pair<std::size_t,std::uint64_t>;
using InternalFacts=std::map<InternalFactKey,execution::TradeReportV1>;
bool migration_sources_match(
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<std::uint64_t>& sequences) {
  for (std::size_t i=0;i<sources.size();++i)
    if (sources[i]->last_durable_sequence()!=sequences[i] ||
        !sources[i]->observed_wal_matches_disk()) return false;
  return true;
}
std::optional<std::pair<std::uint64_t,std::uint64_t>> directory_identity(
    const std::filesystem::path& path);
bool same_legacy_identity(const execution_flow::LegacyPairQuarantineEntryV1& a,
                         const execution_flow::LegacyPairQuarantineEntryV1& b) {
  return a.original_path==b.original_path && a.device==b.device &&
      a.inode==b.inode && a.byte_size==b.byte_size && a.crc32==b.crc32;
}
struct LegacyDisposition {
  bool evidence_available{};
  std::vector<execution_flow::LegacyPairQuarantineEntryV1> blockers;
  std::optional<execution_flow::LegacyPairQuarantineFileCutV1> inventory_cut;
  std::optional<std::vector<std::uint64_t>> pair_cut,route_cut,migration_cut;
  std::map<std::filesystem::path,execution_flow::LegacyPairMigrationRecordV1> migrated;

  bool ready() const noexcept { return evidence_available && blockers.empty(); }
  bool same_ready_cut(const LegacyDisposition& before) const noexcept {
    return ready() && inventory_cut==before.inventory_cut &&
        pair_cut==before.pair_cut && route_cut==before.route_cut &&
        migration_cut==before.migration_cut;
  }
};
struct StableFileIdentity {
  execution_flow::LegacyPairQuarantineEntryV1 entry;
  std::int64_t mtime_sec{},mtime_nsec{},ctime_sec{},ctime_nsec{};
  bool operator==(const StableFileIdentity& other) const {
    return same_legacy_identity(entry,other.entry) &&
        mtime_sec==other.mtime_sec && mtime_nsec==other.mtime_nsec &&
        ctime_sec==other.ctime_sec && ctime_nsec==other.ctime_nsec;
  }
};
std::optional<StableFileIdentity> stable_identity_of_legacy(
    const std::filesystem::path& path) {
  // GTB, GIR1 and LPM1 are bounded records. Reject corrupt large files before
  // allocating a buffer or opening them as evidence.
  constexpr std::size_t max_bytes=16*1024;
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  if (fd<0) return std::nullopt;
  struct stat before{},after{},named{};
  if (::fstat(fd,&before)!=0 || !S_ISREG(before.st_mode) ||
      before.st_size<0 || static_cast<std::uint64_t>(before.st_size)>max_bytes ||
      ::lstat(path.c_str(),&named)!=0 ||
      !S_ISREG(named.st_mode) || before.st_dev!=named.st_dev ||
      before.st_ino!=named.st_ino) { ::close(fd); return std::nullopt; }
  Bytes bytes(static_cast<std::size_t>(before.st_size));
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { ::close(fd); return std::nullopt; }
    at+=static_cast<std::size_t>(n);
  }
  const bool stable=::fstat(fd,&after)==0 && ::lstat(path.c_str(),&named)==0 &&
      after.st_dev==before.st_dev && after.st_ino==before.st_ino &&
      after.st_size==before.st_size && named.st_dev==before.st_dev &&
      named.st_ino==before.st_ino && named.st_size==before.st_size &&
#ifdef __APPLE__
      after.st_mtimespec.tv_sec==before.st_mtimespec.tv_sec &&
      after.st_mtimespec.tv_nsec==before.st_mtimespec.tv_nsec &&
      after.st_ctimespec.tv_sec==before.st_ctimespec.tv_sec &&
      after.st_ctimespec.tv_nsec==before.st_ctimespec.tv_nsec &&
      named.st_mtimespec.tv_sec==before.st_mtimespec.tv_sec &&
      named.st_mtimespec.tv_nsec==before.st_mtimespec.tv_nsec &&
      named.st_ctimespec.tv_sec==before.st_ctimespec.tv_sec &&
      named.st_ctimespec.tv_nsec==before.st_ctimespec.tv_nsec;
#else
      after.st_mtim.tv_sec==before.st_mtim.tv_sec &&
      after.st_mtim.tv_nsec==before.st_mtim.tv_nsec &&
      after.st_ctim.tv_sec==before.st_ctim.tv_sec &&
      after.st_ctim.tv_nsec==before.st_ctim.tv_nsec &&
      named.st_mtim.tv_sec==before.st_mtim.tv_sec &&
      named.st_mtim.tv_nsec==before.st_mtim.tv_nsec &&
      named.st_ctim.tv_sec==before.st_ctim.tv_sec &&
      named.st_ctim.tv_nsec==before.st_ctim.tv_nsec;
#endif
  ::close(fd);
  if (!stable) return std::nullopt;
  execution_flow::LegacyPairQuarantineEntryV1 entry{path,
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),
      static_cast<std::uint64_t>(before.st_size),crc(bytes.data(),bytes.size())};
#ifdef __APPLE__
  return StableFileIdentity{entry,before.st_mtimespec.tv_sec,
      before.st_mtimespec.tv_nsec,before.st_ctimespec.tv_sec,
      before.st_ctimespec.tv_nsec};
#else
  return StableFileIdentity{entry,before.st_mtim.tv_sec,
      before.st_mtim.tv_nsec,before.st_ctim.tv_sec,before.st_ctim.tv_nsec};
#endif
}
bool migration_staging_name(std::string_view name) {
  constexpr std::string_view prefix=".lpm-pending-";
  if (!name.starts_with(prefix)) return false;
  name.remove_prefix(prefix.size());
  const auto separator=name.find('-');
  const auto decimal=[](std::string_view part) {
    return !part.empty() && std::all_of(part.begin(),part.end(),
        [](char character) { return character>='0' && character<='9'; });
  };
  return separator!=std::string_view::npos &&
      decimal(name.substr(0,separator)) && decimal(name.substr(separator+1));
}

std::optional<std::vector<std::uint64_t>> internal_directory_cut(
    const std::filesystem::path& path,bool migration=false);

LegacyDisposition inspect_legacy_disposition(
    const std::filesystem::path& pair_directory,
    const std::filesystem::path& route_directory,
    const std::filesystem::path& inventory_path,
    const std::filesystem::path& migration_directory,
    const RiskMigrationScanHooksV1* scan_hooks=nullptr) {
  LegacyDisposition result;
  if (pair_directory.empty()) { result.evidence_available=true; return result; }
  const auto directory_cut=directory_identity(pair_directory);
  if (!directory_cut) return result;
  if (!migration_directory.empty()) {
    result.pair_cut=internal_directory_cut(pair_directory);
    result.route_cut=internal_directory_cut(route_directory);
    result.migration_cut=internal_directory_cut(migration_directory,true);
    if (!result.pair_cut || !result.route_cut || !result.migration_cut) return result;
  }
  std::map<std::filesystem::path,std::pair<std::uint64_t,std::uint64_t>> keys;
  std::error_code error;
  std::filesystem::directory_iterator iterator(pair_directory,error);
  if (error) return result;
  std::vector<execution_flow::LegacyPairQuarantineEntryV1> legacy;
  for (;iterator!=std::filesystem::directory_iterator{};iterator.increment(error)) {
    if (error) return result;
    const auto name=iterator->path().filename().string();
    if (!name.starts_with("pair-") || !name.ends_with(".gtb")) return result;
    const auto before=stable_identity_of_legacy(iterator->path());
    if (!before) return result;
    execution_flow::DurablePairRecovery pair(iterator->path(),std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    if (!pair.healthy()) return result;
    if (pair.route_binding()) continue;
    const auto after=stable_identity_of_legacy(iterator->path());
    if (!after || *before!=*after) return result;
    const auto& binding=pair.binding();
    if (!migration_directory.empty()) {
      if (iterator->path()!=execution_flow::pair_binding_path(pair_directory,binding))
        return result;
      keys.emplace(iterator->path(),
          std::pair{binding.admitted.proposal.tenant_id,binding.command_id});
    }
    legacy.push_back(after->entry);
  }
  if (error || directory_identity(pair_directory)!=directory_cut) return result;
  if (inventory_path.empty()) {
    result.evidence_available=legacy.empty();
    return result;
  }
  execution_flow::LegacyPairQuarantineReaderV1 inventory(inventory_path);
  if (!inventory.healthy()) return result;
  result.inventory_cut=inventory.file_cut();
  std::set<std::filesystem::path> matched_records;
  for (const auto& item:legacy) {
    const auto found=std::find_if(inventory.entries().begin(),
        inventory.entries().end(),[&](const auto& entry) {
          return same_legacy_identity(entry,item);
        });
    if (found==inventory.entries().end()) return result;
    if (!migration_directory.empty()) {
      const auto [tenant,command]=keys.at(item.original_path);
      auto recovery=execution_flow::recover_legacy_pair_migration(
          migration_directory,tenant,command);
      if (recovery.status!=execution_flow::LegacyPairMigrationStatusV1::Missing) {
        if (!recovery.record || !same_legacy_identity(recovery.record->source,*found) ||
            recovery.record->source.pair_version!=found->pair_version ||
            recovery.record->inventory_path!=inventory.path() ||
            recovery.record->inventory_device!=inventory.file_cut()->device ||
            recovery.record->inventory_inode!=inventory.file_cut()->inode)
          return result;
        auto filename=item.original_path.filename();
        filename.replace_extension(".lpm");
        matched_records.insert(std::move(filename));
        result.migrated.emplace(item.original_path,std::move(*recovery.record));
        continue;
      }
    }
    result.blockers.push_back(*found);
  }
  for (const auto& item:inventory.entries())
    if (item.original_path.parent_path()==pair_directory &&
        std::find_if(legacy.begin(),legacy.end(),[&](const auto& entry) {
          return same_legacy_identity(entry,item);
        })==legacy.end()) return result;
  if (result.migration_cut) {
    std::filesystem::directory_iterator records(migration_directory,error);
    std::vector<std::filesystem::path> staging_entries;
    for (;!error && records!=std::filesystem::directory_iterator{};
         records.increment(error)) {
      const auto name=records->path().filename();
      if (migration_staging_name(name.native()))
        staging_entries.push_back(records->path());
      else if (!matched_records.erase(name)) return LegacyDisposition{};
    }
    if (error) return LegacyDisposition{};
    if (scan_hooks && scan_hooks->after_staging_entry_list)
      scan_hooks->after_staging_entry_list(migration_directory);
    for (const auto& staging_entry:staging_entries) {
      struct stat staged_info{};
      if (::lstat(staging_entry.c_str(),&staged_info)!=0 ||
          !S_ISREG(staged_info.st_mode)) return LegacyDisposition{};
    }
    if (error || !matched_records.empty() ||
        internal_directory_cut(pair_directory)!=result.pair_cut ||
        internal_directory_cut(route_directory)!=result.route_cut ||
        internal_directory_cut(migration_directory,true)!=result.migration_cut)
      return LegacyDisposition{};
  }
  if (!inventory.still_valid() || directory_identity(pair_directory)!=directory_cut)
    return LegacyDisposition{};
  result.evidence_available=true;
  return result;
}
std::optional<std::pair<std::uint64_t,std::uint64_t>> directory_identity(
    const std::filesystem::path& path) {
  struct stat info{};
  if (::lstat(path.c_str(),&info)!=0 || !S_ISDIR(info.st_mode))
    return std::nullopt;
  return std::pair{static_cast<std::uint64_t>(info.st_dev),
                   static_cast<std::uint64_t>(info.st_ino)};
}
std::optional<std::vector<std::uint64_t>> internal_directory_cut(
    const std::filesystem::path& path,bool migration) {
  struct stat before{},after{};
  if (::lstat(path.c_str(),&before)!=0 || !S_ISDIR(before.st_mode))
    return std::nullopt;
  std::vector<std::uint64_t> result{
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino)};
#ifdef __APPLE__
  result.insert(result.end(),{
      static_cast<std::uint64_t>(before.st_mtimespec.tv_sec),
      static_cast<std::uint64_t>(before.st_mtimespec.tv_nsec),
      static_cast<std::uint64_t>(before.st_ctimespec.tv_sec),
      static_cast<std::uint64_t>(before.st_ctimespec.tv_nsec)});
#else
  result.insert(result.end(),{
      static_cast<std::uint64_t>(before.st_mtim.tv_sec),
      static_cast<std::uint64_t>(before.st_mtim.tv_nsec),
      static_cast<std::uint64_t>(before.st_ctim.tv_sec),
      static_cast<std::uint64_t>(before.st_ctim.tv_nsec)});
#endif
  std::error_code error;
  std::vector<std::filesystem::path> paths;
  for (std::filesystem::directory_iterator it(path,error),end;
       !error && it!=end;it.increment(error)) {
    if (!migration || !migration_staging_name(it->path().filename().native()))
      paths.push_back(it->path());
  }
  if (error) return std::nullopt;
  std::sort(paths.begin(),paths.end());
  result.push_back(paths.size());
  for (const auto& item:paths) {
    const auto identity=stable_identity_of_legacy(item);
    if (!identity) return std::nullopt;
    const auto name=item.filename().string();
    result.push_back(name.size());
    result.push_back(crc(reinterpret_cast<const std::uint8_t*>(name.data()),
                         name.size()));
    result.insert(result.end(),{identity->entry.device,identity->entry.inode,
        identity->entry.byte_size,identity->entry.crc32,
        static_cast<std::uint64_t>(identity->mtime_sec),
        static_cast<std::uint64_t>(identity->mtime_nsec),
        static_cast<std::uint64_t>(identity->ctime_sec),
        static_cast<std::uint64_t>(identity->ctime_nsec)});
  }
  if (::lstat(path.c_str(),&after)!=0 || !S_ISDIR(after.st_mode) ||
      before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_mtime!=after.st_mtime || before.st_ctime!=after.st_ctime)
    return std::nullopt;
#ifdef __APPLE__
  if (before.st_mtimespec.tv_nsec!=after.st_mtimespec.tv_nsec ||
      before.st_ctimespec.tv_nsec!=after.st_ctimespec.tv_nsec)
    return std::nullopt;
#else
  if (before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
      before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec)
    return std::nullopt;
#endif
  return result;
}

std::optional<InternalFacts> verified_internal_pair_facts(
    const std::filesystem::path& pair_directory,
    const std::filesystem::path& route_directory,
    const std::filesystem::path& inventory_path,const LegacyDisposition& legacy,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::vector<const execution::ExecutionIngressJournal*>& sources) {
  const auto pair_directory_file=directory_identity(pair_directory);
  const auto route_directory_file=directory_identity(route_directory);
  if (!pair_directory_file || !route_directory_file) return std::nullopt;
  std::optional<execution_flow::LegacyPairQuarantineReaderV1> inventory;
  if (!legacy.migrated.empty()) {
    inventory.emplace(inventory_path);
    if (!inventory->healthy() || inventory->file_cut()!=legacy.inventory_cut)
      return std::nullopt;
  }
  InternalFacts facts;
  std::size_t migrations{};
  std::error_code error;
  std::filesystem::directory_iterator iterator(pair_directory,error);
  if (error) return std::nullopt;
  const std::filesystem::directory_iterator end;
  for (;iterator!=end;iterator.increment(error)) {
    if (error) return std::nullopt;
    const auto path=iterator->path();
    const auto name=path.filename().string();
    if (!name.starts_with("pair-") || !name.ends_with(".gtb"))
      return std::nullopt;
    execution_flow::DurablePairRecovery pair(path,std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    if (!pair.healthy() || !pair.checkpointed() ||
        path!=execution_flow::pair_binding_path(pair_directory,pair.binding()))
      return std::nullopt;
    const auto migration=legacy.migrated.find(path);
    const auto has_migration=migration!=legacy.migrated.end();
    if (bool(pair.route_binding())==has_migration) return std::nullopt;
    const auto& binding=has_migration ? migration->second.archived_route :
        *pair.route_binding();
    const auto source_index=[&](const runtime::EventIdentityV1& event,
                                std::uint64_t epoch)
        -> std::optional<std::size_t> {
      std::optional<std::size_t> result;
      for (std::size_t i=0;i<sources.size();++i) {
        if (!sources[i]) return std::nullopt;
        const auto stream=sources[i]->stream();
        if (stream.tenant_id==event.tenant_id &&
            stream.producer_id==event.producer_id &&
            stream.partition_key==event.partition_key &&
            stream.epoch==epoch) {
          if (result) return std::nullopt;
          result=i;
        }
      }
      return result;
    };
    const auto buy=source_index(binding.scoped.pair.buy_event,
        binding.scoped.buy_epoch);
    const auto sell=source_index(binding.scoped.pair.sell_event,
        binding.scoped.sell_epoch);
    if (!buy || !sell) return std::nullopt;
    execution_flow::DurableInternalPairRouteV1 route(
        execution_flow::internal_pair_route_path(route_directory,
            binding.scoped.pair.admitted.proposal.tenant_id,
            binding.route_decision_id),
        execution_flow::InternalPairRouteOpenModeV1::RecoverExisting);
    if (!route.healthy()) return std::nullopt;
    if (has_migration) {
      if (!execution_flow::verifies_legacy_pair_migration(migration->second,pair,
          *inventory,oms,*sources[*buy],*sources[*sell],registry,route))
        return std::nullopt;
      ++migrations;
    } else if (!pair.verifies_checkpoint(oms,*sources[*buy],*sources[*sell],registry,route))
      return std::nullopt;
    const auto buy_report=sources[*buy]->ledger().find(
        binding.scoped.pair.buy_event);
    const auto sell_report=sources[*sell]->ledger().find(
        binding.scoped.pair.sell_event);
    if (!buy_report || !sell_report ||
        !facts.emplace(InternalFactKey{*buy,buy_report->envelope.event_id},
            *buy_report).second ||
        !facts.emplace(InternalFactKey{*sell,sell_report->envelope.event_id},
            *sell_report).second) return std::nullopt;
  }
  if (error || migrations!=legacy.migrated.size() ||
      (inventory && !inventory->still_valid()) ||
      directory_identity(pair_directory)!=pair_directory_file ||
      directory_identity(route_directory)!=route_directory_file)
    return std::nullopt;
  return facts;
}
} // namespace

DurableQuantityRiskLedgerV1::DurableQuantityRiskLedgerV1(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    RiskJournalOpenModeV1 mode,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission,
    std::filesystem::path internal_pair_directory,
    std::filesystem::path internal_route_directory,
    std::filesystem::path legacy_quarantine_inventory_path,
    std::filesystem::path legacy_migration_directory,
    RiskMigrationScanHooksV1 migration_scan_hooks)
    : path_(std::move(path)),manifest_(manifest),registry_(registry),
      correction_evidence_(std::move(correction_evidence)),
      reconciliation_verifier_(std::move(reconciliation_verifier)),
      recovery_admission_(std::move(recovery_admission)),
      internal_pair_directory_(std::move(internal_pair_directory)),
      internal_route_directory_(std::move(internal_route_directory)),
      legacy_quarantine_inventory_path_(
          std::move(legacy_quarantine_inventory_path)),
      legacy_migration_directory_(std::move(legacy_migration_directory)),
      migration_scan_hooks_(std::move(migration_scan_hooks)) {
  if (runtime::HotPathIoScopeV1::active()) {
    status_=RiskJournalStatusV1::SourceUnavailable;
    return;
  }
  if (!path_.is_absolute() || path_.lexically_normal()!=path_ ||
      internal_pair_directory_.empty()!=internal_route_directory_.empty() ||
      (!internal_pair_directory_.empty() &&
       (!internal_pair_directory_.is_absolute() ||
        internal_pair_directory_.lexically_normal()!=internal_pair_directory_ ||
        !internal_route_directory_.is_absolute() ||
        internal_route_directory_.lexically_normal()!=internal_route_directory_)) ||
      (!legacy_quarantine_inventory_path_.empty() &&
       (!legacy_quarantine_inventory_path_.is_absolute() ||
        legacy_quarantine_inventory_path_.lexically_normal()!=
            legacy_quarantine_inventory_path_)) ||
      (!legacy_migration_directory_.empty() &&
       (internal_pair_directory_.empty() || legacy_quarantine_inventory_path_.empty() ||
        !legacy_migration_directory_.is_absolute() ||
        legacy_migration_directory_.lexically_normal()!=legacy_migration_directory_)) ||
      !manifest_.matches(registry_)) {
    status_=RiskJournalStatusV1::SourceUnavailable; return;
  }
  bool created=false;
  if (mode==RiskJournalOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
        O_CLOEXEC,S_IRUSR|S_IWUSR);
    created=descriptor_>=0;
    if (descriptor_<0 && errno!=EEXIST) return;
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? RiskJournalStatusV1::Missing
                          : RiskJournalStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? RiskJournalStatusV1::WriterBusy
                           : RiskJournalStatusV1::IoError); return;
  }
  if (!same_file(descriptor_,path_) || (created && !sync_parent(path_))) {
    fail(RiskJournalStatusV1::IoError); return;
  }
  recover(created);
}
DurableQuantityRiskLedgerV1::DurableQuantityRiskLedgerV1(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    RiskJournalOpenModeV1 mode,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence)
    :path_(std::move(path)),manifest_(manifest),registry_(registry),
     correction_evidence_(std::move(correction_evidence)) {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_.is_absolute() || path_.lexically_normal()!=path_ ||
      !manifest_.matches(registry_)) {
    status_=RiskJournalStatusV1::SourceUnavailable;
    return;
  }
  bool created=false;
  if (mode==RiskJournalOpenModeV1::CreateIfMissing) {
    descriptor_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
        O_CLOEXEC,S_IRUSR|S_IWUSR);
    created=descriptor_>=0;
    if (descriptor_<0 && errno!=EEXIST) return;
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? RiskJournalStatusV1::Missing :
                            RiskJournalStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? RiskJournalStatusV1::WriterBusy :
                              RiskJournalStatusV1::IoError);
    return;
  }
  if (!same_file(descriptor_,path_) || (created && !sync_parent(path_))) {
    fail(RiskJournalStatusV1::IoError);
    return;
  }
  recover(created,&sources);
}
DurableQuantityRiskLedgerV1::~DurableQuantityRiskLedgerV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
DurableQuantityRiskLedgerV1::DurableQuantityRiskLedgerV1(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    int read_only_descriptor,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission)
    : path_(std::move(path)),manifest_(manifest),registry_(registry),
      descriptor_(read_only_descriptor),
      correction_evidence_(std::move(correction_evidence)),
      reconciliation_verifier_(std::move(reconciliation_verifier)),
      recovery_admission_(std::move(recovery_admission)) {
  if (!same_file(descriptor_,path_)) {
    fail(RiskJournalStatusV1::SourceUnavailable);return;
  }
  recover(false,&sources);
}
DurableQuantityRiskLedgerV1::DurableQuantityRiskLedgerV1(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    BaselineState state,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission)
    : path_(std::move(path)),manifest_(manifest),registry_(registry),
      correction_evidence_(std::move(correction_evidence)),
      reconciliation_verifier_(std::move(reconciliation_verifier)),
      recovery_admission_(std::move(recovery_admission)),
      baseline_(std::move(state)) {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_.is_absolute() || path_.lexically_normal()!=path_ ||
      !manifest_.matches(registry_)) {
    status_=RiskJournalStatusV1::SourceUnavailable;return;
  }
  descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    status_=errno==ENOENT ? RiskJournalStatusV1::Missing
                          : RiskJournalStatusV1::IoError;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0 ||
      !same_file(descriptor_,path_)) {
    fail(RiskJournalStatusV1::SourceUnavailable);return;
  }
  recover(false,&baseline_->sources,&baseline_->archive,
          baseline_->retired_indices);
}
std::unique_ptr<DurableQuantityRiskLedgerV1>
DurableQuantityRiskLedgerV1::recover_from_baseline(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>&
        active_sources,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  if (runtime::HotPathIoScopeV1::active()) return {};
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (reference.archive_version!=archive.format_version() ||
      !execution_flow::HistoricalFactArchiveV1::supports_retired_metadata(
          reference.archive_version) || reference.baseline_version!=1 ||
      reference.archive_path!=archive.path() ||
      reference.archive_cut!=archive.bound_cut() ||
      !oms.healthy() || !oms.path_identity_matches() ||
      !manifest.matches(registry)) return {};
  const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
      reference.baseline_path,reference.baseline_cut,proof,archive,registry,
      manifest,execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!format || format->reference().archive_cut!=reference.archive_cut ||
      format->reference().archive_path!=reference.archive_path ||
      format->reference().baseline_path!=reference.baseline_path ||
      format->reference().baseline_cut!=reference.baseline_cut ||
      format->payload().risk.path!=path ||
      format->payload().oms.path!=oms.path())
    return {};
  const auto& risk_cut=format->payload().risk.cut;
  const auto& oms_cut=format->payload().oms.cut;
  if (risk_cut[2]==0 || oms_cut[2]==0 ||
      prefix_crc(path,risk_cut[2],risk_cut[0],risk_cut[1])!=risk_cut[3] ||
      prefix_crc(oms.path(),oms_cut[2],oms_cut[0],oms_cut[1])!=oms_cut[3])
    return {};
  const auto live=execution_flow::RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,manifest,proof.current_cut(),{},
      execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!live || live->retired_stream().epoch!=proof.retired_stream().epoch ||
      live->archive_source_index()>=registry.sources().size() ||
      active_sources.size()+1!=registry.sources().size()) return {};
  std::vector<const execution::ExecutionIngressJournal*> sources(
      registry.sources().size());
  for (const auto* source:active_sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->gap_state() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
      return {};
    const auto found=std::find_if(registry.sources().begin(),
        registry.sources().end(),[&](const auto& item) {
          const auto stream=source->stream();
          const auto identity=source->file_identity();
          return identity && item.path==source->path() &&
              item.device==identity->device && item.inode==identity->inode &&
              item.stream.tenant_id==stream.tenant_id &&
              item.stream.producer_id==stream.producer_id &&
              item.stream.partition_key==stream.partition_key &&
              item.stream.epoch==stream.epoch;
        });
    if (found==registry.sources().end()) return {};
    const auto index=static_cast<std::size_t>(
        std::distance(registry.sources().begin(),found));
    if (index==live->archive_source_index() || sources[index] ||
        (index<archive.sources().size() &&
         !archive.verify_source_prefix(registry,index,*source))) return {};
    for (const auto& correction:source->raw_corrections())
      if (!archived_correction(archive,index,correction)) return {};
    sources[index]=source;
  }
  for (std::size_t i=0;i<sources.size();++i)
    if (i!=live->archive_source_index() && !sources[i]) return {};
  BaselineState state{reference,*live,std::nullopt,
                      {live->archive_source_index()},archive,
                      format->payload(),&oms,std::move(sources)};
  auto result=std::unique_ptr<DurableQuantityRiskLedgerV1>(
      new DurableQuantityRiskLedgerV1(std::move(path),manifest,registry,
          std::move(state),std::move(correction_evidence),
          std::move(reconciliation_verifier),std::move(recovery_admission)));
  if (!result->healthy() || !result->oms_consistent(oms) ||
      !execution_flow::MaterializedBaselineFormatV1::recover(
          reference.baseline_path,reference.baseline_cut,*live,archive,
          registry,manifest,
          execution_flow::RetiredWalAccessV1::MetadataOnly)) return {};
  return result;
}
std::unique_ptr<DurableQuantityRiskLedgerV1>
DurableQuantityRiskLedgerV1::recover_from_cumulative_baseline(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>&
        active_sources,
    std::vector<RiskCorrectionEvidenceV1> correction_evidence,
    execution::IngressReconciliationVerifierV1 reconciliation_verifier,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  if (runtime::HotPathIoScopeV1::active()) return {};
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!oms.healthy() || !oms.path_identity_matches() ||
      !manifest.matches(registry)) return {};
  const auto verified=execution_flow::CumulativeBaselineFormatV2::recover(
      reference,registry,manifest,active_sources);
  const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
      reference.archive.path,reference.archive.cut);
  const auto frame=execution_flow::MaterializedBaselineFormatV1::inspect_frame(
      reference.baseline.path,reference.baseline.cut);
  if (!verified || !archive || !frame ||
      frame->payload.risk.path!=path ||
      frame->payload.oms.path!=oms.path() ||
      !execution_flow::MaterializedBaselineFormatV1::
          verify_payload_evidence(frame->payload)) return {};
  const auto& risk_cut=frame->payload.risk.cut;
  const auto& oms_cut=frame->payload.oms.cut;
  if (risk_cut[2]==0 || oms_cut[2]==0 ||
      prefix_crc(path,risk_cut[2],risk_cut[0],risk_cut[1])!=risk_cut[3] ||
      prefix_crc(oms.path(),oms_cut[2],oms_cut[0],oms_cut[1])!=oms_cut[3])
    return {};
  std::set<std::size_t> retired_indices;
  for (const auto& role:verified->retired_sources())
    if (!retired_indices.insert(role.source_index).second) return {};
  if (active_sources.size()+retired_indices.size()!=
      registry.sources().size()) return {};
  std::vector<const execution::ExecutionIngressJournal*> sources(
      registry.sources().size());
  std::size_t active_at{};
  for (std::size_t i=0;i<sources.size();++i)
    if (!retired_indices.contains(i)) sources[i]=active_sources[active_at++];
  const execution_flow::HistoricalBaselineReferenceV1 latest{
      reference.archive.path,reference.archive.cut,
      reference.baseline.path,reference.baseline.cut,
      reference.archive_version,reference.baseline_version};
  BaselineState state{latest,std::nullopt,reference,
                      std::move(retired_indices),*archive,frame->payload,
                      &oms,std::move(sources)};
  auto result=std::unique_ptr<DurableQuantityRiskLedgerV1>(
      new DurableQuantityRiskLedgerV1(std::move(path),manifest,registry,
          std::move(state),std::move(correction_evidence),
          std::move(reconciliation_verifier),std::move(recovery_admission)));
  if (!result->healthy() || !result->oms_consistent(oms) ||
      !result->baseline_matches()) return {};
  return result;
}
void DurableQuantityRiskLedgerV1::fail(RiskJournalStatusV1 status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
bool DurableQuantityRiskLedgerV1::path_identity_matches() const noexcept {
  return !runtime::HotPathIoScopeV1::active() && healthy_ &&
      descriptor_>=0 && same_file(descriptor_,path_);
}
bool DurableQuantityRiskLedgerV1::journal_cut_matches() const {
  if (runtime::HotPathIoScopeV1::active()) return false;
  struct stat before{},after{};
  if (!path_identity_matches() || !baseline_matches() ||
      ::fstat(descriptor_,&before)!=0 ||
      before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=journal_size_)
    return false;
  const auto checksum=prefix_crc(path_,journal_size_,
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino));
  return checksum && *checksum==journal_crc_ &&
      ::fstat(descriptor_,&after)==0 && after.st_size>=0 &&
      static_cast<std::uint64_t>(after.st_size)==journal_size_ &&
      same_file(descriptor_,path_);
}
bool DurableQuantityRiskLedgerV1::validates_journal_prefix(
    const CorrectionJournalPrefixV1& prefix) const {
  const auto current=journal_position();
  return current && (*current)[0]==prefix.device && (*current)[1]==prefix.inode &&
      prefix.byte_size<=(*current)[2] &&
      prefix_crc(path_,prefix.byte_size,prefix.device,prefix.inode)==prefix.crc32 &&
      journal_position()==current;
}

std::optional<std::array<std::uint64_t,3>>
DurableQuantityRiskLedgerV1::journal_position() const noexcept {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  struct stat info{};
  if (!journal_cut_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() ||
      ::fstat(descriptor_,&info)!=0 || info.st_size<0 ||
      !path_identity_matches()) return std::nullopt;
  return std::array<std::uint64_t,3>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size)};
}
bool DurableQuantityRiskLedgerV1::ready_to_write() {
  if (runtime::HotPathIoScopeV1::active()) return false;
  if (journal_cut_matches() && manifest_.matches(registry_) &&
      correction_evidence_matches()) return true;
  if (healthy_) fail(RiskJournalStatusV1::SourceUnavailable);
  return false;
}
void DurableQuantityRiskLedgerV1::recover(bool created,
    const std::vector<const execution::ExecutionIngressJournal*>*
        borrowed_sources,
    const execution_flow::HistoricalFactArchiveV1* archive,
    std::set<std::size_t> retired_indices) {
  std::optional<execution_flow::ManifestSourceSubscriptionV1> subscription;
  std::vector<const execution::ExecutionIngressJournal*> source_views;
  if (borrowed_sources) {
    source_views=*borrowed_sources;
  } else {
    subscription=execution_flow::open_manifest_sources(
        manifest_,registry_,reconciliation_verifier_,recovery_admission_);
    if (!subscription) {
      fail(RiskJournalStatusV1::SourceUnavailable); return;
    }
    for (const auto& source:subscription->sources)
      source_views.push_back(source.get());
  }
  if (source_views.size()!=registry_.sources().size() ||
      source_views.size()!=manifest_.required().size() ||
      (archive && retired_indices.empty()) ||
      (!archive && !retired_indices.empty()) ||
      (!retired_indices.empty() &&
       *retired_indices.rbegin()>=source_views.size())) {
    fail(RiskJournalStatusV1::SourceUnavailable); return;
  }
  for (std::size_t i=0;i<source_views.size();++i) {
    const auto* source=source_views[i];
    const auto& registered=registry_.sources()[i];
    if (archive && retired_indices.contains(i) && !source) {
      if (i>=archive->sources().size() ||
          archive->sources()[i].prefix.path!=registered.path ||
          archive->sources()[i].prefix.device!=registered.device ||
          archive->sources()[i].prefix.inode!=registered.inode) {
        fail(RiskJournalStatusV1::SourceUnavailable);return;
      }
      continue;
    }
    if (!source || !source->healthy() ||
        !source->path_identity_matches() || source->path()!=registered.path ||
        source->stream().tenant_id!=registered.stream.tenant_id ||
        source->stream().producer_id!=registered.stream.producer_id ||
        source->stream().partition_key!=registered.stream.partition_key ||
        source->stream().epoch!=registered.stream.epoch) {
      fail(RiskJournalStatusV1::SourceUnavailable); return;
    }
    const auto identity=source->file_identity();
    if (!identity || identity->device!=registered.device ||
        identity->inode!=registered.inode) {
      fail(RiskJournalStatusV1::SourceUnavailable); return;
    }
  }
  const auto* sources=&source_views;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0 ||
      info.st_size>static_cast<off_t>(kCorrectionFrame*1000000)) {
    fail(RiskJournalStatusV1::IoError); return;
  }
  if (info.st_size==0 && !created) {
    fail(RiskJournalStatusV1::Corrupt); return;
  }
  Bytes all(static_cast<std::size_t>(info.st_size));
  if (::lseek(descriptor_,0,SEEK_SET)<0 || !read_all(descriptor_,all) ||
      !same_file(descriptor_,path_)) {
    fail(RiskJournalStatusV1::IoError); return;
  }
  if (baseline_) {
    const auto& cut=baseline_->payload.risk.cut;
    if (baseline_->payload.risk.path!=path_ ||
        cut[2]>all.size() || cut[2]==0 ||
        static_cast<std::uint64_t>(info.st_dev)!=cut[0] ||
        static_cast<std::uint64_t>(info.st_ino)!=cut[1] ||
        crc(all.data(),static_cast<std::size_t>(cut[2]))!=cut[3]) {
      fail(RiskJournalStatusV1::SourceUnavailable);return;
    }
  }
  std::size_t at{};
  bool baseline_compared=!baseline_;
  const auto compare_baseline=[&]() {
    if (!baseline_ || at!=baseline_->payload.risk.cut[2]) return true;
    baseline_compared=true;
    return same_liabilities(ledger_.liabilities_snapshot(),
                            baseline_->payload);
  };
  while (all.size()-at>=12) {
    if (!compare_baseline()) {
      fail(RiskJournalStatusV1::SourceUnavailable);return;
    }
    if (all[at]=='G' && all[at+1]=='R' && all[at+2]=='K' &&
        all[at+3]=='2') {
      if (all.size()-at<kCorrectionFrame) break;
      Bytes bytes(all.begin()+static_cast<std::ptrdiff_t>(at),
                  all.begin()+static_cast<std::ptrdiff_t>(at+kCorrectionFrame));
      CorrectionFields fields{};
      if (!decode_correction(bytes,fields)) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const auto original_key=std::tuple{
          fields[8],fields[9],fields[10],fields[11]};
      const auto fill=fill_bindings_.find(original_key);
      if (fill==fill_bindings_.end() || fill->second[0]!=fields[0] ||
          fill->second[17]!=fields[6] ||
          fill->second[19]!=fields[20] ||
          fill->second[1]!=fields[21]) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const auto found=std::find_if(registry_.sources().begin(),
          registry_.sources().end(),[&](const auto& source) {
            return source.stream.tenant_id==fill->second[2] &&
                source.stream.producer_id==fill->second[4] &&
                source.stream.partition_key==fill->second[3] &&
                source.stream.epoch==fill->second[19] &&
                source.device==fill->second[20] &&
                source.inode==fill->second[21];
          });
      if (found==registry_.sources().end()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto original_index=static_cast<std::size_t>(
          std::distance(registry_.sources().begin(),found));
      const auto* original_source=(*sources)[original_index];
      if (!original_source && (!archive ||
          !retired_indices.contains(original_index) ||
          !archived_report(*archive,original_index,
                           decode_report(fill->second)))) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto evidence=std::find_if(correction_evidence_.begin(),
          correction_evidence_.end(),[&](const auto& item) {
            if (!item.recovery || !item.recovery->healthy() ||
                !item.corrections || !item.oms) return false;
            const auto& binding=item.recovery->binding();
            const auto gtc=item.corrections->journal_position();
            const auto gtr=item.recovery->journal_position();
            const auto omj=item.oms->journal_position();
            return binding.correction_id==fields[2] &&
                binding.target.tie()==execution::ExecutionTargetKeyV2{
                    fields[8],fields[9],fields[10],fields[11]}.tie() &&
                binding.original_source.tie()==
                    execution::SourceEventKeyV2{
                        fields[17],fields[18],fields[19],fields[20],
                        fields[21]}.tie() &&
                binding.correction_source.tie()==
                    execution::SourceEventKeyV2{
                        fields[12],fields[13],fields[14],fields[15],
                        fields[16]}.tie() &&
                gtc && gtr && omj &&
                (*gtc)[0]==fields[30] && (*gtc)[1]==fields[31] &&
                (*gtr)[0]==fields[33] && (*gtr)[1]==fields[34] &&
                (*omj)[0]==fields[36] && (*omj)[1]==fields[37];
          });
      if (evidence==correction_evidence_.end() || !evidence->corrections ||
          !evidence->recovery || !evidence->oms ||
          !evidence->recovery->checkpointed() ||
          !evidence->corrections->healthy() ||
          !evidence->oms->healthy()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto correction_source=std::find_if(sources->begin(),
          sources->end(),[&](const auto& source) {
            if (!source) return false;
            const auto identity=source->file_identity();
            const auto stream=source->stream();
            return identity && stream.tenant_id==fields[12] &&
                stream.producer_id==fields[13] &&
                stream.partition_key==fields[14] &&
                stream.epoch==fields[15] &&
                identity->device==fields[39] &&
                identity->inode==fields[40];
          });
      if (correction_source==sources->end()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto& records=evidence->corrections->records();
      const auto event=std::find_if(records.begin(),records.end(),
          [&](const auto& candidate) {
            return correction_key(candidate)==correction_key(fields);
          });
      if (event==records.end() ||
          ledger_.apply_correction(fields[0],decode_report(fill->second),
              found->stream,*event,fields[1])!=
                  RiskCorrectionStatusV1::Applied) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const RiskCorrectionEvidenceV1 replay_evidence{
          *correction_source,evidence->corrections,
          evidence->recovery,evidence->oms};
      const auto current=correction_fields(fields[0],
          decode_report(fill->second),found->stream,*event,
          fields[1],replay_evidence);
      if (!current || !same_correction_record(fields,*current) ||
          !correction_bindings_.emplace(correction_key(fields),fields).second) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto paths=evidence_paths(replay_evidence);
      if (!bound_prefixes_match(fields,paths) ||
          !correction_paths_.emplace(correction_key(fields),paths).second) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      if (const auto pending=pending_corrections_.find(correction_key(fields));
          pending!=pending_corrections_.end()) {
        if (pending->second[0]!=fields[0] ||
            pending->second[1]!=fields[1] ||
            pending->second[17]!=fields[6] ||
            pending->second[18]!=fields[7]) {
          fail(RiskJournalStatusV1::Corrupt); return;
        }
        pending_corrections_.erase(pending);
      }
      at+=kCorrectionFrame;
      continue;
    }
    if (all.size()-at<kFrame) break;
    Bytes bytes(all.begin()+static_cast<std::ptrdiff_t>(at),
                all.begin()+static_cast<std::ptrdiff_t>(at+kFrame));
    std::uint16_t type{};
    Fields fields{};
    if (!decode(bytes,type,fields)) {
      fail(RiskJournalStatusV1::Corrupt); return;
    }
    bool valid=false;
    if (type==1) {
      valid=fields[22]==1 && ledger_.set_limit(
          {fields[0],fields[1],fields[2]},fields[3]);
    } else if (type==2) {
      if (fields[7]>2 || fields[10] || fields[22]>
          static_cast<std::uint64_t>(AdmissionStatusV1::IdempotencyConflict)) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const contracts::ExecutionIntentV1 intent{
          fields[1],fields[2],fields[3],fields[4],fields[5],fields[6],
          static_cast<contracts::Side>(fields[7]),
          std::bit_cast<std::int64_t>(fields[8]),fields[9],fields[10]};
      const auto result=ledger_.admit(fields[0],intent);
      valid=static_cast<std::uint64_t>(result.status)==fields[22] &&
            (result.admission ? result.admission->token : 0)==fields[23];
    } else if (type==3) {
      valid=fields[22]==1 && ledger_.bind_route(
          fields[0],fields[1],fields[2],fields[3]);
    } else if (type==4 || type==5 || type==8) {
      if (fields[8]!=1 || fields[16]<1 || fields[16]>2) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const auto report=decode_report(fields);
      const auto registered=std::find_if(registry_.sources().begin(),
          registry_.sources().end(),[&](const auto& source) {
            return same_stream(source.stream,report,fields[19]) &&
                source.device==fields[20] && source.inode==fields[21];
          });
      if (registered==registry_.sources().end()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto source_index=static_cast<std::size_t>(
          std::distance(registry_.sources().begin(),registered));
      const auto* source=(*sources)[source_index];
      if (!source) {
        const auto* saved=archive && retired_indices.contains(source_index)
            ? archived_report(*archive,source_index,report) : nullptr;
        if (!saved || !baseline_ || at+kFrame>baseline_->payload.risk.cut[2] ||
            (saved->reconciled_reservation_id &&
             !ledger_.route_matches(fields[0],report.order_id,
                 report.order_revision,saved->reconciled_reservation_id))) {
          fail(RiskJournalStatusV1::SourceUnavailable); return;
        }
      }
      const auto consume=[&](QuantityRiskLedgerV1& target) {
        return source ? target.consume_confirmed_fill(
            fields[0],report,*source,&reconciliation_verifier_) :
            target.consume_verified_fill(fields[0],report,
                                         registered->stream);
      };
      if (type==4 || type==8) {
        valid=(ledger_.cancel_transferred(fields[0])==(type==8)) &&
              consume(ledger_)==
              ConsumeStatusV1::Applied &&
              fields[22]==static_cast<std::uint64_t>(ConsumeStatusV1::Applied);
      } else {
        auto preview=ledger_;
        const auto status=consume(preview);
        const bool reused_command=std::any_of(fill_bindings_.begin(),
            fill_bindings_.end(),[&](const auto& entry) {
              return entry.second[2]==fields[2] &&
                     entry.second[23]==fields[23];
            }) || std::any_of(cancel_bindings_.begin(),
            cancel_bindings_.end(),[&](const auto& entry) {
              return entry.second[2]==fields[2] &&
                     entry.second[23]==fields[23];
            });
        valid=fields[23] &&
              fields[22]==static_cast<std::uint64_t>(ConsumeStatusV1::Applied) &&
              (status==ConsumeStatusV1::Applied ||
               status==ConsumeStatusV1::Replay) && !reused_command &&
              fill_bindings_.emplace(report_key(report),fields).second;
      }
    } else if (type==9) {
      const auto fill=fill_bindings_.find(std::tuple{
          fields[3],fields[4],fields[5],fields[6]});
      valid=fields[0] && fields[1] && fields[2] && fields[7] &&
          fields[8] && fields[9] && fields[10] && fields[11] &&
          fields[12] && fields[13] && fields[16]==1 &&
          fields[15]==0 && fields[17] && fields[20] && fields[21] &&
          fields[22] && fields[23] && fields[14]<=1 &&
          fill!=fill_bindings_.end() && fill->second[0]==fields[0] &&
          fill->second[17]==fields[17] &&
          fill->second[1]==fields[13] &&
          !correction_bindings_.contains(pending_key(fields)) &&
          pending_corrections_.emplace(pending_key(fields),fields).second;
    } else if (type==6 || type==7) {
      const auto fact=decode_cancel(fields);
      if (fields[8]!=1 || !fields[0] || !fields[23] || !fact.valid()) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const auto registered=std::find_if(registry_.sources().begin(),
          registry_.sources().end(),[&](const auto& source) {
            return same_stream(source.stream,fact,fields[20]) &&
                source.device==fields[21] && source.inode==fields[22];
          });
      if (registered==registry_.sources().end()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      const auto source_index=static_cast<std::size_t>(
          std::distance(registry_.sources().begin(),registered));
      const auto* source=(*sources)[source_index];
      if (source ? !confirmed_cancel(*source,fact) :
          (!archive || !retired_indices.contains(source_index) ||
           !archived_cancel(*archive,source_index,fact))) {
        fail(RiskJournalStatusV1::SourceUnavailable);return;
      }
      if (type==6) {
        auto preview=ledger_;
        const bool reused_command=std::any_of(cancel_bindings_.begin(),
            cancel_bindings_.end(),[&](const auto& entry) {
              return entry.second[2]==fields[2] &&
                     entry.second[23]==fields[23];
            }) || std::any_of(fill_bindings_.begin(),
            fill_bindings_.end(),[&](const auto& entry) {
              return entry.second[2]==fields[2] &&
                     entry.second[23]==fields[23];
            });
        valid=preview.transfer_cancel(fields[0],fact)==
                  CancelStatusV1::Applied && !reused_command &&
              cancel_bindings_.emplace(cancel_key(fact),fields).second;
      } else {
        const auto binding=cancel_bindings_.find(cancel_key(fact));
        valid=binding!=cancel_bindings_.end() &&
              binding->second==fields &&
              ledger_.transfer_cancel(fields[0],fact)==
                  CancelStatusV1::Applied;
      }
    }
    if (!valid) { fail(RiskJournalStatusV1::Corrupt); return; }
    at+=kFrame;
  }
  if (!compare_baseline() || !baseline_compared) {
    fail(RiskJournalStatusV1::SourceUnavailable);return;
  }
  if (at<all.size()) {
    // A one-byte prefix could be either GRK1 or GRK2. Never discard an
    // uncertain correction result and then expose pre-correction capacity.
    fail(RiskJournalStatusV1::Corrupt); return;
  }
  if (!manifest_.matches(registry_) ||
      ::lseek(descriptor_,0,SEEK_END)<0 ||
      !same_file(descriptor_,path_) || !correction_evidence_matches()) {
    fail(RiskJournalStatusV1::SourceUnavailable); return;
  }
  healthy_=true; status_=RiskJournalStatusV1::Ready;
  journal_size_=all.size();
  journal_crc_=crc(all.data(),all.size());
  correction_evidence_.clear();
}
bool DurableQuantityRiskLedgerV1::persist(
    std::uint16_t type,const Fields& fields) {
  if (!ready_to_write()) return false;
  const auto bytes=encode(type,fields);
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_) ||
      !manifest_.matches(registry_)) {
    fail(RiskJournalStatusV1::IoError); return false;
  }
  journal_crc_=crc(bytes.data(),bytes.size(),~journal_crc_);
  journal_size_+=bytes.size();
  return true;
}
bool DurableQuantityRiskLedgerV1::persist_correction(
    const CorrectionFields& fields) {
  if (!ready_to_write()) return false;
  const auto bytes=encode_correction(fields);
  if (::lseek(descriptor_,0,SEEK_END)<0 || !write_all(descriptor_,bytes) ||
      ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_) ||
      !manifest_.matches(registry_)) {
    fail(RiskJournalStatusV1::IoError); return false;
  }
  journal_crc_=crc(bytes.data(),bytes.size(),~journal_crc_);
  journal_size_+=bytes.size();
  return true;
}
bool DurableQuantityRiskLedgerV1::correction_evidence_matches() const {
  if (correction_paths_.size()!=correction_bindings_.size()) return false;
  for (const auto& [key,fields]:correction_bindings_) {
    const auto paths=correction_paths_.find(key);
    if (paths==correction_paths_.end() ||
        !bound_prefixes_match(fields,paths->second)) return false;
    const auto source=std::find_if(registry_.sources().begin(),
        registry_.sources().end(),[&](const auto& item) {
          return item.stream.tenant_id==fields[12] &&
              item.stream.producer_id==fields[13] &&
              item.stream.partition_key==fields[14] &&
              item.stream.epoch==fields[15] &&
              item.device==fields[39] && item.inode==fields[40] &&
              item.path==paths->second[0];
        });
    if (source==registry_.sources().end()) return false;
  }
  return true;
}
bool DurableQuantityRiskLedgerV1::matches_source_generation(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !baseline_matches() ||
      !manifest_.matches(registry_) ||
      !manifest.matches(registry) ||
      manifest_.path()!=manifest.path() ||
      manifest_.generation()!=manifest.generation() ||
      manifest_.file_identity()!=manifest.file_identity() ||
      registry_.path()!=registry.path() ||
      registry_.file_identity()!=registry.file_identity() ||
      registry_.sources().size()!=registry.sources().size()) return false;
  for (std::size_t i=0;i<registry.sources().size();++i) {
    const auto& a=registry_.sources()[i];
    const auto& b=registry.sources()[i];
    if (a.stream.tenant_id!=b.stream.tenant_id ||
        a.stream.producer_id!=b.stream.producer_id ||
        a.stream.partition_key!=b.stream.partition_key ||
        a.stream.epoch!=b.stream.epoch || a.path!=b.path ||
        a.device!=b.device || a.inode!=b.inode) return false;
  }
  return true;
}
bool DurableCorrectionPublicationEvidenceV1::matches(
    const execution::ExecutionCorrectionV2& event,
    std::uint64_t risk_token,std::uint64_t oms_command_id,
    execution::IngressFileIdentityV1 source_file,
    execution::IngressClassifiedPrefixCutV1 source_prefix) const noexcept {
  return event_.tie()==event.tie() && risk_token_==risk_token &&
         oms_command_id_==oms_command_id && source_file_.device==source_file.device &&
         source_file_.inode==source_file.inode &&
         source_prefix_.sequence==source_prefix.sequence &&
         source_prefix_.byte_size==source_prefix.byte_size &&
         source_prefix_.crc32==source_prefix.crc32;
}

bool DurableCorrectionPublicationEvidenceV1::operator==(
    const DurableCorrectionPublicationEvidenceV1& other) const noexcept {
  return matches(other.event_,other.risk_token_,other.oms_command_id_,
                 other.source_file_,other.source_prefix_) &&
         correction_==other.correction_ && checkpoint_==other.checkpoint_ &&
         oms_==other.oms_ && risk_==other.risk_;
}

std::optional<VerifiedRiskCorrectionBindingV1>
DurableQuantityRiskLedgerV1::verified_correction_binding(
    const execution::ExecutionCorrectionV2& event,
    const RiskCorrectionEvidenceV1& evidence) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !evidence.correction_ingress || !evidence.corrections ||
      !evidence.recovery || !evidence.oms || !pending_corrections_.empty())
    return std::nullopt;
  const auto key=correction_key(event);
  const auto saved=correction_bindings_.find(key);
  const auto paths=correction_paths_.find(key);
  if (saved==correction_bindings_.end() || paths==correction_paths_.end() ||
      paths->second!=evidence_paths(evidence)) return std::nullopt;
  const auto risk_cut=journal_position();
  const auto oms_cut=evidence.oms->journal_position();
  const auto& ingress=*evidence.correction_ingress;
  const auto source_file=ingress.file_identity();
  const auto current_prefix=ingress.validated_complete_prefix_cut();
  const auto visibility=ingress.validated_correction_visibility_cut(event);
  if (!risk_cut || !oms_cut || !source_file || !current_prefix ||
      !visibility || visibility->sequence>current_prefix->sequence)
    return std::nullopt;

  const auto& original_key=event.target;
  const auto fill=fill_bindings_.find(std::tuple{original_key.tenant_id,
      original_key.venue_id,original_key.venue_session_id,
      original_key.execution_id});
  const auto& record=saved->second;
  if (fill==fill_bindings_.end() || fill->second[0]!=record[0] ||
      !original_fill_source_available(fill->second)) return std::nullopt;
  const auto& original=fill->second;
  const execution::IngressStreamV1 stream{
      original[2],original[4],original[3],original[19]};
  const auto current=correction_fields(record[0],decode_report(original),
      stream,event,record[1],evidence);
  if (!current || !same_correction_record(record,*current))
    return std::nullopt;

  const auto logical=ingress.validated_classification_cut(event);
  if (!logical ||
      !evidence.corrections->validated_durable_cut(event,*logical) ||
      !evidence.recovery->validated_checkpoint_cut() ||
      !ingress.validates_complete_prefix_cut(*current_prefix) ||
      ingress.last_durable_sequence()!=current_prefix->sequence ||
      !original_fill_source_available(original) ||
      !bound_prefixes_match(record,paths->second) ||
      !bound_prefixes_match(*current,paths->second) ||
      evidence.oms->journal_position()!=oms_cut ||
      journal_position()!=risk_cut) return std::nullopt;
  const DurableCorrectionPublicationEvidenceV1 publication(
      event,record[0],record[1],*source_file,*visibility,
      {record[30],record[31],record[32],static_cast<std::uint32_t>(record[45])},
      {record[33],record[34],record[35],static_cast<std::uint32_t>(record[46])},
      {record[36],record[37],record[38],static_cast<std::uint32_t>(record[47])},
      {(*risk_cut)[0],(*risk_cut)[1],(*risk_cut)[2],journal_crc_});
  return VerifiedRiskCorrectionBindingV1{
      record[0],record[1],*source_file,*visibility,publication};
}
std::optional<std::vector<RiskAppliedCorrectionCheckpointV1>>
DurableQuantityRiskLedgerV1::applied_corrections_snapshot() const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up()) return std::nullopt;
  std::vector<RiskAppliedCorrectionCheckpointV1> result;
  result.reserve(correction_bindings_.size());
  for (const auto& [key,f]:correction_bindings_) {
    const auto paths=correction_paths_.find(key);
    if (paths==correction_paths_.end()) return std::nullopt;
    RiskAppliedCorrectionCheckpointV1 item;
    item.target={f[8],f[9],f[10],f[11]};
    item.original_source={f[17],f[18],f[19],f[20],f[21]};
    item.correction_source={f[12],f[13],f[14],f[15],f[16]};
    item.correction_id=f[2];
    item.predecessor_revision=f[3];
    item.applied_revision=f[4];
    item.correction_journal={f[30],f[31],f[32]};
    item.recovery_journal={f[33],f[34],f[35]};
    item.correction_path=paths->second[1];
    item.recovery_path=paths->second[2];
    result.push_back(std::move(item));
  }
  return result;
}
bool DurableQuantityRiskLedgerV1::correction_eligible(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t oms_command_id) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !token || !oms_command_id)
    return false;
  const auto fill=fill_bindings_.find(report_key(original));
  if (fill==fill_bindings_.end() || fill->second[0]!=token) return false;
  const auto original_stream=execution::IngressStreamV1{
      fill->second[2],fill->second[4],fill->second[3],fill->second[19]};
  Fields expected{};
  encode_report(expected,token,original,original_stream.epoch,
                fill->second[20],fill->second[21]);
  expected[23]=fill->second[23];
  if (expected!=fill->second ||
      !original_fill_source_available(fill->second)) return false;
  for (const auto& [key,fields]:pending_corrections_) {
    (void)key;
    if (fields[3]==original.envelope.tenant_id &&
        fields[4]==original.venue_id &&
        fields[5]==original.venue_session_id &&
        fields[6]==original.execution_id &&
        fields[2]!=correction.correction_id) return false;
  }
  auto preview=ledger_;
  const auto status=preview.apply_correction(token,original,
      original_stream,correction,oms_command_id);
  return status==RiskCorrectionStatusV1::Applied ||
         status==RiskCorrectionStatusV1::Replay;
}
bool DurableQuantityRiskLedgerV1::correction_eligible(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionCorrectionV2& correction,
    std::uint64_t oms_command_id,const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& original_ingress,
    std::optional<std::uint64_t> expected_reservation) const {
  if (runtime::HotPathIoScopeV1::active()) return false;
  const auto risk_cut=journal_position();
  const auto oms_cut=oms.validated_journal_cut();
  if (!risk_cut || !oms_cut ||
      !correction_eligible(token,original,correction,oms_command_id))
    return false;
  const auto fill=fill_bindings_.find(report_key(original));
  const auto admission=ledger_.active_.find(token);
  const auto file=original_ingress.file_identity();
  const auto source_cut=original_ingress.validated_wal_cut();
  if (fill==fill_bindings_.end() || admission==ledger_.active_.end() ||
      (expected_reservation &&
       admission->second.reservation_id!=*expected_reservation) ||
      !file || !source_cut || file->device!=fill->second[20] ||
      file->inode!=fill->second[21] ||
      !same_stream(original_ingress.stream(),original,fill->second[19]) ||
      !original_ingress.durable_report_matches(original)) return false;
  const auto source_registered=std::any_of(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        return source.path==original_ingress.path() &&
            source.device==file->device && source.inode==file->inode;
      });
  if (!source_registered ||
      oms.command_matches_external_fill(
          original.envelope.tenant_id,fill->second[23],original.venue_id,
          original.venue_session_id,admission->second.reservation_id,
          original.execution_id,original.quantity_lots)!=true ||
      oms.external_fill_order_match(
          original.envelope.tenant_id,original.venue_id,
          original.venue_session_id,original.execution_id,original.order_id,
          original.order_revision,original.account_id,original.instrument_id,
          original.side)!=true) return false;
  const auto tenant=original.envelope.tenant_id;
  const auto used=oms.command_id_used(tenant,oms_command_id);
  if (!used) return false;
  if (*used) {
    const bool exact=correction.replacement
        ? oms.external_replacement_recorded(oms_command_id,tenant,
              original.venue_id,original.venue_session_id,original.execution_id,
              correction.correction_id,original.quantity_lots,
              original.price_ticks,*correction.replacement)
        : oms.external_reverse_command_recorded(oms_command_id,tenant,
              original.venue_id,original.venue_session_id,original.execution_id,
              correction.correction_id,original.quantity_lots);
    if (!exact) return false;
  }
  return original_ingress.observed_wal_matches_disk(*source_cut) &&
      oms.validated_journal_cut()==oms_cut && journal_position()==risk_cut;
}
bool DurableQuantityRiskLedgerV1::baseline_matches() const {
  if (!baseline_) return true;
  const auto& saved=*baseline_;
  const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
      saved.reference.archive_path,saved.reference.archive_cut);
  if (!archive || archive->bound_cut()!=saved.archive.bound_cut() ||
      !manifest_.matches(registry_)) return false;
  if (saved.cumulative) {
    std::vector<const execution::ExecutionIngressJournal*> active;
    for (const auto* source:saved.sources)
      if (source) active.push_back(source);
    const auto verified=execution_flow::CumulativeBaselineFormatV2::recover(
        *saved.cumulative,registry_,manifest_,active);
    if (!verified || verified->retired_sources().size()!=
                     saved.retired_indices.size()) return false;
    for (const auto& role:verified->retired_sources())
      if (!saved.retired_indices.contains(role.source_index)) return false;
    const auto frame=execution_flow::MaterializedBaselineFormatV1::
        inspect_frame(saved.reference.baseline_path,
                      saved.reference.baseline_cut);
    if (!frame || frame->payload.risk.path!=path_ ||
        frame->payload.risk.cut!=saved.payload.risk.cut ||
        frame->payload.oms.path!=saved.payload.oms.path ||
        frame->payload.oms.cut!=saved.payload.oms.cut) return false;
  } else {
    if (!saved.proof || saved.retired_indices!=
        std::set<std::size_t>{saved.proof->archive_source_index()})
      return false;
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        saved.proof->transition_path(),saved.proof->history_path(),
        saved.proof->current_path(),*archive,registry_,manifest_,
        saved.proof->current_cut(),{},
        execution_flow::RetiredWalAccessV1::MetadataOnly);
    if (!proof || proof->archive_source_index()!=
            saved.proof->archive_source_index() ||
        proof->retired_stream().epoch!=saved.proof->retired_stream().epoch)
      return false;
    const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
        saved.reference.baseline_path,saved.reference.baseline_cut,
        *proof,*archive,registry_,manifest_,
        execution_flow::RetiredWalAccessV1::MetadataOnly);
    if (!format ||
        format->reference().archive_path!=saved.reference.archive_path ||
        format->reference().archive_cut!=saved.reference.archive_cut ||
        format->reference().baseline_path!=saved.reference.baseline_path ||
        format->reference().baseline_cut!=saved.reference.baseline_cut ||
        format->payload().risk.path!=path_ ||
        format->payload().risk.cut!=saved.payload.risk.cut ||
        format->payload().oms.path!=saved.payload.oms.path ||
        format->payload().oms.cut!=saved.payload.oms.cut) return false;
  }
  if (
      prefix_crc(path_,saved.payload.risk.cut[2],
          saved.payload.risk.cut[0],saved.payload.risk.cut[1])!=
          saved.payload.risk.cut[3] ||
      prefix_crc(saved.payload.oms.path,saved.payload.oms.cut[2],
          saved.payload.oms.cut[0],saved.payload.oms.cut[1])!=
          saved.payload.oms.cut[3] ||
      saved.sources.size()!=registry_.sources().size()) return false;
  for (std::size_t i=0;i<saved.sources.size();++i) {
    const auto* source=saved.sources[i];
    if (saved.retired_indices.contains(i)) {
      if (source) return false;
      continue;
    }
    const auto& registered=registry_.sources()[i];
    if (!source || !source->healthy() ||
        !source->path_identity_matches() ||
        source->path()!=registered.path ||
        source->last_durable_sequence()!=
            source->last_classified_sequence() ||
        source->gap_state())
      return false;
    const auto identity=source->file_identity();
    const auto stream=source->stream();
    if (!identity || identity->device!=registered.device ||
        identity->inode!=registered.inode ||
        stream.tenant_id!=registered.stream.tenant_id ||
        stream.producer_id!=registered.stream.producer_id ||
        stream.partition_key!=registered.stream.partition_key ||
        stream.epoch!=registered.stream.epoch ||
        (i<archive->sources().size() &&
         !archive->verify_source_prefix(registry_,i,*source))) return false;
    for (const auto& correction:source->raw_corrections())
      if (!archived_correction(*archive,i,correction)) return false;
  }
  return true;
}
std::optional<execution_flow::MaterializedBoundFileV1>
DurableQuantityRiskLedgerV1::baseline_prior_checkpoint(
    const execution_flow::HistoricalBaselineReferenceV1& reference) const {
  if (runtime::HotPathIoScopeV1::active() || !baseline_ ||
      baseline_->cumulative || !baseline_matches() ||
      reference.archive_path!=baseline_->reference.archive_path ||
      reference.archive_cut!=baseline_->reference.archive_cut ||
      reference.baseline_path!=baseline_->reference.baseline_path ||
      reference.baseline_cut!=baseline_->reference.baseline_cut ||
      reference.archive_version!=baseline_->reference.archive_version ||
      reference.baseline_version!=baseline_->reference.baseline_version)
    return std::nullopt;
  return baseline_->payload.risk_checkpoint;
}
std::optional<execution_flow::MaterializedBoundFileV1>
DurableQuantityRiskLedgerV1::baseline_prior_checkpoint(
    const execution_flow::HistoricalBaselineReferenceV2& reference) const {
  if (runtime::HotPathIoScopeV1::active() || !baseline_ ||
      !baseline_->cumulative || !baseline_matches() ||
      reference.archive.path!=baseline_->cumulative->archive.path ||
      reference.archive.cut!=baseline_->cumulative->archive.cut ||
      reference.baseline.path!=baseline_->cumulative->baseline.path ||
      reference.baseline.cut!=baseline_->cumulative->baseline.cut ||
      reference.cumulative.path!=baseline_->cumulative->cumulative.path ||
      reference.cumulative.cut!=baseline_->cumulative->cumulative.cut ||
      reference.archive_version!=baseline_->cumulative->archive_version ||
      reference.baseline_version!=baseline_->cumulative->baseline_version ||
      reference.cumulative_version!=
          baseline_->cumulative->cumulative_version)
    return std::nullopt;
  return baseline_->payload.risk_checkpoint;
}
bool DurableQuantityRiskLedgerV1::baseline_active_sources_match(
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources)
    const {
  if (runtime::HotPathIoScopeV1::active() ||
      !baseline_prior_checkpoint(reference) ||
      sources.size()+1!=baseline_->sources.size()) return false;
  std::size_t at{};
  for (const auto* source:baseline_->sources) {
    if (!source) continue;
    if (at>=sources.size() || sources[at++]!=source) return false;
  }
  return at==sources.size();
}
bool DurableQuantityRiskLedgerV1::baseline_active_sources_match(
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>& sources)
    const {
  if (runtime::HotPathIoScopeV1::active() ||
      !baseline_prior_checkpoint(reference) ||
      sources.size()+baseline_->retired_indices.size()!=
          baseline_->sources.size()) return false;
  std::size_t at{};
  for (const auto* source:baseline_->sources) {
    if (!source) continue;
    if (at>=sources.size() || sources[at++]!=source) return false;
  }
  return at==sources.size();
}
bool DurableQuantityRiskLedgerV1::baseline_facts_reconciled() const {
  if (!baseline_) return true;
  if (!baseline_matches() || !baseline_->oms ||
      !baseline_->oms->path_identity_matches()) return false;
  const auto& oms=*baseline_->oms;
  const auto oms_cut=oms.journal_position();
  if (!oms_cut) return false;
  using Identity=std::tuple<std::uint64_t,std::uint64_t,
                            std::uint64_t,std::uint64_t>;
  std::set<Identity> seen_reports,seen_cancels;
  const auto admissions=ledger_.bound_admissions();
  const auto check_report=[&](std::size_t index,
                              const execution::TradeReportV1& report) {
    if (index>=registry_.sources().size() ||
        !seen_reports.emplace(report_key(report)).second) return false;
    const auto found=fill_bindings_.find(report_key(report));
    if (found==fill_bindings_.end() ||
        !same_report(report,decode_report(found->second))) return false;
    const auto& source=registry_.sources()[index];
    Fields expected{};
    encode_report(expected,found->second[0],report,source.stream.epoch,
                  source.device,source.inode);
    expected[23]=found->second[23];
    if (expected!=found->second) return false;
    const auto in_risk=ledger_.fill_match(found->second[0],
        report.envelope.tenant_id,report.venue_id,
        report.venue_session_id,report.execution_id,report.quantity_lots);
    const auto admission=std::find_if(admissions.begin(),admissions.end(),
        [&](const auto& item) {
          return item.admission.token==found->second[0];
        });
    if (!in_risk || !*in_risk || admission==admissions.end()) return false;
    const auto in_oms=oms.external_fill_match(
        report.envelope.tenant_id,report.venue_id,
        report.venue_session_id,report.execution_id,
        admission->reservation_id,report.quantity_lots);
    return in_oms && *in_oms;
  };
  const auto check_cancel=[&](std::size_t index,
      const contracts::ExternalCancelConfirmedV1& fact) {
    if (index>=registry_.sources().size() ||
        !seen_cancels.emplace(cancel_key(fact)).second) return false;
    const auto found=cancel_bindings_.find(cancel_key(fact));
    if (found==cancel_bindings_.end()) return false;
    const auto& source=registry_.sources()[index];
    Fields expected{};
    encode_cancel(expected,found->second[0],fact,source.stream.epoch,
                  source.device,source.inode,found->second[23]);
    auto replay=ledger_;
    return expected==found->second &&
        replay.transfer_cancel(found->second[0],fact)==
            CancelStatusV1::Replay &&
        oms.command_matches_external_cancel(found->second[23],fact);
  };
  for (const auto& fact:baseline_->archive.facts()) {
    if (!baseline_->retired_indices.contains(fact.source_index)) continue;
    if (const auto* report=std::get_if<execution::TradeReportV1>(
            &fact.value)) {
      if (!check_report(fact.source_index,*report)) return false;
    } else if (const auto* cancel=
        std::get_if<contracts::ExternalCancelConfirmedV1>(&fact.value)) {
      if (!check_cancel(fact.source_index,*cancel)) return false;
    }
  }
  std::vector<std::uint64_t> cuts(baseline_->sources.size());
  for (std::size_t i=0;i<baseline_->sources.size();++i) {
    const auto* source=baseline_->sources[i];
    if (baseline_->retired_indices.contains(i)) continue;
    if (!source) return false;
    cuts[i]=source->last_durable_sequence();
    for (const auto& report:source->ledger().snapshot())
      if (!check_report(i,report)) return false;
    for (const auto& fact:source->cancel_facts_snapshot())
      if (!check_cancel(i,fact)) return false;
  }
  if (seen_reports.size()!=fill_bindings_.size() ||
      seen_cancels.size()!=cancel_bindings_.size() ||
      oms.journal_position()!=oms_cut || !baseline_matches()) return false;
  for (std::size_t i=0;i<baseline_->sources.size();++i)
    if (!baseline_->retired_indices.contains(i) &&
        baseline_->sources[i]->last_durable_sequence()!=cuts[i])
      return false;
  return true;
}
bool DurableQuantityRiskLedgerV1::original_fill_source_available(
    const Fields& fill) const {
  for (std::size_t index=0;index<registry_.sources().size();++index) {
    const auto& source=registry_.sources()[index];
    if (source.stream.tenant_id!=fill[2] ||
        source.stream.partition_key!=fill[3] ||
        source.stream.producer_id!=fill[4] ||
        source.stream.epoch!=fill[19] ||
        source.device!=fill[20] || source.inode!=fill[21]) continue;
    const auto original=decode_report(fill);
    if (baseline_ && baseline_->retired_indices.contains(index)) {
      const auto* saved=archived_report(baseline_->archive,index,original);
      return saved &&
          (!saved->reconciled_reservation_id ||
           ledger_.route_matches(fill[0],original.order_id,
               original.order_revision,saved->reconciled_reservation_id)) &&
          baseline_matches();
    }
    const auto verify=[&](const execution::TradeReportV1& report,
        const execution::IngressReconciliationWitnessV1& witness) {
      using Verification=execution::IngressReconciliationVerificationV1;
      if (!reconciliation_verifier_) return Verification(false);
      const auto verified=reconciliation_verifier_(report,witness);
      if (same_report(report,original) &&
          !ledger_.route_matches(fill[0],report.order_id,report.order_revision,
                                verified.external_reservation_id()))
        return Verification(false);
      return verified;
    };
    return execution::ExecutionIngressJournal::observed_raw_corrections(
        source.path,source.stream,{source.device,source.inode},
        verify,recovery_admission_,&original).has_value();
  }
  return false;
}
bool DurableQuantityRiskLedgerV1::raw_corrections_caught_up() const {
  if (!baseline_matches()) return false;
  for (std::size_t index=0;index<registry_.sources().size();++index) {
    if (baseline_ && baseline_->retired_indices.contains(index))
      continue;
    const auto& source=registry_.sources()[index];
    const auto observed=execution::ExecutionIngressJournal::
        observed_raw_corrections(source.path,source.stream,
            {source.device,source.inode},reconciliation_verifier_,
            recovery_admission_);
    if (!observed) return false;
    for (const auto& correction:*observed) {
      const auto key=correction_key(correction);
      if (pending_corrections_.contains(key)) continue;
      const auto applied=correction_bindings_.find(key);
      if (applied==correction_bindings_.end()) return false;
      const auto& f=applied->second;
      if (f[2]!=correction.correction_id ||
          f[3]!=correction.predecessor_revision ||
          f[4]!=correction.revision ||
          f[5]!=static_cast<std::uint64_t>(correction.kind) ||
          f[8]!=correction.target.tenant_id ||
          f[9]!=correction.target.venue_id ||
          f[10]!=correction.target.venue_session_id ||
          f[11]!=correction.target.execution_id ||
          f[12]!=correction.source_key.tenant_id ||
          f[13]!=correction.source_key.producer_id ||
          f[14]!=correction.source_key.partition_key ||
          f[15]!=correction.source_key.epoch ||
          f[16]!=correction.source_key.event_id ||
          f[17]!=correction.target_source_key.tenant_id ||
          f[18]!=correction.target_source_key.producer_id ||
          f[19]!=correction.target_source_key.partition_key ||
          f[20]!=correction.target_source_key.epoch ||
          f[21]!=correction.target_source_key.event_id ||
          f[22]!=correction.producer_sequence ||
          f[23]!=(correction.replacement ?
              correction.replacement->account_id : 0) ||
          f[24]!=(correction.replacement ?
              correction.replacement->instrument_id : 0) ||
          f[25]!=(correction.replacement ?
              static_cast<std::uint64_t>(correction.replacement->side) : 0) ||
          f[26]!=(correction.replacement ?
              correction.replacement->order_id : 0) ||
          f[27]!=(correction.replacement ?
              correction.replacement->order_revision : 0) ||
          f[28]!=(correction.replacement ?
              correction.replacement->quantity_lots : 0) ||
          f[29]!=(correction.replacement ?
              std::bit_cast<std::uint64_t>(correction.replacement->price_ticks) : 0))
        return false;
    }
  }
  return true;
}
bool DurableQuantityRiskLedgerV1::source_classified_or_corrected(
    const execution::ExecutionIngressJournal& source) const {
  if (!raw_corrections_caught_up()) return false;
  const auto tail=source.observed_classification_tail();
  if (!tail) return false;
  for (const auto& [sequence,raw]:*tail) {
    if (!raw) continue;
    const auto correction=std::find_if(source.raw_corrections().begin(),
        source.raw_corrections().end(),[&](const auto& event) {
          return event.producer_sequence==sequence;
        });
    if (correction==source.raw_corrections().end() ||
        !correction_bindings_.contains(correction_key(*correction)))
      return false;
  }
  return true;
}
bool DurableQuantityRiskLedgerV1::register_pending_correction(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::ExecutionCorrectionV2& correction,
    const execution::DurableCorrectionJournalV2& corrections,
    const execution_flow::DurableCorrectionRecoveryV2& recovery) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write() || !recovery.healthy() ||
      !corrections.healthy() ||
      !correction_eligible(token,original,correction,
                           recovery.binding().oms_command_id))
    return false;
  const auto& binding=recovery.binding();
  const auto gtc=corrections.file_identity();
  const auto wal=correction_ingress.file_identity();
  const auto wal_cut=correction_ingress.validated_wal_cut();
  const auto raw=correction_ingress.validated_raw_correction_cut(correction);
  if (!gtc || !wal || !wal_cut || !raw ||
      binding.target.tie()!=correction.target.tie() ||
      binding.original_source.tie()!=correction.target_source_key.tie() ||
      binding.correction_source.tie()!=correction.source_key.tie() ||
      binding.correction_id!=correction.correction_id ||
      (binding.correction_file.device &&
       (binding.correction_file.device!=gtc->device ||
        binding.correction_file.inode!=gtc->inode))) return false;
  const auto& records=corrections.records();
  const auto conflicting=std::find_if(records.begin(),records.end(),
      [&](const auto& event) {
        return event.source_key.tie()==correction.source_key.tie() ||
            (event.target.tie()==correction.target.tie() &&
             event.correction_id==correction.correction_id);
      });
  if (conflicting!=records.end() &&
      conflicting->tie()!=correction.tie()) return false;
  const auto stream=correction_ingress.stream();
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        return source.stream.tenant_id==stream.tenant_id &&
            source.stream.producer_id==stream.producer_id &&
            source.stream.partition_key==stream.partition_key &&
            source.stream.epoch==stream.epoch &&
            source.path==correction_ingress.path() &&
            source.device==wal->device && source.inode==wal->inode;
      });
  const auto evidence_matches=[&] {
    return correction_eligible(token,original,correction,
                               binding.oms_command_id) &&
           correction_ingress.observed_wal_matches_disk(*wal_cut) &&
           corrections.path_identity_matches() &&
           recovery.path_identity_matches();
  };
  if (registered==registry_.sources().end() || !evidence_matches())
    return false;
  const auto fields=pending_fields(token,original,correction,
      binding.oms_command_id,*wal,*gtc);
  const auto key=pending_key(fields);
  if (correction_bindings_.contains(key)) return true;
  if (const auto old=pending_corrections_.find(key);
      old!=pending_corrections_.end()) return old->second==fields;
  if (!persist(9,fields)) return false;
  if (correction_ingress.validated_raw_correction_cut(correction)!=raw ||
      !evidence_matches()) {
    fail(RiskJournalStatusV1::SourceUnavailable); return false;
  }
  pending_corrections_.emplace(key,fields);
  return true;
}
RiskCorrectionStatusV1 DurableQuantityRiskLedgerV1::apply_correction(
    std::uint64_t token,const execution::TradeReportV1& original,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::ExecutionCorrectionV2& correction,
    const execution::DurableCorrectionJournalV2& corrections,
    const execution_flow::DurableCorrectionRecoveryV2& recovery,
    const oms::DurableReservationLedger& oms) {
  using Status=RiskCorrectionStatusV1;
  if (runtime::HotPathIoScopeV1::active()) return Status::DurabilityError;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write()) return Status::DurabilityError;
  const auto fill=fill_bindings_.find(report_key(original));
  if (fill==fill_bindings_.end() || fill->second[0]!=token ||
      !recovery.healthy() ||
      recovery.binding().oms_command_id==0)
    return Status::EvidenceUnavailable;
  const auto original_stream=execution::IngressStreamV1{
      fill->second[2],fill->second[4],fill->second[3],fill->second[19]};
  Fields expected{};
  encode_report(expected,token,original,original_stream.epoch,
                fill->second[20],fill->second[21]);
  expected[23]=fill->second[23];
  if (expected!=fill->second) return Status::ScopeMismatch;
  const auto wal_cut=correction_ingress.validated_wal_cut();
  if (!wal_cut) return Status::EvidenceUnavailable;
  const RiskCorrectionEvidenceV1 evidence{
      &correction_ingress,&corrections,&recovery,&oms};
  const auto fields=correction_fields(token,original,original_stream,
      correction,recovery.binding().oms_command_id,evidence);
  if (!fields) return Status::EvidenceUnavailable;
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        const auto identity=correction_ingress.file_identity();
        const auto stream=correction_ingress.stream();
        return identity && source.stream.tenant_id==stream.tenant_id &&
            source.stream.producer_id==stream.producer_id &&
            source.stream.partition_key==stream.partition_key &&
            source.stream.epoch==stream.epoch &&
            source.path==correction_ingress.path() &&
            source.device==identity->device &&
            source.inode==identity->inode;
      });
  const auto paths=evidence_paths(evidence);
  const auto evidence_matches=[&] {
    return original_fill_source_available(fill->second) &&
           correction_ingress.observed_wal_matches_disk(*wal_cut) &&
           bound_prefixes_match(*fields,paths);
  };
  if (registered==registry_.sources().end() || !evidence_matches())
    return Status::EvidenceUnavailable;
  if (!pending_corrections_.empty()) {
    const auto pending=pending_corrections_.find(correction_key(correction));
    if (pending==pending_corrections_.end() ||
        pending->second[0]!=token ||
        pending->second[1]!=recovery.binding().oms_command_id ||
        pending->second[6]!=original.execution_id ||
        pending->second[11]!=correction.source_key.event_id ||
        pending->second[17]!=original.quantity_lots ||
        pending->second[18]!=fields->at(7))
      return Status::IdempotencyConflict;
  }
  const auto old=correction_bindings_.find(correction_key(correction));
  if (old!=correction_bindings_.end())
    return same_correction_record(old->second,*fields)
        ? Status::Replay : Status::IdempotencyConflict;
  auto preview=ledger_;
  const auto status=preview.apply_correction(token,original,original_stream,
      correction,recovery.binding().oms_command_id);
  if (status!=Status::Applied) return status;
  if (!persist_correction(*fields)) return Status::DurabilityError;
  const auto current=correction_fields(token,original,original_stream,
      correction,recovery.binding().oms_command_id,evidence);
  if (!current || !same_correction_record(*fields,*current) ||
      !evidence_matches()) {
    fail(RiskJournalStatusV1::SourceUnavailable);
    return Status::DurabilityError;
  }
  ledger_=std::move(preview);
  correction_bindings_.emplace(correction_key(correction),*fields);
  correction_paths_.emplace(correction_key(correction),paths);
  pending_corrections_.erase(correction_key(correction));
  return Status::Applied;
}
bool DurableQuantityRiskLedgerV1::set_limit(
    QuantityRiskScopeV1 scope,std::uint64_t maximum) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write()) return false;
  if (!ledger_.set_limit(scope,maximum)) return false;
  Fields fields{};
  fields[0]=scope.tenant_id; fields[1]=scope.account_id;
  fields[2]=scope.instrument_id; fields[3]=maximum; fields[22]=1;
  return persist(1,fields);
}
AdmissionResultV1 DurableQuantityRiskLedgerV1::admit(
    std::uint64_t command_id,const contracts::ExecutionIntentV1& intent) {
  if (runtime::HotPathIoScopeV1::active())
    return {AdmissionStatusV1::DurabilityError,{}};
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write())
    return {AdmissionStatusV1::DurabilityError,{}};
  if (!pending_corrections_.empty() || !raw_corrections_caught_up() ||
      !baseline_facts_reconciled()) {
    return {AdmissionStatusV1::CorrectionPending,{}};
  }
  const auto result=ledger_.admit(command_id,intent);
  if (result.status==AdmissionStatusV1::Invalid ||
      result.status==AdmissionStatusV1::Replay ||
      result.status==AdmissionStatusV1::IdempotencyConflict)
    return result;
  Fields fields{};
  fields[0]=command_id; fields[1]=intent.intent_id;
  fields[2]=intent.tenant_id; fields[3]=intent.account_id;
  fields[4]=intent.book_id; fields[5]=intent.venue_id;
  fields[6]=intent.instrument_id;
  fields[7]=static_cast<std::uint64_t>(intent.side);
  fields[8]=std::bit_cast<std::uint64_t>(intent.limit_price_ticks);
  fields[9]=intent.open_quantity_lots;
  fields[10]=intent.risk_admission_token;
  fields[22]=static_cast<std::uint64_t>(result.status);
  fields[23]=result.admission ? result.admission->token : 0;
  if (!persist(2,fields))
    return {AdmissionStatusV1::DurabilityError,{}};
  if (!raw_corrections_caught_up() || !baseline_facts_reconciled())
    return {AdmissionStatusV1::CorrectionPending,{}};
  return result;
}
bool DurableQuantityRiskLedgerV1::verifies(
    const AdmissionV1& admission,
    const contracts::ExecutionIntentV1& intent) const {
  return !runtime::HotPathIoScopeV1::active() &&
         path_identity_matches() && manifest_.matches(registry_) &&
         correction_evidence_matches() && pending_corrections_.empty() &&
         raw_corrections_caught_up() && baseline_facts_reconciled() &&
         ledger_.verifies(admission,intent);
}
bool DurableQuantityRiskLedgerV1::bind_route(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up() || !baseline_facts_reconciled() ||
      !ledger_.bind_route(token,order_id,order_revision,reservation_id))
    return false;
  Fields fields{};
  fields[0]=token; fields[1]=order_id; fields[2]=order_revision;
  fields[3]=reservation_id; fields[22]=1;
  if (!persist(3,fields)) return false;
  return raw_corrections_caught_up() && baseline_facts_reconciled();
}
bool DurableQuantityRiskLedgerV1::oms_consistent(
    const oms::DurableReservationLedger& oms) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up() || !baseline_facts_reconciled() ||
      !ledger_.oms_consistent(oms))
    return false;
  for (const auto& [key,fields] : cancel_bindings_) {
    (void)key;
    const auto fact=decode_cancel(fields);
    auto preview=ledger_;
    if (preview.transfer_cancel(fields[0],fact)!=CancelStatusV1::Replay ||
        !oms.command_matches_external_cancel(fields[23],fact)) return false;
  }
  return raw_corrections_caught_up() && baseline_facts_reconciled();
}
bool DurableQuantityRiskLedgerV1::route_matches(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !reconciliation_route_matches(token,order_id,order_revision,
          reservation_id) || !baseline_facts_reconciled()) return false;
  return raw_corrections_caught_up() && baseline_facts_reconciled();
}
bool DurableQuantityRiskLedgerV1::reconciliation_route_matches(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) const {
  return !runtime::HotPathIoScopeV1::active() &&
         path_identity_matches() && manifest_.matches(registry_) &&
         correction_evidence_matches() && pending_corrections_.empty() &&
         raw_corrections_caught_up() &&
         ledger_.route_matches(token,order_id,order_revision,reservation_id);
}
std::optional<bool> DurableQuantityRiskLedgerV1::fill_match(
    std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t lots) const {
  if (runtime::HotPathIoScopeV1::active() || !baseline_facts_reconciled())
    return std::nullopt;
  const auto result=reconciliation_fill_match(token,tenant,venue,session,
                                              execution_id,lots);
  if (!result || !raw_corrections_caught_up() ||
      !baseline_facts_reconciled()) return std::nullopt;
  return result;
}
std::optional<bool> DurableQuantityRiskLedgerV1::reconciliation_fill_match(
    std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t lots) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up())
    return std::nullopt;
  return ledger_.fill_match(token,tenant,venue,session,execution_id,lots);
}
bool DurableQuantityRiskLedgerV1::verified_fill_binding(
    std::uint64_t token,std::uint64_t oms_command_id,
    const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& source) const {
  if (runtime::HotPathIoScopeV1::active() || !token || !oms_command_id)
    return false;
  const auto position=journal_position();
  const auto file=source.file_identity();
  const auto stored=fill_bindings_.find(report_key(report));
  if (!position || !file || stored==fill_bindings_.end()) return false;
  Fields expected{};
  encode_report(expected,token,report,source.stream().epoch,file->device,file->inode);
  expected[23]=oms_command_id;
  return stored->second==expected && source.durable_report_matches(report) &&
      original_fill_source_available(expected) &&
      fill_match(token,report.envelope.tenant_id,report.venue_id,
          report.venue_session_id,report.execution_id,report.quantity_lots)==true &&
      journal_position()==position;
}

bool DurableQuantityRiskLedgerV1::verified_fill_at_classified_cut(
    std::uint64_t token,std::uint64_t reservation_id,std::uint64_t oms_command_id,
    const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& source) const {
  if (runtime::HotPathIoScopeV1::active() || !token || !reservation_id ||
      !oms_command_id || !baseline_facts_reconciled()) return false;
  const auto position=journal_position();
  const auto file=source.file_identity();
  const auto cut=source.validated_first_complete_prefix_covering(
      report.envelope.producer_sequence);
  const auto stored=fill_bindings_.find(report_key(report));
  if (!position || !file || !cut || stored==fill_bindings_.end()) return false;
  Fields expected{};
  encode_report(expected,token,report,source.stream().epoch,file->device,file->inode);
  expected[23]=oms_command_id;
  return stored->second==expected && source.durable_report_matches(report) &&
      original_fill_source_available(expected) &&
      ledger_.route_matches(token,report.order_id,report.order_revision,reservation_id) &&
      ledger_.fill_match(token,report.envelope.tenant_id,report.venue_id,
          report.venue_session_id,report.execution_id,report.quantity_lots)==true &&
      source.validates_complete_prefix_cut(*cut) && journal_position()==position;
}

bool DurableQuantityRiskLedgerV1::register_fill(
    std::uint64_t token,std::uint64_t oms_command_id,
    const execution::TradeReportV1& report,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write() || !oms_command_id ||
      !ingress.durable_report_matches(report)) return false;
  for (const auto& entry : cancel_bindings_) {
    const auto& cancel=entry.second;
    if (cancel[0]==token &&
        (!ledger_.cancel_transferred(token) ||
         !oms.command_matches_external_cancel(cancel[23],decode_cancel(cancel))))
      return false;
  }
  const auto identity=ingress.file_identity();
  const auto stream=ingress.stream();
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        return source.stream.tenant_id==stream.tenant_id &&
               source.stream.producer_id==stream.producer_id &&
               source.stream.partition_key==stream.partition_key &&
               source.stream.epoch==stream.epoch &&
               source.path==ingress.path();
      });
  if (!identity || registered==registry_.sources().end() ||
      identity->device!=registered->device ||
      identity->inode!=registered->inode ||
      !same_stream(stream,report,stream.epoch)) return false;
  auto preview=ledger_;
  const auto status=preview.consume_confirmed_fill(
      token,report,ingress,&reconciliation_verifier_);
  if (status!=ConsumeStatusV1::Applied &&
      status!=ConsumeStatusV1::Replay) return false;
  Fields fields{};
  encode_report(fields,token,report,stream.epoch,
                identity->device,identity->inode);
  fields[23]=oms_command_id;
  const auto bindings=ledger_.bound_admissions();
  const auto binding=std::find_if(bindings.begin(),bindings.end(),
      [&](const auto& item) { return item.admission.token==token; });
  if (binding==bindings.end()) return false;
  const auto old=fill_bindings_.find(report_key(report));
  if (old!=fill_bindings_.end()) {
    if (old->second!=fields || !oms.path_identity_matches()) return false;
    const auto used=oms.command_id_used(
        report.envelope.tenant_id,oms_command_id);
    if (!used) return false;
    if (!*used) return true;
    const auto matches=oms.command_matches_external_fill(
        report.envelope.tenant_id,oms_command_id,
        report.venue_id,report.venue_session_id,
        binding->reservation_id,
        report.execution_id,report.quantity_lots);
    return matches && *matches;
  }
  if (std::any_of(fill_bindings_.begin(),fill_bindings_.end(),
          [&](const auto& entry) {
            return entry.second[2]==fields[2] &&
                   entry.second[23]==oms_command_id;
          }) || std::any_of(cancel_bindings_.begin(),
          cancel_bindings_.end(),[&](const auto& entry) {
            return entry.second[2]==fields[2] &&
                   entry.second[23]==oms_command_id;
          })) return false;
  const auto already_in_oms=oms.external_fill_match(
      report.envelope.tenant_id,report.venue_id,
      report.venue_session_id,report.execution_id,
      binding->reservation_id,report.quantity_lots);
  const auto used=oms.command_id_used(
      report.envelope.tenant_id,oms_command_id);
  if (!already_in_oms || !used || *used ||
      !oms.path_identity_matches()) return false;
  if (!persist(5,fields)) return false;
  const auto final_identity=ingress.file_identity();
  if (!final_identity || final_identity->device!=identity->device ||
      final_identity->inode!=identity->inode ||
      !ingress.durable_report_matches(report) ||
      ledger_.verify_fill_reservation(
          token,report,ingress,&reconciliation_verifier_)!=
          ConsumeStatusV1::Applied) {
    fail(RiskJournalStatusV1::SourceUnavailable); return false;
  }
  fill_bindings_.emplace(report_key(report),fields);
  return true;
}
bool DurableQuantityRiskLedgerV1::register_cancel(
    std::uint64_t token,std::uint64_t oms_command_id,
    const contracts::ExternalCancelConfirmedV1& fact,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  if (runtime::HotPathIoScopeV1::active()) return false;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write() || !oms_command_id || !fact.valid() ||
      !ingress.validated_wal_cut() || !confirmed_cancel(ingress,fact) ||
      !oms.path_identity_matches())
    return false;
  const auto identity=ingress.file_identity();
  const auto stream=ingress.stream();
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        return source.stream.tenant_id==stream.tenant_id &&
               source.stream.producer_id==stream.producer_id &&
               source.stream.partition_key==stream.partition_key &&
               source.stream.epoch==stream.epoch &&
               source.path==ingress.path();
      });
  if (!identity || registered==registry_.sources().end() ||
      identity->device!=registered->device ||
      identity->inode!=registered->inode ||
      !same_stream(stream,fact,stream.epoch)) return false;
  Fields fields{};
  encode_cancel(fields,token,fact,stream.epoch,identity->device,
                identity->inode,oms_command_id);
  const auto old=cancel_bindings_.find(cancel_key(fact));
  if (old!=cancel_bindings_.end()) {
    if (old->second!=fields) return false;
    const auto used=oms.command_id_used(fact.envelope.tenant_id,oms_command_id);
    return used && (!*used ||
        oms.command_matches_external_cancel(oms_command_id,fact));
  }
  auto preview=ledger_;
  if (preview.transfer_cancel(token,fact)!=CancelStatusV1::Applied)
    return false;
  const auto hold=oms.snapshot_hold(fact.envelope.tenant_id,
                                    fact.reservation_id);
  if (!hold || !hold->cancel_pending || hold->lots!=fact.cancelled_lots ||
      hold->order!=fact.order_id || hold->revision!=fact.order_revision ||
      hold->cancel_request_id!=fact.cancel_request_id) return false;
  const auto used=oms.command_id_used(fact.envelope.tenant_id,oms_command_id);
  if (!used || *used ||
      std::any_of(cancel_bindings_.begin(),cancel_bindings_.end(),
          [&](const auto& entry) {
            return entry.second[2]==fields[2] &&
                   entry.second[23]==oms_command_id;
          }) || std::any_of(fill_bindings_.begin(),
          fill_bindings_.end(),[&](const auto& entry) {
            return entry.second[2]==fields[2] &&
                   entry.second[23]==oms_command_id;
          })) return false;
  if (!persist(6,fields)) return false;
  const auto after=ingress.file_identity();
  if (!after || after->device!=identity->device ||
      after->inode!=identity->inode || !ingress.validated_wal_cut()) {
    fail(RiskJournalStatusV1::SourceUnavailable); return false;
  }
  cancel_bindings_.emplace(cancel_key(fact),fields);
  return true;
}
std::optional<bool> DurableQuantityRiskLedgerV1::cancel_registration_matches(
    std::uint64_t token,std::uint64_t oms_command_id,
    const contracts::ExternalCancelConfirmedV1& fact,
    const execution::ExecutionIngressJournal& source) const {
  if (runtime::HotPathIoScopeV1::active() || !token || !oms_command_id ||
      !fact.valid() || !source.validated_wal_cut() || !confirmed_cancel(source,fact))
    return std::nullopt;
  const auto risk_cut=journal_position();
  const auto file=source.file_identity();
  const auto stream=source.stream();
  if (!risk_cut || !file || !same_stream(stream,fact,stream.epoch) ||
      !ledger_.route_matches(token,fact.order_id,fact.order_revision,fact.reservation_id))
    return std::nullopt;
  const auto binding=cancel_bindings_.find(cancel_key(fact));
  if (binding==cancel_bindings_.end()) return false;
  Fields expected{};
  encode_cancel(expected,token,fact,stream.epoch,file->device,file->inode,oms_command_id);
  if (binding->second!=expected || journal_position()!=risk_cut) return std::nullopt;
  return true;
}
CancelStatusV1 DurableQuantityRiskLedgerV1::transfer_cancel(
    std::uint64_t token,
    const contracts::ExternalCancelConfirmedV1& fact,
    const execution::ExecutionIngressJournal& ingress) {
  if (runtime::HotPathIoScopeV1::active())
    return CancelStatusV1::UnconfirmedFact;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write()) return CancelStatusV1::DurabilityError;
  if (!fact.valid() || !ingress.validated_wal_cut() ||
      !confirmed_cancel(ingress,fact))
    return CancelStatusV1::UnconfirmedFact;
  const auto identity=ingress.file_identity();
  const auto stream=ingress.stream();
  const auto binding=cancel_bindings_.find(cancel_key(fact));
  if (!identity || binding==cancel_bindings_.end() ||
      !same_stream(stream,fact,stream.epoch))
    return CancelStatusV1::UnconfirmedFact;
  Fields expected{};
  encode_cancel(expected,token,fact,stream.epoch,identity->device,
                identity->inode,binding->second[23]);
  if (expected!=binding->second) return CancelStatusV1::IdempotencyConflict;
  auto preview=ledger_;
  const auto status=preview.transfer_cancel(token,fact);
  if (status!=CancelStatusV1::Applied) return status;
  if (!persist(7,expected)) return CancelStatusV1::DurabilityError;
  const auto result=ledger_.transfer_cancel(token,fact);
  const auto after=ingress.file_identity();
  if (!after || after->device!=identity->device ||
      after->inode!=identity->inode || !ingress.validated_wal_cut()) {
    fail(RiskJournalStatusV1::SourceUnavailable);
    return CancelStatusV1::DurabilityError;
  }
  return result;
}
std::optional<std::vector<PendingExternalFillV1>>
DurableQuantityRiskLedgerV1::discover_unreconciled(
    const oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> observed;
  observed.reserve(sources.size());
  for (const auto& source:sources) observed.push_back(source.get());
  return discover_unreconciled(oms,observed);
}
std::optional<std::vector<PendingExternalFillV1>>
DurableQuantityRiskLedgerV1::discover_unreconciled(
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources)
    const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const auto legacy=inspect_legacy_disposition(internal_pair_directory_,
      internal_route_directory_,legacy_quarantine_inventory_path_,
      legacy_migration_directory_);
  if (!legacy.ready()) return std::nullopt;
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !oms.path_identity_matches() ||
      sources.size()!=manifest_.required().size()) return std::nullopt;
  const auto oms_cut=oms.journal_position();
  const auto durable_oms=legacy_migration_enabled() ? oms.validated_journal_cut() : std::nullopt;
  if (!oms_cut || (legacy_migration_enabled() && !durable_oms))
    return std::nullopt;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen;
  std::vector<std::uint64_t> cuts;
  cuts.reserve(sources.size());
  for (const auto& source : sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        !source_classified_or_corrected(*source))
      return std::nullopt;
    const auto stream=source->stream();
    if (!seen.emplace(stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch).second)
      return std::nullopt;
    const auto registered=std::find_if(registry_.sources().begin(),
        registry_.sources().end(),[&](const auto& candidate) {
          return candidate.stream.tenant_id==stream.tenant_id &&
                 candidate.stream.producer_id==stream.producer_id &&
                 candidate.stream.partition_key==stream.partition_key &&
                 candidate.stream.epoch==stream.epoch &&
                 candidate.path==source->path();
        });
    const auto identity=source->file_identity();
    if (registered==registry_.sources().end() || !identity ||
        identity->device!=registered->device ||
        identity->inode!=registered->inode) return std::nullopt;
    cuts.push_back(source->last_durable_sequence());
  }
  if (internal_pair_directory_.empty()!=internal_route_directory_.empty())
    return std::nullopt;
  const auto internal=internal_pair_directory_.empty()
      ? std::optional<InternalFacts>{InternalFacts{}}
      : verified_internal_pair_facts(internal_pair_directory_,
          internal_route_directory_,legacy_quarantine_inventory_path_,legacy,
          oms,registry_,sources);
  if (!internal) return std::nullopt;
  const auto bindings=ledger_.bound_admissions();
  std::vector<PendingExternalFillV1> pending;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen_executions;
  for (std::size_t i=0;i<sources.size();++i) {
    for (const auto& report : sources[i]->ledger().snapshot()) {
      if (!seen_executions.emplace(report.envelope.tenant_id,
              report.venue_id,report.venue_session_id,
              report.execution_id).second) return std::nullopt;
      const auto internal_fact=internal->find(
          InternalFactKey{i,report.envelope.event_id});
      if (internal_fact!=internal->end()) {
        if (!same_report(internal_fact->second,report)) return std::nullopt;
        continue;
      }
      const auto registered_fill=fill_bindings_.find(report_key(report));
      std::optional<std::uint64_t> witnessed_reservation;
      if (sources[i]->recovered_via_reconciliation(
              report.envelope.producer_sequence)) {
        witnessed_reservation=sources[i]->reconciled_external_reservation(
            report,reconciliation_verifier_);
        if (!witnessed_reservation) return std::nullopt;
      }
      const BoundRiskAdmissionV1* matched=nullptr;
      for (const auto& binding : bindings) {
        const auto& intent=binding.admission.intent;
        if (report.envelope.tenant_id!=intent.tenant_id ||
            report.order_id!=binding.order_id ||
            report.order_revision!=binding.order_revision ||
            report.account_id!=intent.account_id ||
            report.venue_id!=intent.venue_id ||
            report.instrument_id!=intent.instrument_id ||
            report.side!=intent.side ||
            (witnessed_reservation &&
             binding.reservation_id!=*witnessed_reservation)) continue;
        if (registered_fill!=fill_bindings_.end() &&
            registered_fill->second[0]!=binding.admission.token) continue;
        if (matched) return std::nullopt;
        matched=&binding;
      }
      // Every remaining fact needs an external Risk route. Internal facts
      // were removed only after their completed GTB/GIR/OMS proof matched.
      if (!matched) return std::nullopt;
      if (registered_fill!=fill_bindings_.end()) {
        const auto identity=sources[i]->file_identity();
        if (!identity) return std::nullopt;
        Fields expected{};
        encode_report(expected,matched->admission.token,report,
            sources[i]->stream().epoch,identity->device,identity->inode);
        expected[23]=registered_fill->second[23];
        if (expected!=registered_fill->second) return std::nullopt;
      }
      const auto& intent=matched->admission.intent;
      if (!report.quantity_lots || report.price_ticks<=0 ||
          (intent.side==contracts::Side::Buy &&
           report.price_ticks>intent.limit_price_ticks) ||
          (intent.side==contracts::Side::Sell &&
           report.price_ticks<intent.limit_price_ticks))
        return std::nullopt;
      const auto in_risk=ledger_.fill_match(matched->admission.token,
          report.envelope.tenant_id,report.venue_id,
          report.venue_session_id,report.execution_id,
          report.quantity_lots);
      const auto in_oms=oms.external_fill_match(
          report.envelope.tenant_id,report.venue_id,
          report.venue_session_id,report.execution_id,
          matched->reservation_id,report.quantity_lots);
      if (!in_risk || !in_oms) return std::nullopt;
      if (*in_risk && *in_oms) continue;
      // The report carries no ReservationId. Both missing requires the
      // fsynced type-5 token/command binding; order fields are insufficient.
      if (!*in_risk && !*in_oms &&
          registered_fill==fill_bindings_.end()) return std::nullopt;
      pending.push_back({report,matched->admission.token,
          matched->reservation_id,
          registered_fill==fill_bindings_.end() ? 0 :
              registered_fill->second[23],i,
          *in_risk ? PendingFillSideV1::RiskOnly :
          (*in_oms ? PendingFillSideV1::OmsOnly :
                     PendingFillSideV1::MissingBoth)});
    }
  }
  for (std::size_t i=0;i<sources.size();++i)
    if (!sources[i]->healthy() || !sources[i]->path_identity_matches() ||
        sources[i]->last_durable_sequence()!=cuts[i] ||
        !source_classified_or_corrected(*sources[i]))
      return std::nullopt;
  if (!internal_pair_directory_.empty()) {
    const auto rechecked=verified_internal_pair_facts(
        internal_pair_directory_,internal_route_directory_,
        legacy_quarantine_inventory_path_,legacy,oms,registry_,sources);
    if (!rechecked || rechecked->size()!=internal->size())
      return std::nullopt;
    for (const auto& [key,report]:*internal) {
      const auto found=rechecked->find(key);
      if (found==rechecked->end() ||
          !same_report(report,found->second))
        return std::nullopt;
    }
  }
  if (durable_oms &&
      (!inspect_legacy_disposition(internal_pair_directory_,
          internal_route_directory_,
          legacy_quarantine_inventory_path_,legacy_migration_directory_)
           .same_ready_cut(legacy) || oms.validated_journal_cut()!=durable_oms ||
       !migration_sources_match(sources,cuts))) return std::nullopt;
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      oms.journal_position()!=oms_cut) return std::nullopt;
  return pending;
}
std::optional<std::vector<PendingExternalCancelV1>>
DurableQuantityRiskLedgerV1::discover_unreconciled_cancels(
    const oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources) const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> observed;
  observed.reserve(sources.size());
  for (const auto& source:sources) observed.push_back(source.get());
  return discover_unreconciled_cancels(oms,observed);
}
std::optional<std::vector<PendingExternalCancelV1>>
DurableQuantityRiskLedgerV1::discover_unreconciled_cancels(
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources)
    const {
  if (runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const auto legacy=inspect_legacy_disposition(internal_pair_directory_,
      internal_route_directory_,legacy_quarantine_inventory_path_,
      legacy_migration_directory_);
  if (!legacy.ready()) return std::nullopt;
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !oms.path_identity_matches() ||
      sources.size()!=manifest_.required().size()) return std::nullopt;
  const auto oms_cut=oms.journal_position();
  const auto durable_oms=legacy_migration_enabled() ? oms.validated_journal_cut() : std::nullopt;
  if (!oms_cut || (legacy_migration_enabled() && !durable_oms))
    return std::nullopt;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen_streams;
  std::vector<std::uint64_t> cuts;
  cuts.reserve(sources.size());
  for (const auto& source : sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        !source_classified_or_corrected(*source))
      return std::nullopt;
    const auto stream=source->stream();
    if (!seen_streams.emplace(stream.tenant_id,stream.producer_id,
                              stream.partition_key,stream.epoch).second)
      return std::nullopt;
    const auto registered=std::find_if(registry_.sources().begin(),
        registry_.sources().end(),[&](const auto& candidate) {
          return candidate.stream.tenant_id==stream.tenant_id &&
                 candidate.stream.producer_id==stream.producer_id &&
                 candidate.stream.partition_key==stream.partition_key &&
                 candidate.stream.epoch==stream.epoch &&
                 candidate.path==source->path();
        });
    const auto identity=source->file_identity();
    if (registered==registry_.sources().end() || !identity ||
        identity->device!=registered->device ||
        identity->inode!=registered->inode) return std::nullopt;
    cuts.push_back(source->last_durable_sequence());
  }
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen_acks;
  std::vector<PendingExternalCancelV1> pending;
  for (std::size_t i=0;i<sources.size();++i) {
    const auto identity=sources[i]->file_identity();
    if (!identity) return std::nullopt;
    for (const auto& fact : sources[i]->cancel_facts_snapshot()) {
      if (!fact.valid() ||
          !same_stream(sources[i]->stream(),fact,sources[i]->stream().epoch))
        return std::nullopt;
      const auto key=cancel_key(fact);
      if (!seen_acks.insert(key).second) return std::nullopt;
      const auto binding=cancel_bindings_.find(key);
      if (binding==cancel_bindings_.end()) return std::nullopt;
      const auto& fields=binding->second;
      Fields expected{};
      encode_cancel(expected,fields[0],fact,sources[i]->stream().epoch,
                    identity->device,identity->inode,fields[23]);
      if (expected!=fields) return std::nullopt;
      auto preview=ledger_;
      const auto risk_status=preview.transfer_cancel(fields[0],fact);
      if (risk_status!=CancelStatusV1::Applied &&
          risk_status!=CancelStatusV1::Replay) return std::nullopt;
      const auto used=oms.command_id_used(fact.envelope.tenant_id,fields[23]);
      if (!used) return std::nullopt;
      const bool in_oms=oms.command_matches_external_cancel(fields[23],fact);
      if (*used && !in_oms) return std::nullopt;
      if (!in_oms) {
        const auto hold=oms.snapshot_hold(fact.envelope.tenant_id,
                                          fact.reservation_id);
        if (!hold || !hold->cancel_pending ||
            hold->order!=fact.order_id ||
            hold->revision!=fact.order_revision ||
            hold->cancel_request_id!=fact.cancel_request_id ||
            hold->lots!=fact.cancelled_lots) return std::nullopt;
      }
      const bool in_risk=risk_status==CancelStatusV1::Replay;
      if (in_oms && in_risk) continue;
      pending.push_back({fact,fields[0],fields[23],i,
          in_risk ? PendingCancelSideV1::RiskOnly :
          (in_oms ? PendingCancelSideV1::OmsOnly :
                    PendingCancelSideV1::MissingBoth)});
    }
  }
  if (seen_acks.size()!=cancel_bindings_.size()) return std::nullopt;
  if (!legacy.migrated.empty() &&
      !verified_internal_pair_facts(internal_pair_directory_,internal_route_directory_,
          legacy_quarantine_inventory_path_,legacy,oms,registry_,sources))
    return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i)
    if (!sources[i]->healthy() || !sources[i]->path_identity_matches() ||
        sources[i]->last_durable_sequence()!=cuts[i] ||
        !source_classified_or_corrected(*sources[i]))
      return std::nullopt;
  if (durable_oms &&
      (!inspect_legacy_disposition(internal_pair_directory_,
          internal_route_directory_,
          legacy_quarantine_inventory_path_,legacy_migration_directory_)
           .same_ready_cut(legacy) || oms.validated_journal_cut()!=durable_oms ||
       !migration_sources_match(sources,cuts))) return std::nullopt;
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      oms.journal_position()!=oms_cut) return std::nullopt;
  return pending;
}
std::optional<PendingExternalCancelV1>
DurableQuantityRiskLedgerV1::verified_cancel_binding(
    const contracts::ExternalCancelConfirmedV1& fact,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& source,
    const execution::IngressStreamV1& stream,
    const execution::IngressFileIdentityV1& file,
    const execution::IngressClassifiedPrefixCutV1& prefix) const {
  if (runtime::HotPathIoScopeV1::active() || !pending_corrections_.empty())
    return std::nullopt;
  return verified_cancel_at_classified_cut(fact,oms,source,stream,file,prefix);
}
std::optional<PendingExternalCancelV1>
DurableQuantityRiskLedgerV1::verified_cancel_at_classified_cut(
    const contracts::ExternalCancelConfirmedV1& fact,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& source,
    const execution::IngressStreamV1& stream,
    const execution::IngressFileIdentityV1& file,
    const execution::IngressClassifiedPrefixCutV1& prefix) const {
  if (runtime::HotPathIoScopeV1::active() || !fact.valid() ||
      !healthy_ || !source.healthy() || !source.path_identity_matches() ||
      !path_identity_matches() || !oms.path_identity_matches() ||
      !manifest_.matches(registry_) || !correction_evidence_matches() ||
      std::tuple{source.stream().tenant_id,source.stream().producer_id,
                 source.stream().partition_key,source.stream().epoch}!=
          std::tie(stream.tenant_id,stream.producer_id,
                   stream.partition_key,stream.epoch) ||
      prefix.sequence<fact.envelope.producer_sequence ||
      source.last_classified_sequence()<prefix.sequence ||
      source.last_durable_sequence()<prefix.sequence)
    return std::nullopt;
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& candidate) {
        return candidate.path==source.path() &&
            candidate.stream.tenant_id==stream.tenant_id &&
            candidate.stream.producer_id==stream.producer_id &&
            candidate.stream.partition_key==stream.partition_key &&
            candidate.stream.epoch==stream.epoch;
      });
  const auto source_file=source.file_identity();
  const auto current_prefix=source.validated_first_complete_prefix_covering(
      fact.envelope.producer_sequence);
  if (registered==registry_.sources().end() || !source_file ||
      source_file->device!=file.device || source_file->inode!=file.inode ||
      registered->device!=file.device || registered->inode!=file.inode ||
      !current_prefix || current_prefix->sequence!=prefix.sequence ||
      current_prefix->byte_size!=prefix.byte_size ||
      current_prefix->crc32!=prefix.crc32)
    return std::nullopt;
  const auto source_cut=source.last_durable_sequence();
  const auto risk_cut=journal_position();
  const auto oms_cut=oms.validated_journal_cut();
  const auto found=cancel_bindings_.find(cancel_key(fact));
  if (!risk_cut || !oms_cut || found==cancel_bindings_.end()) return std::nullopt;
  const auto& fields=found->second;
  Fields expected{};
  encode_cancel(expected,fields[0],fact,stream.epoch,file.device,file.inode,
                fields[23]);
  auto preview=ledger_;
  const auto risk_result=preview.transfer_cancel(fields[0],fact);
  if (expected!=fields || risk_result!=CancelStatusV1::Replay ||
      !oms.command_matches_external_cancel(fields[23],fact))
    return std::nullopt;
  const auto facts=source.cancel_facts_snapshot();
  if (std::count(facts.begin(),facts.end(),fact)!=1 ||
      !source.path_identity_matches() ||
      source.last_durable_sequence()!=source_cut ||
      !source.validates_complete_prefix_cut(*current_prefix) ||
      oms.validated_journal_cut()!=oms_cut || journal_position()!=risk_cut)
    return std::nullopt;
  return PendingExternalCancelV1{fact,fields[0],fields[23],
      static_cast<std::size_t>(std::distance(registry_.sources().begin(),
                                             registered)),
      PendingCancelSideV1::MissingBoth};
}
bool DurableQuantityRiskLedgerV1::durable_cancel_effect_matches(
    const contracts::ExternalCancelConfirmedV1& fact,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& source) const {
  if (runtime::HotPathIoScopeV1::active()) return false;
  const auto found=cancel_bindings_.find(cancel_key(fact));
  if (found==cancel_bindings_.end()) return false;
  const auto risk_cut=journal_position();
  const auto oms_cut=oms.validated_journal_cut();
  const auto& fields=found->second;
  if (!risk_cut || !oms_cut ||
      cancel_registration_matches(fields[0],fields[23],fact,source)!=true ||
      !oms.command_matches_external_cancel(fields[23],fact)) return false;
  auto preview=ledger_;
  return preview.transfer_cancel(fields[0],fact)==CancelStatusV1::Replay &&
      journal_position()==risk_cut && oms.validated_journal_cut()==oms_cut;
}
RiskSourceDiscoveryOutcomeV1
DurableQuantityRiskLedgerV1::discover_unreconciled_sources(
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources)
    const {
  RiskSourceDiscoveryOutcomeV1 result;
  if (runtime::HotPathIoScopeV1::active()) return result;
  const auto legacy=inspect_legacy_disposition(internal_pair_directory_,
      internal_route_directory_,legacy_quarantine_inventory_path_,legacy_migration_directory_,
      &migration_scan_hooks_);
  if (!legacy.evidence_available) return result;
  if (!legacy.blockers.empty()) {
    result.status=RiskSourceDiscoveryStatusV1::NeedsReconciliation;
    result.legacy_blockers=legacy.blockers;
    return result;
  }
  const auto scan_cut=[&]() -> std::optional<std::vector<std::uint64_t>> {
    if (!path_identity_matches() || !manifest_.matches(registry_))
      return std::nullopt;
    const auto risk_cut=journal_position();
    const auto oms_cut=oms.journal_position();
    if (!risk_cut || !oms_cut) return std::nullopt;
    std::vector<std::uint64_t> cut{
        (*risk_cut)[0],(*risk_cut)[1],(*risk_cut)[2],
        (*oms_cut)[0],(*oms_cut)[1],(*oms_cut)[2]};
    cut.reserve(cut.size()+sources.size()*7);
    for (const auto* source:sources) {
      if (!source || !source->healthy() || !source->path_identity_matches())
        return std::nullopt;
      const auto identity=source->file_identity();
      const auto wal=source->validated_wal_cut();
      if (!identity || !wal) return std::nullopt;
      cut.insert(cut.end(),{identity->device,identity->inode,
          wal->first,wal->second,source->last_durable_sequence()});
    }
    if (internal_pair_directory_.empty()) {
      cut.push_back(0);
    } else {
      const auto pairs=internal_directory_cut(internal_pair_directory_);
      const auto routes=internal_directory_cut(internal_route_directory_);
      if (!pairs || !routes) return std::nullopt;
      cut.push_back(pairs->size());
      cut.insert(cut.end(),pairs->begin(),pairs->end());
      cut.push_back(routes->size());
      cut.insert(cut.end(),routes->begin(),routes->end());
    }
    return cut;
  };
  const auto before=scan_cut();
  if (!before) return result;
  auto fills=discover_unreconciled(oms,sources);
  auto cancels=discover_unreconciled_cancels(oms,sources);
  if (!fills || !cancels) return result;
  const auto after=scan_cut();
  const auto legacy_after=inspect_legacy_disposition(internal_pair_directory_,
      internal_route_directory_,legacy_quarantine_inventory_path_,legacy_migration_directory_,
      &migration_scan_hooks_);
  if (!after || *after!=*before || !legacy_after.same_ready_cut(legacy)) return result;
  result.status=RiskSourceDiscoveryStatusV1::Ready;
  result.pending_fills=std::move(*fills);
  result.pending_cancels=std::move(*cancels);
  if (legacy.migration_cut)
    result.migration_cut=LegacyMigrationPublicationCutV1{
        *legacy.inventory_cut,*legacy.pair_cut,*legacy.route_cut,*legacy.migration_cut};
  return result;
}

bool DurableQuantityRiskLedgerV1::legacy_migration_cut_is_current(
    const LegacyMigrationPublicationCutV1& cut) const {
  if (runtime::HotPathIoScopeV1::active() || !legacy_migration_enabled()) return false;
  const execution_flow::LegacyPairQuarantineReaderV1 inventory(
      legacy_quarantine_inventory_path_);
  return inventory.healthy() && inventory.file_cut()==cut.inventory &&
      internal_directory_cut(internal_pair_directory_)==cut.pairs &&
      internal_directory_cut(internal_route_directory_)==cut.routes &&
      internal_directory_cut(legacy_migration_directory_,true)==cut.directory &&
      inventory.still_valid();
}
ConsumeStatusV1 DurableQuantityRiskLedgerV1::consume_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress) {
  if (runtime::HotPathIoScopeV1::active())
    return ConsumeStatusV1::UnconfirmedFact;
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!ready_to_write())
    return ConsumeStatusV1::DurabilityError;
  if (!ingress.validated_wal_cut())
    return ConsumeStatusV1::UnconfirmedFact;
  const auto identity=ingress.file_identity();
  const auto stream=ingress.stream();
  const auto registered=std::find_if(registry_.sources().begin(),
      registry_.sources().end(),[&](const auto& source) {
        return source.stream.tenant_id==stream.tenant_id &&
               source.stream.producer_id==stream.producer_id &&
               source.stream.partition_key==stream.partition_key &&
               source.stream.epoch==stream.epoch &&
               source.path==ingress.path();
      });
  if (!identity || registered==registry_.sources().end() ||
      identity->device!=registered->device ||
      identity->inode!=registered->inode ||
      !same_stream(stream,report,stream.epoch))
    return ConsumeStatusV1::UnconfirmedFact;
  const auto result=ledger_.consume_confirmed_fill(
      token,report,ingress,&reconciliation_verifier_);
  if (result!=ConsumeStatusV1::Applied) return result;
  const auto still_open=ingress.file_identity();
  if (!still_open || still_open->device!=identity->device ||
      still_open->inode!=identity->inode) {
    fail(RiskJournalStatusV1::SourceUnavailable);
    return ConsumeStatusV1::DurabilityError;
  }
  Fields fields{};
  encode_report(fields,token,report,stream.epoch,
                identity->device,identity->inode);
  if (!persist(ledger_.cancel_transferred(token) ? 8 : 4,fields))
    return ConsumeStatusV1::DurabilityError;
  const auto final_identity=ingress.file_identity();
  if (!final_identity || final_identity->device!=identity->device ||
      final_identity->inode!=identity->inode ||
      !ingress.durable_report_matches(report) ||
      ledger_.verify_fill_reservation(
          token,report,ingress,&reconciliation_verifier_)!=
          ConsumeStatusV1::Applied) {
    fail(RiskJournalStatusV1::SourceUnavailable);
    return ConsumeStatusV1::DurabilityError;
  }
  return result;
}
std::optional<std::uint64_t> DurableQuantityRiskLedgerV1::reserved_lots(
    QuantityRiskScopeV1 scope) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !path_identity_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up() || !baseline_facts_reconciled())
    return std::nullopt;
  const auto result=ledger_.reserved_lots(scope);
  if (!raw_corrections_caught_up() || !baseline_facts_reconciled())
    return std::nullopt;
  return result;
}

std::optional<RiskLiabilitySnapshotV1>
DurableQuantityRiskLedgerV1::liabilities_snapshot() const {
  if (runtime::HotPathIoScopeV1::active() ||
      !journal_cut_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up() || !baseline_facts_reconciled())
    return std::nullopt;
  auto snapshot=ledger_.liabilities_snapshot();
  if (!journal_cut_matches() || !manifest_.matches(registry_) ||
      !correction_evidence_matches() || !pending_corrections_.empty() ||
      !raw_corrections_caught_up() || !baseline_facts_reconciled())
    return std::nullopt;
  return snapshot;
}

std::optional<RiskLiabilitySnapshotV1>
DurableQuantityRiskLedgerV1::replay_liabilities_snapshot(
    const oms::DurableReservationLedger& oms,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<RiskCorrectionEvidenceV1>& corrections) const {
  if (runtime::HotPathIoScopeV1::active() ||
      !journal_cut_matches() || !manifest_.matches(registry_) ||
      !oms.healthy() || !oms.path_identity_matches()) return std::nullopt;
  const auto saved_position=journal_position();
  const auto oms_position=oms.journal_position();
  if (!saved_position || !oms_position) return std::nullopt;
  const int reader=::open(path_.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (reader<0) return std::nullopt;
  DurableQuantityRiskLedgerV1 replay(path_,manifest_,registry_,reader,
                                     corrections,sources,
                                     reconciliation_verifier_,
                                     recovery_admission_);
  if (!replay.healthy() || !replay.oms_consistent(oms) ||
      replay.journal_position()!=saved_position ||
      journal_position()!=saved_position ||
      oms.journal_position()!=oms_position) return std::nullopt;
  return replay.liabilities_snapshot();
}

} // namespace gtrader::risk
