#include <gtrader/ingress_fencing_sim/fenced_ingress_simulation_v1.hpp>

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace gtrader::ingress_fencing_sim {
namespace {
using Bytes=std::string;

std::mutex& adapter_operations() {
  static std::mutex mutex;
  return mutex;
}

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=0;i<width;++i) {
    bytes.push_back(static_cast<char>(value&0xffU));
    value>>=8;
  }
}

std::uint32_t crc32(std::string_view bytes) {
  std::uint32_t value=0xffffffffU;
  for (const auto c:bytes) {
    value^=static_cast<unsigned char>(c);
    for (int i=0;i<8;++i) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return ~value;
}

Bytes encode_binding(const runtime::SimulatedFenceSourceBindingV1& source) {
  Bytes bytes;
  put(bytes,source.scope.tenant_id,8);
  put(bytes,source.scope.producer_id,8);
  put(bytes,source.scope.partition_key,8);
  put(bytes,source.tenant_id,8);
  put(bytes,source.producer_id,8);
  put(bytes,source.partition_key,8);
  put(bytes,source.source_epoch,8);
  const auto path=source.wal_path.string();
  put(bytes,path.size(),2);
  bytes.append(path);
  put(bytes,source.wal_device,8);
  put(bytes,source.wal_inode,8);
  put(bytes,source.first_producer_sequence,8);
  return bytes;
}

Bytes encode_report(const runtime::SimulatedFenceSourceBindingV1& source,
                    const execution::TradeReportV1& report) {
  const auto binding=encode_binding(source);
  Bytes bytes;
  put(bytes,1,1);
  put(bytes,binding.size(),2);
  put(bytes,crc32(binding),4);
  const auto& envelope=report.envelope;
  put(bytes,envelope.event_id,8);
  put(bytes,envelope.tenant_id,8);
  put(bytes,envelope.partition_key,8);
  put(bytes,envelope.producer_id,8);
  put(bytes,envelope.producer_sequence,8);
  put(bytes,envelope.correlation_id,8);
  put(bytes,envelope.causation_id,8);
  put(bytes,envelope.schema_version,4);
  put(bytes,report.execution_id,8);
  put(bytes,report.order_id,8);
  put(bytes,report.order_revision,8);
  put(bytes,report.account_id,8);
  put(bytes,report.venue_session_id,8);
  put(bytes,report.venue_id,8);
  put(bytes,report.instrument_id,8);
  put(bytes,static_cast<std::uint8_t>(report.side),1);
  put(bytes,report.quantity_lots,8);
  put(bytes,static_cast<std::uint64_t>(report.price_ticks),8);
  return bytes;
}
} // namespace

FencedIngressSimulationV1::FencedIngressSimulationV1(
    runtime::SimulatedEpochFenceV1& authority,
    execution::ExecutionIngressJournal& journal,
    runtime::SimulatedFenceSourceBindingV1 source,
    std::function<void()> after_ingress_hook)
    :authority_(authority),journal_(journal),source_(std::move(source)),
     after_ingress_hook_(std::move(after_ingress_hook)) {}

bool FencedIngressSimulationV1::source_matches() const {
  if (!journal_.healthy() || !journal_.path_identity_matches() ||
      journal_.path()!=source_.wal_path ||
      !journal_.validated_wal_cut()) return false;
  const auto stream=journal_.stream();
  const auto identity=journal_.file_identity();
  return identity && stream.tenant_id==source_.tenant_id &&
      stream.producer_id==source_.producer_id &&
      stream.partition_key==source_.partition_key &&
      stream.epoch==source_.source_epoch &&
      identity->device==source_.wal_device &&
      identity->inode==source_.wal_inode;
}

std::optional<runtime::SimulatedFenceTokenV1>
FencedIngressSimulationV1::grant(std::uint64_t owner_id) {
  const std::lock_guard lock(adapter_operations());
  if (!available_ || !source_matches() || !authority_.bind_source(source_))
    return std::nullopt;
  return authority_.grant(owner_id);
}

runtime::SimulatedFenceSubmitV1 FencedIngressSimulationV1::commit(
    const runtime::SimulatedFenceTokenV1& token,
    const execution::TradeReportV1& report) {
  using Result=runtime::SimulatedFenceSubmitV1;
  const std::lock_guard lock(adapter_operations());
  const auto& event=report.envelope;
  if (!available_ || !source_matches() || !event.valid() ||
      event.tenant_id!=source_.tenant_id ||
      event.producer_id!=source_.producer_id ||
      event.partition_key!=source_.partition_key ||
      event.producer_sequence<source_.first_producer_sequence)
    return Result::Unavailable;
  const auto payload=encode_report(source_,report);
  if (payload.empty() || payload.size()>1024) return Result::Unavailable;
  std::optional<std::pair<std::uint64_t,std::uint32_t>> committed_cut;
  bool entered_ingress=false;
  const auto result=authority_.submit_durable(source_,token,event.producer_sequence,
      payload,[&] {
        if (!source_matches()) return false;
        if (journal_.durable_report_matches(report)) {
          committed_cut=journal_.validated_wal_cut();
          return committed_cut.has_value();
        }
        const auto last=journal_.last_durable_sequence();
        if (last==0 ? event.producer_sequence!=source_.first_producer_sequence :
            event.producer_sequence!=last+1) return false;
        entered_ingress=true;
        const auto committed=journal_.commit_durable(report);
        if (committed.ack!=execution::AckLevel::DurableCommitted ||
            (committed.status!=execution::IngressAppendStatus::DurableCommitted &&
             committed.status!=execution::IngressAppendStatus::Replay))
          return false;
        committed_cut=journal_.validated_wal_cut();
        return committed_cut.has_value() &&
            journal_.durable_report_matches(report) && source_matches();
      },after_ingress_hook_);
  if (result==Result::Fenced || result==Result::Conflict) return result;
  if (result==Result::Replay) {
    if (source_matches() && journal_.durable_report_matches(report))
      return Result::Replay;
    available_=false;
    return Result::Unavailable;
  }
  if (result==Result::Applied && committed_cut && source_matches() &&
      journal_.validated_wal_cut()==committed_cut &&
      journal_.durable_report_matches(report)) return Result::Applied;
  if (entered_ingress || result==Result::Applied || committed_cut)
    available_=false;
  return Result::Unavailable;
}

} // namespace gtrader::ingress_fencing_sim
