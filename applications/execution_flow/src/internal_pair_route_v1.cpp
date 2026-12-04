#include <gtrader/execution_flow/internal_pair_route_v1.hpp>

#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {

std::uint32_t checksum(const std::uint8_t* data,std::size_t size) {
  std::uint32_t crc=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    crc^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(crc&1U);
      crc=(crc>>1U)^(0xedb88320U&mask);
    }
  }
  return ~crc;
}
std::uint32_t u32_at(const std::vector<std::uint8_t>& bytes,std::size_t at) {
  std::uint32_t value{};
  for (std::size_t i=0;i<4;++i) value=(value<<8)|bytes[at+i];
  return value;
}
std::vector<std::uint8_t> frame_of(const PairBindingV3& binding) {
  auto decision=binding;
  decision.route_file_device=0;
  decision.route_file_inode=0;
  decision.route_file_bytes=0;
  decision.route_file_crc32=0;
  auto bytes=pair_binding_v3_frame(decision);
  bytes[0]='G';bytes[1]='I';bytes[2]='R';bytes[3]='1';
  const auto crc=checksum(bytes.data(),bytes.size()-8);
  for (int i=0;i<4;++i)
    bytes[bytes.size()-8+i]=static_cast<std::uint8_t>(crc>>(24-8*i));
  return bytes;
}
bool valid_frame(const std::vector<std::uint8_t>& bytes) {
  return bytes.size()==frame_of(PairBindingV3{}).size() &&
      bytes[0]=='G' && bytes[1]=='I' && bytes[2]=='R' && bytes[3]=='1' &&
      u32_at(bytes,4)==bytes.size() && bytes[8]==0 && bytes[9]==3 &&
      bytes[10]==0 && bytes[11]==1 &&
      u32_at(bytes,bytes.size()-8)==checksum(bytes.data(),bytes.size()-8) &&
      u32_at(bytes,bytes.size()-4)==0x434f4d54U;
}
bool same_file(int descriptor,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return descriptor>=0 && ::fstat(descriptor,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 && S_ISREG(opened.st_mode) &&
      S_ISREG(named.st_mode) && opened.st_dev==named.st_dev &&
      opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path() :
      std::filesystem::path(".");
  const int descriptor=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (descriptor<0) return false;
  const bool okay=::fsync(descriptor)==0;
  ::close(descriptor);
  return okay;
}
bool write_all(int descriptor,const std::vector<std::uint8_t>& bytes) {
  std::size_t written{};
  while (written<bytes.size()) {
    const auto count=::write(descriptor,bytes.data()+written,bytes.size()-written);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    written+=static_cast<std::size_t>(count);
  }
  return true;
}
bool read_all(int descriptor,std::vector<std::uint8_t>& bytes) {
  std::size_t read{};
  while (read<bytes.size()) {
    const auto count=::pread(descriptor,bytes.data()+read,bytes.size()-read,
                             static_cast<off_t>(read));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    read+=static_cast<std::size_t>(count);
  }
  return true;
}
bool stream_matches(const execution::ExecutionIngressJournal& ingress,
    const runtime::EventIdentityV1& event,std::uint64_t epoch) {
  const auto stream=ingress.stream();
  return stream.tenant_id==event.tenant_id &&
      stream.producer_id==event.producer_id &&
      stream.partition_key==event.partition_key && stream.epoch==epoch &&
      ingress.validated_wal_cut().has_value();
}
bool sources_match(const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& buy,
    const execution::ExecutionIngressJournal& sell) {
  const auto registrations=registry.validated_registrations();
  if (!registrations) return false;
  for (const auto* ingress : {&buy,&sell}) {
    const auto identity=ingress->file_identity();
    if (!identity) return false;
    std::size_t matches{};
    for (const auto& source:*registrations) {
      const auto stream=ingress->stream();
      if (source.stream.tenant_id==stream.tenant_id &&
          source.stream.producer_id==stream.producer_id &&
          source.stream.partition_key==stream.partition_key &&
          source.stream.epoch==stream.epoch && source.path==ingress->path() &&
          source.device==identity->device && source.inode==identity->inode)
        ++matches;
    }
    if (matches!=1) return false;
  }
  return true;
}
bool preconditions(const PairBindingV3& binding,
    const oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& buy,
    const execution::ExecutionIngressJournal& sell,
    bool require_capacity) {
  const auto& scoped=binding.scoped;
  const auto& pair=scoped.pair;
  const auto& admitted=pair.admitted;
  const auto& proposal=admitted.proposal;
  if (!binding.route_decision_id || !oms.healthy() || !registry.healthy() ||
      !buy.healthy() || !sell.healthy() ||
      !stream_matches(buy,pair.buy_event,scoped.buy_epoch) ||
      !stream_matches(sell,pair.sell_event,scoped.sell_epoch) ||
      !sources_match(registry,buy,sell)) return false;
  if (require_capacity &&
      (buy.ledger().find(pair.buy_event) || sell.ledger().find(pair.sell_event) ||
       buy.unclassified_raw_report() || sell.unclassified_raw_report()))
    return false;
  if (require_capacity) {
    const auto cut=registry.capture_cut();
    if (!cut || cut->device!=binding.source_registry_device ||
        cut->inode!=binding.source_registry_inode ||
        cut->byte_size!=binding.source_registry_bytes ||
        cut->prefix_crc32!=binding.source_registry_crc32 ||
        cut->sources.size()!=binding.source_registry_count) return false;
  } else {
    const auto& current=registry.sources();
    if (binding.source_registry_count>current.size()) return false;
    SourceRegistryCutV1 cut;
    cut.device=binding.source_registry_device;
    cut.inode=binding.source_registry_inode;
    cut.byte_size=binding.source_registry_bytes;
    cut.prefix_crc32=binding.source_registry_crc32;
    cut.sources.assign(current.begin(),
        current.begin()+static_cast<std::ptrdiff_t>(binding.source_registry_count));
    if (!registry.verify_cut(cut,SourceCutMatchMode::Prefix)) return false;
  }
  const auto buy_hold=oms.snapshot_hold(proposal.tenant_id,
      admitted.buy_reservation_id);
  const auto sell_hold=oms.snapshot_hold(proposal.tenant_id,
      admitted.sell_reservation_id);
  return buy_hold && sell_hold &&
      buy_hold->route==oms::Route::Internal &&
      sell_hold->route==oms::Route::Internal &&
      buy_hold->order==admitted.buy_order_id &&
      sell_hold->order==admitted.sell_order_id &&
      buy_hold->revision==admitted.buy_revision &&
      sell_hold->revision==admitted.sell_revision &&
      buy_hold->peer==admitted.sell_reservation_id &&
      sell_hold->peer==admitted.buy_reservation_id &&
      (!require_capacity || (buy_hold->lots>=proposal.quantity_lots &&
                             sell_hold->lots>=proposal.quantity_lots));
}

} // namespace

