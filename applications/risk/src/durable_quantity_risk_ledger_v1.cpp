#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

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
constexpr std::uint32_t kMarker=0x434f4d54;
using Bytes=std::vector<std::uint8_t>;
using Fields=std::array<std::uint64_t,24>;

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
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t result=0xffffffffU;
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
  if (type<1 || type>5) return false;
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
auto report_key(const execution::TradeReportV1& report) {
  return std::tuple{report.envelope.tenant_id,report.venue_id,
                    report.venue_session_id,report.execution_id};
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
} // namespace

DurableQuantityRiskLedgerV1::DurableQuantityRiskLedgerV1(
    std::filesystem::path path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    RiskJournalOpenModeV1 mode)
    : path_(std::move(path)),manifest_(manifest),registry_(registry) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_ ||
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
DurableQuantityRiskLedgerV1::~DurableQuantityRiskLedgerV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableQuantityRiskLedgerV1::fail(RiskJournalStatusV1 status) noexcept {
  healthy_=false; status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
bool DurableQuantityRiskLedgerV1::path_identity_matches() const noexcept {
  return healthy_ && descriptor_>=0 && same_file(descriptor_,path_);
}
bool DurableQuantityRiskLedgerV1::ready_to_write() {
  if (path_identity_matches() && manifest_.matches(registry_)) return true;
  if (healthy_) fail(RiskJournalStatusV1::SourceUnavailable);
  return false;
}
void DurableQuantityRiskLedgerV1::recover(bool created) {
  auto sources=execution_flow::open_registered_sources(registry_);
  if (!sources || sources->size()!=manifest_.required().size() ||
      !manifest_.matches(registry_)) {
    fail(RiskJournalStatusV1::SourceUnavailable); return;
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 || info.st_size<0 ||
      info.st_size>static_cast<off_t>(kFrame*1000000)) {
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
  std::size_t at{};
  while (all.size()-at>=kFrame) {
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
    } else if (type==4 || type==5) {
      if (fields[8]!=1 || fields[16]<1 || fields[16]>2) {
        fail(RiskJournalStatusV1::Corrupt); return;
      }
      const auto report=decode_report(fields);
      const auto found=std::find_if(sources->begin(),sources->end(),
          [&](const auto& source) {
            if (!source || !same_stream(source->stream(),report,fields[19]))
              return false;
            const auto id=source->file_identity();
            return id && id->device==fields[20] && id->inode==fields[21];
          });
      if (found==sources->end()) {
        fail(RiskJournalStatusV1::SourceUnavailable); return;
      }
      if (type==4) {
        valid=ledger_.consume_fill(fields[0],report,**found)==
              ConsumeStatusV1::Applied &&
              fields[22]==static_cast<std::uint64_t>(ConsumeStatusV1::Applied);
      } else {
        auto preview=ledger_;
        const auto status=preview.consume_fill(fields[0],report,**found);
        const bool reused_command=std::any_of(fill_bindings_.begin(),
            fill_bindings_.end(),[&](const auto& entry) {
              return entry.second[2]==fields[2] &&
                     entry.second[23]==fields[23];
            });
        valid=fields[23] &&
              fields[22]==static_cast<std::uint64_t>(ConsumeStatusV1::Applied) &&
              (status==ConsumeStatusV1::Applied ||
               status==ConsumeStatusV1::Replay) && !reused_command &&
              fill_bindings_.emplace(report_key(report),fields).second;
      }
    }
    if (!valid) { fail(RiskJournalStatusV1::Corrupt); return; }
    at+=kFrame;
  }
  if (at<all.size()) {
    if (!at || ::ftruncate(descriptor_,static_cast<off_t>(at))!=0 ||
        ::fsync(descriptor_)!=0 || !same_file(descriptor_,path_)) {
      fail(RiskJournalStatusV1::Corrupt); return;
    }
  }
  if (!manifest_.matches(registry_) ||
      ::lseek(descriptor_,0,SEEK_END)<0 ||
      !same_file(descriptor_,path_)) {
    fail(RiskJournalStatusV1::SourceUnavailable); return;
  }
  healthy_=true; status_=RiskJournalStatusV1::Ready;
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
  return true;
}
bool DurableQuantityRiskLedgerV1::set_limit(
    QuantityRiskScopeV1 scope,std::uint64_t maximum) {
  if (!ready_to_write()) return false;
  if (!ledger_.set_limit(scope,maximum)) return false;
  Fields fields{};
  fields[0]=scope.tenant_id; fields[1]=scope.account_id;
  fields[2]=scope.instrument_id; fields[3]=maximum; fields[22]=1;
  return persist(1,fields);
}
AdmissionResultV1 DurableQuantityRiskLedgerV1::admit(
    std::uint64_t command_id,const contracts::ExecutionIntentV1& intent) {
  if (!ready_to_write())
    return {AdmissionStatusV1::DurabilityError,{}};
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
  return result;
}
bool DurableQuantityRiskLedgerV1::verifies(
    const AdmissionV1& admission,
    const contracts::ExecutionIntentV1& intent) const {
  return path_identity_matches() && manifest_.matches(registry_) &&
         ledger_.verifies(admission,intent);
}
bool DurableQuantityRiskLedgerV1::bind_route(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) {
  if (!ready_to_write() ||
      !ledger_.bind_route(token,order_id,order_revision,reservation_id))
    return false;
  Fields fields{};
  fields[0]=token; fields[1]=order_id; fields[2]=order_revision;
  fields[3]=reservation_id; fields[22]=1;
  return persist(3,fields);
}
bool DurableQuantityRiskLedgerV1::oms_consistent(
    const oms::DurableReservationLedger& oms) const {
  return path_identity_matches() && manifest_.matches(registry_) &&
         ledger_.oms_consistent(oms);
}
bool DurableQuantityRiskLedgerV1::route_matches(
    std::uint64_t token,std::uint64_t order_id,
    std::uint64_t order_revision,std::uint64_t reservation_id) const {
  return path_identity_matches() && manifest_.matches(registry_) &&
         ledger_.route_matches(token,order_id,order_revision,reservation_id);
}
std::optional<bool> DurableQuantityRiskLedgerV1::fill_match(
    std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
    std::uint64_t session,std::uint64_t execution_id,
    std::uint64_t lots) const {
  if (!path_identity_matches() || !manifest_.matches(registry_))
    return std::nullopt;
  return ledger_.fill_match(token,tenant,venue,session,execution_id,lots);
}
bool DurableQuantityRiskLedgerV1::register_fill(
    std::uint64_t token,std::uint64_t oms_command_id,
    const execution::TradeReportV1& report,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& ingress) {
  if (!ready_to_write() || !oms_command_id) return false;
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
  const auto status=preview.consume_fill(token,report,ingress);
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
      final_identity->inode!=identity->inode) {
    fail(RiskJournalStatusV1::SourceUnavailable); return false;
  }
  fill_bindings_.emplace(report_key(report),fields);
  return true;
}
std::optional<std::vector<PendingExternalFillV1>>
DurableQuantityRiskLedgerV1::discover_unreconciled(
    const oms::DurableReservationLedger& oms,
    const execution_flow::OpenedIngressSourcesV1& sources) const {
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      !oms.path_identity_matches() ||
      sources.size()!=manifest_.required().size()) return std::nullopt;
  const auto oms_cut=oms.journal_position();
  if (!oms_cut) return std::nullopt;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen;
  std::vector<std::uint64_t> cuts;
  cuts.reserve(sources.size());
  for (const auto& source : sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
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
    cuts.push_back(source->last_classified_sequence());
  }
  const auto bindings=ledger_.bound_admissions();
  std::vector<PendingExternalFillV1> pending;
  for (std::size_t i=0;i<sources.size();++i) {
    for (const auto& report : sources[i]->ledger().snapshot()) {
      const auto registered_fill=fill_bindings_.find(report_key(report));
      const BoundRiskAdmissionV1* matched=nullptr;
      for (const auto& binding : bindings) {
        const auto& intent=binding.admission.intent;
        if (report.envelope.tenant_id!=intent.tenant_id ||
            report.order_id!=binding.order_id ||
            report.order_revision!=binding.order_revision ||
            report.account_id!=intent.account_id ||
            report.venue_id!=intent.venue_id ||
            report.instrument_id!=intent.instrument_id ||
            report.side!=intent.side) continue;
        if (registered_fill!=fill_bindings_.end() &&
            registered_fill->second[0]!=binding.admission.token) continue;
        if (matched) return std::nullopt;
        matched=&binding;
      }
      if (!matched) {
        if (registered_fill!=fill_bindings_.end()) return std::nullopt;
        continue;
      }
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
        sources[i]->last_classified_sequence()!=cuts[i])
      return std::nullopt;
  if (!path_identity_matches() || !manifest_.matches(registry_) ||
      oms.journal_position()!=oms_cut) return std::nullopt;
  return pending;
}
ConsumeStatusV1 DurableQuantityRiskLedgerV1::consume_fill(
    std::uint64_t token,const execution::TradeReportV1& report,
    const execution::ExecutionIngressJournal& ingress) {
  if (!ready_to_write())
    return ConsumeStatusV1::DurabilityError;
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
  const auto result=ledger_.consume_fill(token,report,ingress);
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
  if (!persist(4,fields)) return ConsumeStatusV1::DurabilityError;
  const auto final_identity=ingress.file_identity();
  if (!final_identity || final_identity->device!=identity->device ||
      final_identity->inode!=identity->inode) {
    fail(RiskJournalStatusV1::SourceUnavailable);
    return ConsumeStatusV1::DurabilityError;
  }
  return result;
}
std::optional<std::uint64_t> DurableQuantityRiskLedgerV1::reserved_lots(
    QuantityRiskScopeV1 scope) const {
  if (!path_identity_matches() || !manifest_.matches(registry_))
    return std::nullopt;
  return ledger_.reserved_lots(scope);
}

} // namespace gtrader::risk