std::filesystem::path internal_pair_route_path(
    const std::filesystem::path& directory,std::uint64_t tenant_id,
    std::uint64_t route_decision_id) {
  return directory / ("route-" + std::to_string(tenant_id) + "-" +
      std::to_string(route_decision_id) + ".gir");
}

DurableInternalPairRouteV1::DurableInternalPairRouteV1(
    std::filesystem::path path,InternalPairRouteOpenModeV1 mode,
    std::function<int(int)> sync)
    :path_(std::move(path)),owner_pid_(static_cast<int>(::getpid())),
     sync_(std::move(sync)) {
  if (!sync_) sync_=[](int descriptor) { return ::fsync(descriptor); };
  recover(mode);
}
DurableInternalPairRouteV1::~DurableInternalPairRouteV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
void DurableInternalPairRouteV1::fail(InternalPairRouteStatusV1 status) noexcept {
  status_=status;
  if (descriptor_>=0) { ::close(descriptor_); descriptor_=-1; }
}
bool DurableInternalPairRouteV1::path_identity_matches() const noexcept {
  return owner_pid_==static_cast<int>(::getpid()) &&
      same_file(descriptor_,path_);
}
std::optional<InternalPairRouteCutV1>
DurableInternalPairRouteV1::capture_cut() const {
  if (!healthy() || accepted_.empty()) return std::nullopt;
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0 ||
      info.st_size!=static_cast<off_t>(accepted_.size())) return std::nullopt;
  std::vector<std::uint8_t> retained(accepted_.size());
  if (!read_all(descriptor_,retained) || retained!=accepted_ ||
      !path_identity_matches()) return std::nullopt;
  return InternalPairRouteCutV1{static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(retained.size()),
      checksum(retained.data(),retained.size())};
}
void DurableInternalPairRouteV1::recover(InternalPairRouteOpenModeV1 mode) {
  descriptor_=::open(path_.c_str(),O_RDWR|O_APPEND|O_CLOEXEC|O_NOFOLLOW|
      (mode==InternalPairRouteOpenModeV1::CreateIfMissing ? O_CREAT : 0),
      S_IRUSR|S_IWUSR);
  if (descriptor_<0) {
    fail(errno==ENOENT ? InternalPairRouteStatusV1::Missing :
         InternalPairRouteStatusV1::IoError);
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    fail(errno==EWOULDBLOCK ? InternalPairRouteStatusV1::WriterBusy :
         InternalPairRouteStatusV1::IoError);
    return;
  }
  struct stat info{};
  if (!same_file(descriptor_,path_) || !sync_parent(path_) ||
      ::fstat(descriptor_,&info)!=0 || info.st_size<0) {
    fail(InternalPairRouteStatusV1::IoError);return;
  }
  const auto size=static_cast<std::size_t>(info.st_size);
  const auto full=frame_of(PairBindingV3{}).size();
  if (size>full) { fail(InternalPairRouteStatusV1::Corrupt);return; }
  if (size>0 && size<full) {
    if (::ftruncate(descriptor_,0)!=0 || sync_(descriptor_)!=0 ||
        !same_file(descriptor_,path_)) {
      fail(InternalPairRouteStatusV1::IoError);return;
    }
  } else if (size==full) {
    accepted_.resize(full);
    if (!read_all(descriptor_,accepted_) || !valid_frame(accepted_)) {
      fail(InternalPairRouteStatusV1::Corrupt);return;
    }
    if (sync_(descriptor_)!=0 || !same_file(descriptor_,path_)) {
      fail(InternalPairRouteStatusV1::IoError);return;
    }
  }
  status_=InternalPairRouteStatusV1::Ready;
}
bool DurableInternalPairRouteV1::accept(const PairBindingV3& binding,
    const oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& buy,
    const execution::ExecutionIngressJournal& sell) {
  if (!healthy()) return false;
  const auto expected=frame_of(binding);
  if (!accepted_.empty()) return accepted_==expected &&
      capture_cut().has_value() &&
      preconditions(binding,oms,registry,buy,sell,false);
  if (!preconditions(binding,oms,registry,buy,sell,true)) return false;
  if (!write_all(descriptor_,expected) || sync_(descriptor_)!=0 ||
      !same_file(descriptor_,path_) || !sync_parent(path_)) {
    fail(InternalPairRouteStatusV1::IoError);return false;
  }
  accepted_=expected;
  return capture_cut().has_value();
}
bool DurableInternalPairRouteV1::verifies(const PairBindingV3& binding,
    const oms::DurableReservationLedger& oms,
    const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& buy,
    const execution::ExecutionIngressJournal& sell) const {
  if (!healthy() || accepted_.empty() ||
      accepted_!=frame_of(binding) ||
      !preconditions(binding,oms,registry,buy,sell,false)) return false;
  const auto cut=capture_cut();
  return cut && binding.route_file_device==cut->device &&
      binding.route_file_inode==cut->inode &&
      binding.route_file_bytes==cut->byte_size &&
      binding.route_file_crc32==cut->prefix_crc32;
}
bool DurableInternalPairRouteV1::verifies_report(
    const PairBindingV3& binding,const execution::TradeReportV1& report,
    bool buy_leg) const noexcept {
  const auto& pair=binding.scoped.pair;
  const auto& admitted=pair.admitted;
  const auto& proposal=admitted.proposal;
  const auto expected=buy_leg ? pair.buy_event : pair.sell_event;
  return runtime::identity_of(report.envelope)==expected &&
      report.envelope.tenant_id==proposal.tenant_id &&
      report.envelope.causation_id==binding.route_decision_id &&
      report.order_id==(buy_leg ? admitted.buy_order_id : admitted.sell_order_id) &&
      report.order_revision==(buy_leg ? admitted.buy_revision : admitted.sell_revision) &&
      report.account_id==(buy_leg ? proposal.buy_account_id : proposal.sell_account_id) &&
      report.venue_id==proposal.venue_id &&
      report.instrument_id==proposal.instrument_id &&
      report.side==(buy_leg ? contracts::Side::Buy : contracts::Side::Sell) &&
      report.quantity_lots>0 &&
      report.quantity_lots<=proposal.quantity_lots &&
      report.price_ticks==proposal.reference_price_ticks;
}

} // namespace gtrader::execution_flow
