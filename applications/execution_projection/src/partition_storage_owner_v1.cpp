#include <gtrader/runtime/journal_image_compare_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/execution_projection/partition_storage_owner_v1.hpp>
#include <gtrader/execution_projection/grc2_route_outbox_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::execution_projection {
namespace {
std::optional<trading_sim::Grc2FillReportImageV1> encode_fill_report(
    const execution::TradeReportV1& report,std::uint64_t epoch) noexcept {
  static_assert(trading_sim::Grc2FillReportImageV1{}.size()==
      runtime::kRuntimeMessageHeaderSizeV1+execution::kTradeReportMessagePayloadSizeV1);
  std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
  const auto message=execution::encode_trade_report_message_v1(report,epoch,payload);
  if (!message) return std::nullopt;
  trading_sim::Grc2FillReportImageV1 bytes{};
  const auto encoded=runtime::encode_runtime_message_v1(*message,bytes);
  return encoded.status==runtime::MessageWireStatusV1::Ok && encoded.size==bytes.size()
      ? std::optional{bytes} : std::nullopt;
}

std::optional<execution::TradeReportV1> decode_fill_report(
    const trading_sim::Grc2FillReportImageV1& bytes,
    const trading_sim::Grc2FillIntentV1& intent,
    const execution::IngressStreamV1& stream) noexcept {
  const auto decoded=runtime::decode_runtime_message_v1(bytes);
  if (decoded.status!=runtime::MessageWireStatusV1::Ok) return std::nullopt;
  const auto report=execution::decode_trade_report_message_v1(decoded.message);
  if (!report || report->source_epoch!=stream.epoch) return std::nullopt;
  const auto& event=report->report.envelope;
  if (event.tenant_id!=stream.tenant_id || event.producer_id!=stream.producer_id ||
      event.partition_key!=stream.partition_key || event.event_id!=intent.event_id ||
      event.producer_sequence!=intent.sequence ||
      encode_fill_report(report->report,stream.epoch)!=bytes) return std::nullopt;
  return report->report;
}

struct FdGuard {
  int fd{-1};
  ~FdGuard() { if (fd>=0) ::close(fd); }
};
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) noexcept {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
      std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool same_file(int fd,const std::filesystem::path& path,
               struct stat& opened) noexcept {
  struct stat named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool same_times(const struct stat& a,const struct stat& b) noexcept {
#ifdef __APPLE__
  return a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
  return a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool path_matches_stamp(const std::filesystem::path& path,
                        const struct stat& expected) noexcept {
  struct stat current{};
  if (::lstat(path.c_str(),&current)!=0)
    return expected.st_mode==0 && errno==ENOENT;
  return S_ISREG(current.st_mode) && expected.st_mode!=0 &&
      expected.st_dev==current.st_dev && expected.st_ino==current.st_ino &&
      expected.st_size==current.st_size && same_times(expected,current);
}
// Compare a supervisor-approved image before consuming a permit and again
// after recovery. The normal WAL verifier independently checks its semantics.
bool approved_route_witness(const PartitionRouteContinuationV1& route) noexcept {
  if (!route.manifest || !route.manifest->witness || !route.start_permit) return false;
  const auto& witness=*route.manifest->witness;
  const auto& approved=route.start_permit->approved_witness;
  const FdGuard file{::open(witness.path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
  struct stat before{},after{};
  std::array<std::uint8_t,232> current{};
  return file.fd>=0 && ::fstat(file.fd,&before)==0 &&
         S_ISREG(before.st_mode) && before.st_nlink==1 &&
         static_cast<std::uint64_t>(before.st_dev)==witness.file.device &&
         before.st_ino==witness.file.inode && before.st_size==static_cast<off_t>(current.size()) &&
         ::pread(file.fd,current.data(),current.size(),0)==static_cast<ssize_t>(current.size()) &&
         current==approved && ::fstat(file.fd,&after)==0 && same_times(before,after) &&
         after.st_nlink==1 && path_matches_stamp(witness.path,before);
}

// Consume before any recovery or publication. A crash cannot reopen the
// permit by losing the in-memory fault bit. This does not attest media health.
bool consume_route_permit(const PartitionRouteContinuationV1& route) {
  if (!route.storage_fault || !route.start_permit || !route.manifest ||
      !route.manifest->witness) return false;
  const auto& permit=*route.start_permit;
  const auto& manifest=*route.manifest;
  const auto& witness=*manifest.witness;
  const auto parent=permit.path.parent_path();
  const auto name=permit.path.filename();
  if (!permit.serial || !permit.file.inode || !permit.path.is_absolute() ||
      permit.path.lexically_normal()!=permit.path ||
      permit.path.native().find(char{})!=std::string::npos ||
      parent==manifest.path.parent_path() || parent==witness.path.parent_path()) return false;
  const FdGuard directory{::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC)};
  if (directory.fd<0) return false;
  const FdGuard file{::openat(directory.fd,name.c_str(),
      O_RDWR|O_APPEND|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC)};
  if (file.fd<0 || ::flock(file.fd,LOCK_EX|LOCK_NB)!=0) return false;
  // Fixed supervisor record followed by a single consumption byte.
  std::array<unsigned char,49> expected{'G','2','S','T','A','R','T','1'};
  std::size_t cursor=8;
  for (auto value:{manifest.file.device,manifest.file.inode,witness.file.device,
                   witness.file.inode,permit.serial})
    for (int shift=56;shift>=0;shift-=8)
      expected[cursor++]=static_cast<unsigned char>(value>>shift);
  expected.back()=1;
  const auto matches=[&](std::size_t length) {
    const auto pinned=[&](const struct stat& s) {
      return S_ISREG(s.st_mode) && s.st_nlink==1 &&
             static_cast<std::uint64_t>(s.st_dev)==permit.file.device &&
             s.st_ino==permit.file.inode && s.st_size==static_cast<off_t>(length);
    };
    struct stat opened{},named{};
    decltype(expected) bytes{};
    return ::fstat(file.fd,&opened)==0 && pinned(opened) &&
           ::pread(file.fd,bytes.data(),length,0)==static_cast<ssize_t>(length) &&
           std::equal(bytes.begin(),bytes.begin()+length,expected.begin()) &&
           ::lstat(permit.path.c_str(),&named)==0 && pinned(named);
  };
  return matches(cursor) && approved_route_witness(route) &&
         ::write(file.fd,&expected.back(),1)==1 &&
         ::fsync(file.fd)==0 && ::fsync(directory.fd)==0 && matches(expected.size());
}

bool read_all(int fd,trading_sim::Grc1FrameV1& frame,
              std::uint64_t offset) noexcept {
  for (std::size_t at=0;at<frame.size();) {
    const auto count=::pread(fd,frame.data()+at,frame.size()-at,
                             static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    at+=static_cast<std::size_t>(count);
  }
  return true;
}
std::uint32_t crc_update(std::uint32_t running,
    const trading_sim::Grc1FrameV1& frame) noexcept {
  for (const auto byte:frame) {
    running^=byte;
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^((running&1U)?0xedb88320U:0U);
  }
  return running;
}
bool predecessor_matches(int fd,const std::filesystem::path& path,
                         const trading_sim::Grc2JournalBindingV1& b)
    noexcept {
  const auto& cut=b.predecessor;
  struct stat before{},after{};
  if (!same_file(fd,path,before) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=cut.file.device ||
      static_cast<std::uint64_t>(before.st_ino)!=cut.file.inode ||
      static_cast<std::uint64_t>(before.st_size)!=cut.byte_size ||
      cut.byte_size!=cut.sequence*trading_sim::Grc1FrameV1{}.size())
    return false;
  const trading_sim::Grc1IdentityV1 identity{
      b.identity.partition,b.identity.epoch,b.identity.preload_fingerprint};
  std::uint32_t running=0xffffffffU;
  for (std::uint64_t sequence=1;sequence<=cut.sequence;++sequence) {
    trading_sim::Grc1FrameV1 frame{};
    if (!read_all(fd,frame,(sequence-1)*frame.size()) ||
        !trading_sim::decode_grc1(frame,identity,sequence)) return false;
    running=crc_update(running,frame);
  }
  return (cut.sequence ? ~running==cut.prefix_crc32 :
                         cut.prefix_crc32==0) &&
      same_file(fd,path,after) && before.st_size==after.st_size &&
      same_times(before,after);
}
bool source_authority_matches(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const trading_sim::Grc2JournalBindingV1& b,
    const std::filesystem::path& ingress_path) {
  if (!manifest.healthy() || !registry.healthy() ||
      !registry.path_identity_matches() ||
      manifest.required().size()!=1 || registry.sources().size()!=1 ||
      !manifest.matches(registry)) return false;
  const auto cut=registry.capture_cut();
  const auto mf=manifest.file_identity();
  const auto& source=b.source_authority;
  const auto& registered=registry.sources().front();
  const auto& genesis=b.ingress_genesis;
  return cut && cut->version==1 &&
      registry.verify_cut(*cut,execution_flow::SourceCutMatchMode::Exact) &&
      source.manifest_generation==manifest.generation() &&
      source.manifest_device==mf.first &&
      source.manifest_inode==mf.second &&
      source.manifest_checksum==manifest.checksum() &&
      source.manifest_path_hash==
          trading_sim::grc2_path_hash_v1(manifest.path()) &&
      source.registry_device==cut->device &&
      source.registry_inode==cut->inode &&
      source.registry_byte_size==cut->byte_size &&
      source.registry_prefix_crc32==cut->prefix_crc32 &&
      source.registry_path_hash==
          trading_sim::grc2_path_hash_v1(registry.path()) &&
      same_stream(genesis.stream,registered.stream) &&
      same_stream(genesis.stream,manifest.required().front()) &&
      registered.path==ingress_path &&
      registered.device==genesis.file.device &&
      registered.inode==genesis.file.inode &&
      manifest.matches(registry);
}
enum class SourceCutState : std::uint8_t {
  Exact,Stale,Unavailable
};
SourceCutState source_cut_state(
    const execution::ExecutionIngressJournal& journal,
    const trading_sim::Grc2IngressCutV1& cut,
    const trading_sim::Grc2IngressCutV1& genesis) {
  const auto file=journal.file_identity();
  if (!journal.healthy() || !file ||
      !same_stream(cut.stream,genesis.stream) ||
      cut.file.device!=genesis.file.device ||
      cut.file.inode!=genesis.file.inode ||
      file->device!=cut.file.device || file->inode!=cut.file.inode)
    return SourceCutState::Unavailable;
  if (!cut.sequence) {
    const auto wal=journal.validated_wal_cut();
    if (!wal || cut.byte_size || cut.prefix_crc32)
      return SourceCutState::Unavailable;
    if (journal.validated_empty_source_cut())
      return SourceCutState::Exact;
    return journal.validated_complete_prefix_cut() ?
        SourceCutState::Stale:SourceCutState::Unavailable;
  }
  const auto original=cut;
  const auto actual=journal.validated_head_for_prefix(
      {cut.sequence,cut.byte_size,cut.prefix_crc32});
  if (!actual || cut!=original) return SourceCutState::Unavailable;
  return actual->sequence==cut.sequence ?
      SourceCutState::Exact:SourceCutState::Stale;
}
bool valid_capacity(std::size_t value) noexcept {
  return value>=1 && value<=65536;
}
execution::AsyncIngressCompletionV1 recovered_completion(
    const execution::RecoveredIngressEventV1& event,
    const execution::AsyncIngressSourceCutV1& cut) noexcept {
  execution::AsyncIngressCompletionV1 completion{};
  completion.report=event.report;
  completion.economic=event.economic;
  completion.cancel=event.cancel;
  completion.cut=cut;
  completion.status=event.cancel ?
      execution::AsyncIngressCompletionStatusV1::CancelConverged :
      event.economic ?
      execution::AsyncIngressCompletionStatusV1::BusinessApplied :
      execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic;
  completion.result={
      event.cancel ? execution::IngressAppendStatus::DurableCommitted :
      event.economic ? execution::IngressAppendStatus::BusinessApplied :
                       execution::IngressAppendStatus::ClassifiedNonEconomic,
      execution::AckLevel::BusinessApplied,
      (event.cancel || event.economic) ? execution::AppendStatus::Added :
                       execution::AppendStatus::Invalid};
  return completion;
}
bool valid_route_control_path(const PartitionStorageConfigV1& config,
                              const std::filesystem::path& path) {
  const auto& route=*config.route;
  const std::array reserved{config.ingress_path,config.grc1_path,config.grc2_path,
      config.anchor_path,trading_sim::grc2_source_witness_path_v1(config.grc1_path),
      route.gro2_path,route.decision_path,route.reference_path};
  return path.is_absolute() && path.lexically_normal()==path &&
         !path.filename().empty() &&
         std::find(reserved.begin(),reserved.end(),path)==reserved.end();
}

bool separate_continuation_authority(const PartitionRouteContinuationV1& retained,
    const std::filesystem::path& source_manifest,const std::filesystem::path& registry) {
  const auto separate=[&](const std::filesystem::path& path) {
    return path!=source_manifest && path!=registry;
  };
  if (retained.start_permit && !separate(retained.start_permit->path)) return false;
  return retained.manifest ? separate(retained.manifest->path) &&
                             separate(retained.manifest->initial.path) &&
                             (!retained.manifest->witness ||
                              separate(retained.manifest->witness->path)) :
                             separate(retained.store.path);
}

bool valid_paths(const PartitionStorageConfigV1& config) {
  const std::array paths{config.ingress_path,config.grc1_path,
                         config.grc2_path,config.anchor_path,
                         trading_sim::grc2_source_witness_path_v1(
                             config.grc1_path)};
  for (const auto& path:paths)
    if (!path.is_absolute() || path.lexically_normal()!=path ||
        path.filename().empty()) return false;
  for (std::size_t i=0;i<paths.size();++i)
    for (std::size_t j=i+1;j<paths.size();++j)
      if (paths[i]==paths[j]) return false;
  if (config.route) {
    const std::array route_paths{config.route->gro2_path,
                                 config.route->decision_path,
                                 config.route->reference_path};
    for (std::size_t i=0;i<route_paths.size();++i) {
      const auto& route_path=route_paths[i];
      if (!route_path.is_absolute() ||
          route_path.lexically_normal()!=route_path ||
          route_path.filename().empty()) return false;
      for (const auto& path:paths)
        if (route_path==path) return false;
      for (std::size_t j=i+1;j<route_paths.size();++j)
        if (route_path==route_paths[j]) return false;
    }
    if (const auto& retained=config.route->continuation) {
      if (config.mode!=PartitionStorageOpenModeV1::RecoverExisting ||
          retained->retirement.snapshot.source_path!=config.route->gro2_path)
        return false;
      const auto& snapshot=retained->retirement.snapshot;
      const auto& required=snapshot.witness_path;
      // The pinned receipt and genesis must agree before starting any
      // worker. A quorum-bound root has no local-only writer, even if
      // the caller cleared the process option. A witness alone is local.
      const bool quorum=snapshot.quorum!=ems::Gro2QuorumConfigV1{};
      const bool pinned=retained->manifest && retained->manifest->quorum_genesis;
      if (quorum!=pinned || (quorum && (!retained->process_backend ||
          !snapshot.quorum.cluster_id))) return false;
      // A process may own a witnessed packed writer only. The live proof
      // and correction protocols and raw descriptor hooks are local-only.
      if (retained->process_backend &&
          (required.empty() || !retained->retirement.snapshot.archive.packed_bytes ||
           config.route->live_candidate_bytes || config.hooks.route_write ||
           config.make_recovered_correction_verifier ||
           config.make_recovered_evidence_verifiers)) return false;
      if (!required.empty() && (!retained->manifest || !retained->manifest->witness ||
          retained->manifest->witness->path!=required)) return false;
      const bool local_witness=!required.empty() && !retained->process_backend;
      const bool reserved_writer=pinned && snapshot.quorum.reserved_append &&
          !snapshot.quorum.archive_window_ms && retained->parallel_history;
      if (retained->defer_baseline_refresh && !local_witness && !reserved_writer) return false;
      const bool full_quorum=quorum && !snapshot.quorum.archive_window_ms;
      if (retained->parallel_history && ((!local_witness && !full_quorum) || !retained->manifest ||
          !retained->manifest->initial.witnessed_tip || !snapshot.archive.packed_bytes))
        return false;
      if (local_witness!=retained->start_permit.has_value() ||
          (local_witness && (!retained->storage_fault ||
           !valid_route_control_path(config,retained->start_permit->path)))) return false;
      if (const auto& manifest=retained->manifest) {
        if (!retained->store.path.empty() || !retained->sealed.empty() ||
            manifest->initial.path==manifest->path ||
            (manifest->witness && (manifest->witness->path==manifest->path ||
                                   manifest->witness->path==manifest->initial.path)) ||
            !valid_route_control_path(config,manifest->path) ||
            !valid_route_control_path(config,manifest->initial.path) ||
            (manifest->witness && !valid_route_control_path(config,manifest->witness->path)))
          return false;
      } else if (!valid_route_control_path(config,retained->store.path)) {
        return false;
      }
    }
  }
  return true;
}
}

AsyncPartitionStorageOwnerV1::AsyncPartitionStorageOwnerV1(
    PartitionStorageConfigV1 config,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::DurableSourceManifestV1& manifest)
    :config_(std::move(config)),registry_(registry),manifest_(manifest),
     valid_(valid_paths(config_) &&
            trading_sim::valid_grc2_journal_binding(config_.binding) &&
            (!config_.make_recovered_cancel_verifier ||
             !config_.verify_recovered_cancel) &&
            (!config_.make_recovered_evidence_verifiers ||
             (!config_.make_recovered_cancel_verifier &&
              !config_.verify_recovered_cancel &&
              !config_.make_recovered_correction_verifier &&
              config_.mode==PartitionStorageOpenModeV1::RecoverExisting)) &&
            valid_capacity(config_.request_capacity) &&
            valid_capacity(config_.completion_capacity) &&
            valid_capacity(config_.recovery_capacity) &&
            (!config_.route ||
             (config_.route->gateway_queue &&
              (!config_.route->approved_rollout || config_.route->live_candidate_bytes) &&
              (!config_.route->recovered_history ||
               config_.route->live_candidate_bytes) &&
              (!config_.route->live_candidate_bytes ||
               config_.mode!=PartitionStorageOpenModeV1::RecoverExisting ||
               config_.route->recovered_history) &&
              (!config_.route->recovered_history ||
               config_.route->recovered_history->matches_active_rollout(
                   config_.route->approved_rollout ? &*config_.route->approved_rollout :
                                                     nullptr)) &&
              config_.route->reference_cut.evidence().path==
                  config_.route->reference_path &&
              config_.route->gro2_path!=manifest_.path() &&
              config_.route->gro2_path!=registry_.path() &&
              config_.route->decision_path!=manifest_.path() &&
              config_.route->decision_path!=registry_.path() &&
              config_.route->reference_path!=manifest_.path() &&
              config_.route->reference_path!=registry_.path() &&
              (!config_.route->continuation ||
               separate_continuation_authority(*config_.route->continuation,
                                               manifest_.path(),registry_.path()))))) {
  if (!valid_) return;
  requests_.resize(config_.request_capacity);
  completions_.resize(config_.completion_capacity);
  recovered_ingress_.reserve(config_.recovery_capacity);
  recovered_source_cuts_.reserve(config_.recovery_capacity);
  recovered_resolved_.reserve(config_.recovery_capacity);
  recovered_cancel_resolved_.reserve(config_.recovery_capacity);
  recovered_correction_resolved_.reserve(config_.recovery_capacity);
  recovered_grc2_.reserve(config_.recovery_capacity);
  unresolved_.reserve(config_.request_capacity+
                      config_.completion_capacity+1);
}

AsyncPartitionStorageOwnerV1::~AsyncPartitionStorageOwnerV1() { stop(); }

PartitionStorageStartStatusV1 AsyncPartitionStorageOwnerV1::start() noexcept {
  if (!valid_) return PartitionStorageStartStatusV1::InvalidConfig;
  if (storage_fault() && storage_fault()->failed())
    return PartitionStorageStartStatusV1::SourceUnavailable;
  if (ever_started_ || submit_state_.load(std::memory_order_acquire)&1U)
    return PartitionStorageStartStatusV1::AlreadyStarted;
  ever_started_=true;
  start_thread_=std::this_thread::get_id();
  try {
    worker_=std::thread([this] { run(); });
  } catch (...) {
    return PartitionStorageStartStatusV1::ThreadError;
  }
  while (!startup_done_.load(std::memory_order_acquire))
    std::this_thread::yield();
  const auto status=start_status_.load(std::memory_order_acquire);
  if ((status==PartitionStorageStartStatusV1::Ready ||
       status==PartitionStorageStartStatusV1::RecoveryRequired) && faulted()) {
    stop();
    return PartitionStorageStartStatusV1::SourceUnavailable;
  }
  if (status!=PartitionStorageStartStatusV1::Ready &&
      status!=PartitionStorageStartStatusV1::RecoveryRequired) stop();
  return status;
}

bool AsyncPartitionStorageOwnerV1::bind_owner() noexcept {
  if (!valid_ || owner_bound_ || faulted() ||
      start_status_.load(std::memory_order_acquire)!=
          PartitionStorageStartStatusV1::Ready ||
      !ready_.load(std::memory_order_acquire)) return false;
  owner_=std::this_thread::get_id();
  owner_bound_=true;
  return true;
}

std::function<bool()> AsyncPartitionStorageOwnerV1::capture_legacy_route_file(
    const std::filesystem::path& path) {
  struct stat expected{};
  if (::lstat(path.c_str(),&expected)!=0 || !S_ISREG(expected.st_mode))
    return {};
  return [path,expected] {
    struct stat current{};
    return ::lstat(path.c_str(),&current)==0 && S_ISREG(current.st_mode) &&
        expected.st_dev==current.st_dev && expected.st_ino==current.st_ino &&
        expected.st_size==current.st_size && same_times(expected,current);
  };
}

bool AsyncPartitionStorageOwnerV1::activate_recovered(
    const trading_sim::Grc2IngressCutV1& final_cut,bool capture_settlement) noexcept {
  if (faulted() || start_thread_!=std::this_thread::get_id() ||
      start_status_.load(std::memory_order_acquire)!=
          PartitionStorageStartStatusV1::RecoveryRequired ||
      recovery_activation_requested_.load(std::memory_order_acquire) ||
      stop_requested_.load(std::memory_order_acquire)) return false;
  recovery_activation_cut_=final_cut;
  recovery_capture_settlement_=capture_settlement;
  recovery_activation_requested_.store(true,std::memory_order_release);
  while (!ready_.load(std::memory_order_acquire) &&
         !faulted() &&
         !stop_requested_.load(std::memory_order_acquire))
    std::this_thread::yield();
  return ready_.load(std::memory_order_acquire) && !faulted();
}

PartitionStorageSubmitStatusV1 AsyncPartitionStorageOwnerV1::enqueue(
    Request request,const TrustedCandidate* live_candidate) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return PartitionStorageSubmitStatusV1::WrongThread;
  std::uint32_t state=submit_state_.load(std::memory_order_acquire);
  for (;;) {
    if (state&1U) return PartitionStorageSubmitStatusV1::NotReady;
    if (submit_state_.compare_exchange_weak(state,state+2U,
            std::memory_order_acq_rel)) break;
  }
  const auto finish=[&](PartitionStorageSubmitStatusV1 result) noexcept {
    submit_state_.fetch_sub(2U,std::memory_order_release);
    return result;
  };
  if (handoff_pending_) return finish(PartitionStorageSubmitStatusV1::Backpressure);
  const bool route_request=
      request.kind==PartitionStorageRequestKindV1::RouteReady ||
      request.kind==PartitionStorageRequestKindV1::RouteClaim;
  if (request.kind==PartitionStorageRequestKindV1::RouteReady && config_.route) {
    const auto budget=config_.route->live_candidate_bytes;
    const auto bytes=live_candidate ? live_candidate->prefix_size() : 0;
    const bool promoted=request.promoted_candidate.has_value();
    const bool common=request.common_candidate.has_value();
    if ((promoted && common) ||
        (request.fenced_common_candidate &&
         (promoted || common || live_candidate)) ||
        (request.raw_candidate.has_value()!=(promoted || common)))
      return finish(PartitionStorageSubmitStatusV1::Invalid);
    if (request.fenced_common_candidate) {
      const auto& wiring=*config_.route;
      if (!request.route_permit || !budget ||
          request.candidate_index==std::numeric_limits<std::size_t>::max() ||
          !wiring.recovered_history || wiring.common_path.empty() ||
          wiring.common_fence_path.empty() ||
          wiring.common_approval_paths.empty() ||
          wiring.common_module_path.empty() || wiring.common_helper_path.empty())
        return finish(PartitionStorageSubmitStatusV1::Invalid);
    } else if (promoted) {
      const auto& wiring=*config_.route;
      if (live_candidate || !request.route_permit ||
          request.candidate_index==std::numeric_limits<std::size_t>::max() ||
          !request.promoted_candidate ||
          !request.raw_candidate || !budget ||
          wiring.promotion_path.empty() || !wiring.promotion_binding ||
          !request.promoted_candidate->matches_candidate(
              request.candidate_index+1,
              request.route_permit->ack().record.command.intent) ||
          !request.promoted_candidate->prefix_size() ||
          !request.raw_candidate->prefix_size() ||
          request.promoted_candidate->prefix_size()>budget ||
          request.raw_candidate->prefix_size()>
              budget-request.promoted_candidate->prefix_size())
        return finish(PartitionStorageSubmitStatusV1::Invalid);
    } else if (common) {
      const auto& wiring=*config_.route;
      if (live_candidate || !request.route_permit ||
          request.candidate_index==std::numeric_limits<std::size_t>::max() ||
          !budget || wiring.common_path.empty() ||
          !wiring.common_binding || wiring.common_approval_paths.empty() ||
          wiring.common_module_path.empty() || wiring.common_helper_path.empty() ||
          !request.common_candidate->matches_candidate(
              request.candidate_index+1,
              request.route_permit->ack().record.command.intent) ||
          !request.common_candidate->prefix_size() ||
          !request.raw_candidate->prefix_size() ||
          request.common_candidate->prefix_size()>budget ||
          request.raw_candidate->prefix_size()>
              budget-request.common_candidate->prefix_size())
        return finish(PartitionStorageSubmitStatusV1::Invalid);
    } else if ((budget!=0)!=(live_candidate!=nullptr) ||
               (budget && (!bytes || bytes>budget))) {
      return finish(PartitionStorageSubmitStatusV1::Invalid);
    }
  }
  if (!request.id ||
      (request.kind==PartitionStorageRequestKindV1::CausalCommand ?
          !trading_sim::encode_grc2(request.causal) :
       route_request ?
          (!config_.route || !request.route_permit ||
           !request.expected_session) :
          (!request.report.envelope.valid() ||
           request.report.envelope.tenant_id!=
               config_.binding.ingress_genesis.stream.tenant_id ||
           request.report.envelope.producer_id!=
               config_.binding.ingress_genesis.stream.producer_id ||
           request.report.envelope.partition_key!=
               config_.binding.ingress_genesis.stream.partition_key)))
    return finish(PartitionStorageSubmitStatusV1::Invalid);
  if (request.kind==PartitionStorageRequestKindV1::CausalCommand &&
      causal_pending_)
    return finish(PartitionStorageSubmitStatusV1::Backpressure);
  if (!ready_.load(std::memory_order_acquire) ||
      stop_requested_.load(std::memory_order_acquire) || faulted())
    return finish(PartitionStorageSubmitStatusV1::NotReady);
  if (rollout_history_only_ &&
      (route_request || request.kind==PartitionStorageRequestKindV1::CausalCommand))
    return finish(PartitionStorageSubmitStatusV1::NotReady);
  const auto tail=request_tail_.load(std::memory_order_relaxed);
  const auto head=request_head_.load(std::memory_order_acquire);
  const bool ordered_handoff=request.kind==PartitionStorageRequestKindV1::CorrectionIngress ||
      (request.kind==PartitionStorageRequestKindV1::EconomicIngress && requires_fill_handoff());
  if (ordered_handoff && (head!=tail || causal_pending_ || polled_causal_ ||
      inflight_id_.load(std::memory_order_acquire) ||
      completion_head_.load(std::memory_order_relaxed)!=
          completion_tail_.load(std::memory_order_acquire)))
    return finish(PartitionStorageSubmitStatusV1::Backpressure);
  if (tail==std::numeric_limits<std::uint64_t>::max() ||
      tail-head>=requests_.size())
    return finish(PartitionStorageSubmitStatusV1::Backpressure);
  auto& slot=requests_[tail%requests_.size()];
  slot=std::move(request);
  if (live_candidate) slot.live_candidate.emplace(*live_candidate);
  if (ordered_handoff) {
    handoff_pending_=slot.id;
    handoff_kind_=slot.kind;
  }
  if ((route_request || config_.hooks.time_all_storage_requests) && config_.hooks.route_timing)
    config_.hooks.route_timing(config_.hooks.route_timing_context,slot.kind,slot.id,
        PartitionRouteTimingStageV1::RequestPublishing);
  request_tail_.store(tail+1,std::memory_order_release);
  if (request.kind==PartitionStorageRequestKindV1::CausalCommand)
    causal_pending_=true;
  return finish(PartitionStorageSubmitStatusV1::Accepted);
}

PartitionStorageSubmitStatusV1 AsyncPartitionStorageOwnerV1::try_submit_trade(
    const execution::TradeReportV1& report,
    std::uint64_t authority_generation) noexcept {
  return submit_trade(report,authority_generation,false);
}

PartitionStorageSubmitStatusV1 AsyncPartitionStorageOwnerV1::submit_trade(
    const execution::TradeReportV1& report,std::uint64_t authority_generation,
    bool owner_preflighted) noexcept {
  if (!authority_generation || (requires_fill_handoff() && !owner_preflighted))
    return PartitionStorageSubmitStatusV1::Invalid;
  Request request{};
  request.kind=PartitionStorageRequestKindV1::EconomicIngress;
  request.id=report.envelope.event_id;
  request.authority_generation=authority_generation;
  request.report=report;
  return enqueue(request);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_trade_message(
    const runtime::RuntimeMessageViewV1& message,
    std::uint64_t authority_generation) noexcept {
  return submit_trade_message(message,authority_generation,false);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::submit_trade_message(
    const runtime::RuntimeMessageViewV1& message,std::uint64_t authority_generation,
    bool owner_preflighted) noexcept {
  if (!config_.route) return PartitionStorageSubmitStatusV1::Invalid;
  const auto trade=execution::decode_trade_report_message_v1(message);
  if (!trade || trade->source_epoch!=config_.binding.ingress_genesis.stream.epoch)
    return PartitionStorageSubmitStatusV1::Invalid;
  return submit_trade(trade->report,authority_generation,owner_preflighted);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_non_economic(
    const runtime::EventEnvelopeV1& envelope,
    std::uint64_t authority_generation) noexcept {
  if (!authority_generation) return PartitionStorageSubmitStatusV1::Invalid;
  Request request{};
  request.kind=PartitionStorageRequestKindV1::NonEconomicIngress;
  request.id=envelope.event_id;
  request.authority_generation=authority_generation;
  request.report.envelope=envelope;
  return enqueue(request);
}

PartitionStorageSubmitStatusV1 AsyncPartitionStorageOwnerV1::try_submit_correction(
    const execution::ExecutionCorrectionV2& event,
    const trading_sim::Grc2IngressCutV1& cut,
    std::uint64_t authority_generation) noexcept {
  if (!authority_generation || !config_.make_recovered_evidence_verifiers.can_resume_ ||
      !execution::ExecutionCorrectionLedgerV2::valid_event(event) ||
      event.source_key.epoch!=config_.binding.ingress_genesis.stream.epoch)
    return PartitionStorageSubmitStatusV1::Invalid;
  Request request{};
  request.kind=PartitionStorageRequestKindV1::CorrectionIngress;
  request.id=event.source_key.event_id;
  request.authority_generation=authority_generation;
  request.correction=event;
  request.correction_cut=cut;
  request.report.envelope={request.id,event.source_key.tenant_id,
      event.source_key.partition_key,event.source_key.producer_id,
      event.producer_sequence,0,0,1};
  return enqueue(request);
}

PartitionStorageSubmitStatusV1 AsyncPartitionStorageOwnerV1::try_submit_grc2(
    const trading_sim::Grc2RecordV1& record) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::CausalCommand;
  request.id=record.command.risk_command_id;
  request.causal=record;
  return enqueue(request);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session) noexcept {
  return submit_route_ready(plan_id,permit,candidate_index,expected_session,nullptr);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_promoted_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const TrustedPromotion& promoted,const TrustedRaw& raw) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::RouteReady;
  request.id=plan_id;
  request.route_permit=permit;
  request.promoted_candidate=promoted;
  request.raw_candidate=raw;
  request.candidate_index=candidate_index;
  request.expected_session=expected_session;
  return enqueue(std::move(request));
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_common_plugin_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const TrustedCommon& common,const TrustedRaw& raw) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::RouteReady;
  request.id=plan_id;
  request.route_permit=permit;
  request.common_candidate=common;
  request.raw_candidate=raw;
  request.candidate_index=candidate_index;
  request.expected_session=expected_session;
  return enqueue(std::move(request));
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_fenced_common_plugin_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::RouteReady;
  request.id=plan_id;
  request.route_permit=permit;
  request.fenced_common_candidate=true;
  request.candidate_index=candidate_index;
  request.expected_session=expected_session;
  return enqueue(std::move(request));
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const TrustedCandidate& live_candidate) noexcept {
  return submit_route_ready(plan_id,permit,candidate_index,expected_session,
                            &live_candidate);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::submit_route_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const TrustedCandidate* live_candidate) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::RouteReady;
  request.id=plan_id;
  request.route_permit=permit;
  request.candidate_index=candidate_index;
  request.expected_session=expected_session;
  return enqueue(std::move(request),live_candidate);
}

PartitionStorageSubmitStatusV1
AsyncPartitionStorageOwnerV1::try_submit_route_claim(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session) noexcept {
  Request request{};
  request.kind=PartitionStorageRequestKindV1::RouteClaim;
  request.id=plan_id;
  request.route_permit=permit;
  request.candidate_index=candidate_index;
  request.expected_session=expected_session;
  return enqueue(request);
}

std::optional<PartitionStorageCompletionV1>
AsyncPartitionStorageOwnerV1::try_poll() noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return std::nullopt;
  const auto head=completion_head_.load(std::memory_order_relaxed);
  const auto tail=completion_tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  auto result=completions_[head%completions_.size()];
  completion_head_.store(head+1,std::memory_order_release);
  if (result.kind==PartitionStorageRequestKindV1::CausalCommand) {
    causal_pending_=false;
    polled_causal_=result;
  }
  if (result.kind==handoff_kind_ && result.request_id==handoff_pending_) {
    handoff_polled_=result;
    // Only the owner claim APIs may consume a revocable credential.
    result.resolved.reset();
    result.correction_evidence.reset();
  }
  return result;
}

bool AsyncPartitionStorageOwnerV1::claim_handoff() noexcept {
  if (!owner_ready() || stopping()) return false;
  auto expected=IngressHandoff::Published;
  return ingress_handoff_.compare_exchange_strong(
      expected,IngressHandoff::Accepted,std::memory_order_acq_rel);
}

bool AsyncPartitionStorageOwnerV1::finish_handoff(
    std::uint64_t event_id,bool applied) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id() || !event_id ||
      event_id!=handoff_pending_ || !handoff_polled_) return false;
  const bool should_apply=handoff_polled_->status==
      PartitionStorageCompletionStatusV1::IngressApplied;
  if (applied!=should_apply) faulted_.store(true,std::memory_order_release);
  handoff_pending_=0;
  handoff_polled_.reset();
  ingress_handoff_.store(IngressHandoff::Idle,std::memory_order_release);
  return !faulted();
}

ApplyIngressResultV1 AsyncPartitionStorageOwnerV1::apply_polled_fill(
    AppliedIngressProjectionV1& projection,std::uint64_t event_id) noexcept {
  runtime::HotPathIoScopeV1 scope;
  if (!owner_bound_ || owner_!=std::this_thread::get_id() || !event_id ||
      handoff_kind_!=PartitionStorageRequestKindV1::EconomicIngress ||
      !handoff_polled_ || handoff_polled_->request_id!=event_id)
    return {ApplyIngressStatusV1::Unavailable,{},{}};
  const auto& done=*handoff_polled_;
  using Status=PartitionStorageCompletionStatusV1;
  if (done.status!=Status::IngressApplied) {
    if (done.revocation) (void)projection.revoke_authority(*done.revocation);
    const auto result=done.status==Status::IngressReplay ? ApplyIngressStatusV1::Replay :
        done.revocation ? ApplyIngressStatusV1::RevokedCredential : ApplyIngressStatusV1::Unavailable;
    (void)finish_handoff(event_id,false);
    return {result,{},projection.applied_cut()};
  }
  if (ingress_handoff_.load(std::memory_order_acquire)==IngressHandoff::RetryRequested)
    return {ApplyIngressStatusV1::RetryLater,{},{}};
  if (!done.resolved || !claim_handoff())
    return {ApplyIngressStatusV1::RevokedCredential,{},{}};
  const auto result=projection.apply(
      *done.resolved,done.authority_generation,done.correction_evidence);
  if (result.status==ApplyIngressStatusV1::RetryLater) {
    ingress_handoff_.store(IngressHandoff::RetryRequested,std::memory_order_release);
    return result;
  }
  if (!finish_handoff(event_id,result.status==ApplyIngressStatusV1::Applied))
    return {ApplyIngressStatusV1::Unavailable,{},{}};
  return result;
}

bool AsyncPartitionStorageOwnerV1::consume_polled_causal(
    const PartitionStorageCompletionV1& completion) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id() ||
      !polled_causal_) return false;
  const auto& actual=*polled_causal_;
  if (completion.kind!=PartitionStorageRequestKindV1::CausalCommand ||
      actual.kind!=completion.kind ||
      actual.request_id!=completion.request_id ||
      actual.status!=completion.status ||
      actual.ingress.has_value()!=completion.ingress.has_value() ||
      actual.causal_ack.has_value()!=completion.causal_ack.has_value() ||
      actual.resolved.has_value()!=completion.resolved.has_value())
    return false;
  if (actual.causal_ack) {
    const auto& a=*actual.causal_ack;
    const auto& b=*completion.causal_ack;
    const auto a_frame=trading_sim::encode_grc2(a.record);
    const auto b_frame=trading_sim::encode_grc2(b.record);
    if (!a_frame || !b_frame || *a_frame!=*b_frame ||
        a.byte_cut!=b.byte_cut || a.device!=b.device ||
        a.inode!=b.inode || a.frame_crc!=b.frame_crc ||
        a.prefix_crc!=b.prefix_crc) return false;
  }
  polled_causal_.reset();
  return true;
}

std::span<const execution::RecoveredIngressEventV1>
AsyncPartitionStorageOwnerV1::recovered_ingress() const noexcept {
  if (!startup_done_.load(std::memory_order_acquire) ||
      (start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::Ready &&
       start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::RecoveryRequired)) return {};
  return recovered_ingress_;
}

std::span<const execution::AsyncIngressSourceCutV1>
AsyncPartitionStorageOwnerV1::recovered_source_cuts() const noexcept {
  if (!startup_done_.load(std::memory_order_acquire) ||
      (start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::Ready &&
       start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::RecoveryRequired)) return {};
  return recovered_source_cuts_;
}

std::span<const ResolvedIngressEventV1>
AsyncPartitionStorageOwnerV1::recovered_resolved() const noexcept {
  if (!startup_done_.load(std::memory_order_acquire) ||
      (start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::Ready &&
       start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::RecoveryRequired)) return {};
  return recovered_resolved_;
}

std::span<const trading_sim::Grc2JournalAckV1>
AsyncPartitionStorageOwnerV1::recovered_grc2() const noexcept {
  if (!startup_done_.load(std::memory_order_acquire) ||
      (start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::Ready &&
       start_status_.load(std::memory_order_acquire)!=
           PartitionStorageStartStatusV1::RecoveryRequired)) return {};
  return recovered_grc2_;
}

std::span<const PartitionStorageUnresolvedV1>
AsyncPartitionStorageOwnerV1::unresolved() const noexcept {
  return stop_joined_ ?
      std::span<const PartitionStorageUnresolvedV1>(unresolved_) :
      std::span<const PartitionStorageUnresolvedV1>{};
}

void AsyncPartitionStorageOwnerV1::stop() noexcept {
  if (stop_joined_) return;
  submit_state_.fetch_or(1U,std::memory_order_acq_rel);
  while (submit_state_.load(std::memory_order_acquire)!=1U)
    std::this_thread::yield();
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  if (handoff_polled_)
    unresolved_.push_back({handoff_kind_,handoff_polled_->request_id});
  const auto completion_head=completion_head_.load(std::memory_order_acquire);
  const auto completion_tail=completion_tail_.load(std::memory_order_acquire);
  for (auto at=completion_head;at<completion_tail;++at) {
    const auto& entry=completions_[at%completions_.size()];
    unresolved_.push_back({entry.kind,entry.request_id});
  }
  const auto inflight=inflight_id_.load(std::memory_order_acquire);
  if (inflight)
    unresolved_.push_back({inflight_kind_.load(std::memory_order_acquire),
                           inflight});
  const auto head=request_head_.load(std::memory_order_acquire);
  const auto tail=request_tail_.load(std::memory_order_acquire);
  for (auto at=head;at<tail;++at) {
    const auto& entry=requests_[at%requests_.size()];
    unresolved_.push_back({entry.kind,entry.id});
  }
  stop_joined_=true;
}

void AsyncPartitionStorageOwnerV1::run() noexcept {
  // Propagate terminal faults before join returns, including early returns
  // and exceptions. Never clear a provider veto when replacing an owner.
  struct PropagateFailure {
    RouteStorageFaultV1* signal;
    const std::atomic<bool>& failed;
    ~PropagateFailure() {
      if (signal && failed.load(std::memory_order_acquire)) signal->notify();
    }
  } propagate{storage_fault(),faulted_};
  try {
    const auto* retained_route=config_.route && config_.route->continuation ?
        &*config_.route->continuation : nullptr;
    const auto* guarded=retained_route && retained_route->start_permit ? retained_route : nullptr;
    const auto reject_start=[&] {
      faulted_.store(true,std::memory_order_release);
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
    };
    if (auto* signal=storage_fault()) {
      if (!signal->observe() || (signal->monitor_ &&
          (!guarded || !signal->monitor_->matches(*guarded->start_permit)))) return reject_start();
      // A watch is only supported on the local witnessed archive it was
      // provisioned for. Reject other origins before consuming the permit.
      if (signal->watch_ && (!guarded || guarded->process_backend ||
          !signal->watch_->matches_replica(guarded->retirement.snapshot.archive)))
        return reject_start();
    }
    using Window=runtime::BaselineRefreshWindowV1;
    std::optional<Window> window;
    // The parent spans Ready, Claim and trade completion. Acquire before
    // consuming a local permit or starting a quorum writer. Keep the window
    // through child teardown, without changing the publication fence.
    if (retained_route && retained_route->defer_baseline_refresh) {
      window.emplace(Window::Use::Trading);
      if (!window->acquired()) {
        start_status_.store(PartitionStorageStartStatusV1::WriterBusy,std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
    }
    if (guarded && !consume_route_permit(*guarded)) return reject_start();
    FdGuard predecessor{::open(config_.grc1_path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC)};
    if (predecessor.fd<0 ||
        ::flock(predecessor.fd,LOCK_SH|LOCK_NB)!=0 ||
        !predecessor_matches(predecessor.fd,config_.grc1_path,
                             config_.binding)) {
      start_status_.store(
          predecessor.fd>=0 && (errno==EWOULDBLOCK || errno==EAGAIN) ?
              PartitionStorageStartStatusV1::WriterBusy :
              PartitionStorageStartStatusV1::PredecessorUnavailable,
          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const auto& genesis=config_.binding.ingress_genesis;
    execution::ExecutionIngressJournal ingress(config_.ingress_path,
        genesis.stream,{},execution::IngressOpenMode::RecoverExisting,
        genesis.file);
    if (!ingress.healthy()) {
      start_status_.store(
          ingress.recovery_status()==execution::JournalRecoveryStatus::WriterBusy ?
              PartitionStorageStartStatusV1::WriterBusy :
              PartitionStorageStartStatusV1::SourceUnavailable,
          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (config_.mode==PartitionStorageOpenModeV1::CreateNew &&
        (!ingress.validated_empty_source_cut() || ingress.last_durable_sequence())) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const bool process_backend=config_.route && config_.route->continuation &&
        config_.route->continuation->process_backend;
    if (process_backend && !ingress.raw_corrections().empty()) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
#if defined(GTRADER_GRO2_PARALLEL_EVIDENCE)
    std::optional<runtime::ParallelJournalImagesV1> owner_images;
#endif
    // Match the child process's read granularity for a local witnessed
    // packed history. The worker owns the scratch across segment rotations.
    std::optional<ems::Gro2VerificationWorkspaceV1> verification_workspace;
    if (!process_backend && config_.route && config_.route->continuation) {
      const auto& snapshot=config_.route->continuation->retirement.snapshot;
      if (snapshot.archive.packed_bytes && !snapshot.witness_path.empty())
        verification_workspace.emplace(config_.route->continuation->parallel_history);
    }
    const bool can_resume=config_.mode==PartitionStorageOpenModeV1::RecoverExisting &&
        config_.make_recovered_evidence_verifiers.can_resume_;
    const auto& matches_fill_intent=
        config_.make_recovered_evidence_verifiers.matches_fill_intent_;
    const bool reconcile_fill=static_cast<bool>(matches_fill_intent);
    const bool needs_recovery_route=can_resume || reconcile_fill;
    if (!source_authority_matches(manifest_,registry_,config_.binding,
                                  config_.ingress_path)) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    execution::AsyncIngressCancelVerifierV1 worker_cancel_verifier=
        config_.verify_recovered_cancel;
    RecoveredCorrectionVerifierV1 correction_verifier;
    decltype(RecoveredEvidenceVerifiersV1::apply_correction) apply_correction;
    decltype(RecoveredEvidenceVerifiersV1::verify_risk_prefix) verify_risk_prefix;
    decltype(RecoveredEvidenceVerifiersV1::prepare_fill) prepare_fill;
    decltype(RecoveredEvidenceVerifiersV1::apply_fill) apply_fill;
    decltype(RecoveredEvidenceVerifiersV1::verify_fill) verify_fill;
    bool allow_correction_publication=false;
    const auto initialize_verifiers=[&](
        const RecoveredEvidenceVerifiersFactoryV1::ResumeRouteCheck& check_route) {
      if (config_.make_recovered_cancel_verifier) {
        worker_cancel_verifier=config_.make_recovered_cancel_verifier(ingress);
        if (!worker_cancel_verifier) return false;
      }
      if (!ingress.raw_corrections().empty() &&
          config_.mode==PartitionStorageOpenModeV1::RecoverExisting &&
          config_.make_recovered_correction_verifier)
        correction_verifier=config_.make_recovered_correction_verifier(ingress);
      if (config_.make_recovered_evidence_verifiers) {
        auto durable=config_.make_recovered_evidence_verifiers.factory_(ingress,check_route);
        if (!durable || !durable->cancel || !durable->correction) return false;
        worker_cancel_verifier=std::move(durable->cancel);
        correction_verifier=std::move(durable->correction);
        apply_correction=std::move(durable->apply_correction);
        verify_risk_prefix=std::move(durable->verify_risk_prefix);
        if (reconcile_fill) {
          prepare_fill=std::move(durable->prepare_fill);
          apply_fill=std::move(durable->apply_fill);
          verify_fill=std::move(durable->verify_fill);
          if (!prepare_fill || !apply_fill || !verify_fill) return false;
        }
        allow_correction_publication=config_.make_recovered_evidence_verifiers.can_publish_;
      }
      return true;
    };
    if (!needs_recovery_route && !initialize_verifiers({})) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (needs_recovery_route && ingress.last_durable_sequence()>config_.recovery_capacity) {
      start_status_.store(PartitionStorageStartStatusV1::CapacityExceeded,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    std::optional<market_reference::TrustedMarketReferenceCutV1>
        route_reference;
    std::unique_ptr<strategy_sim::DurableQuoteDecisionV1> route_decisions;
    std::optional<ems::Gro2ContinuationManifestV1> route_generation_manifest;
    std::optional<ems::Gro2ContinuationCutStoreV1> route_cut_store;
    std::filesystem::path active_cut_path;
    std::size_t active_generation{};
    bool syncing_route_seal{};
    std::unique_ptr<Grc2RouteOutboxV1> route_outbox;
    // Startup and recovery have several early exits. Preserve a confirmed
    // read failure before destroying the local WAL, independently of the
    // caller's status (which can also represent a configuration rejection).
    struct PreserveWalFailure {
      const std::unique_ptr<Grc2RouteOutboxV1>& outbox;
      std::atomic<bool>& failed;
      ~PreserveWalFailure() {
        if (outbox && outbox->wal_ && outbox->wal_->verification_failed())
          failed.store(true,std::memory_order_release);
      }
    } preserve{route_outbox,faulted_};
    std::function<int(int)> route_sync;
    std::function<ssize_t(int,const void*,std::size_t)> route_write;
    if (config_.hooks.route_write) {
      const auto context=config_.hooks.route_write_context;
      const auto write=config_.hooks.route_write;
      route_write=[context,write](int descriptor,const void* bytes,
                                  std::size_t size) noexcept {
        return write(context,descriptor,bytes,size);
      };
    }
    const auto cut_store_current=[&] {
      // Both local slots are empty for a process-owned writer. Retain the
      // same publication checks even if the worker or its connection fails.
      if (process_backend)
        return route_outbox && route_outbox->process_store_ &&
            route_outbox->process_store_->retained() &&
            route_outbox->process_store_->generation()==active_generation;
      if (!route_cut_store) return !route_generation_manifest;
      const auto latest=route_cut_store->latest();
      if (!latest) return false;
      if (!route_generation_manifest) return true;
      return config_.route->continuation->manifest->witness ?
          route_generation_manifest->witness_matches(*latest) :
          route_generation_manifest->healthy();
    };
    const auto retained_route_current=[&] {
      // Every successful process Healthy reply already checks the retained
      // cut after scanning the WAL. Compare the generation of that same reply.
      if (process_backend)
        return route_outbox && route_outbox->process_store_ && route_outbox->healthy() &&
            route_outbox->process_store_->generation()==active_generation;
      return (!route_generation_manifest && !route_cut_store) ||
          (cut_store_current() && route_outbox && route_outbox->healthy());
    };
    const auto valid_retained_path=[&](const std::filesystem::path& path) {
      return valid_route_control_path(config_,path) &&
             path!=manifest_.path() && path!=registry_.path();
    };
    const auto next_retained_paths_valid=[&](std::size_t generation) {
      const auto& route=*config_.route;
      return valid_retained_path(ems::gro2_continuation_path_v1(
                 route.gro2_path,generation)) &&
             valid_retained_path(ems::gro2_manifest_cut_path_v1(
                 route.continuation->manifest->path,generation));
    };
    const auto open_retained=[&](ems::Gro2ContinuationManifestSelectionV1 selected)
        -> std::optional<ems::Gro2ContinuationWriterV1> {
      if (!valid_retained_path(selected.store.path)) return std::nullopt;
      auto* store=&route_cut_store.emplace(selected.store);
      const auto latest=store->latest();
      if (!latest) return std::nullopt;
      active_cut_path=std::move(selected.store.path);
      active_generation=selected.chain.sealed.size();
      if (auto* signal=storage_fault(); signal && signal->tracks_payloads()) {
        const auto& snapshot=selected.chain.retirement.snapshot;
        const auto& archive=snapshot.archive;
        if (!archive.packed_bytes || archive.segments.size()!=1 ||
            (signal->watch_ && !signal->watch_->matches_replica(archive))) return std::nullopt;
        const auto& copy=archive.segments.front();
        const auto& src=archive.source;
        if (!signal->cover(snapshot.source_path,
                {src.device,src.inode,archive.packed_bytes,copy.sha256}) ||
            !signal->cover(archive.path/"0.gro2",
                {copy.file.device,copy.file.inode,archive.packed_bytes,copy.sha256}))
          return std::nullopt;
        for (std::size_t i=0;i<active_generation;++i)
          if (!signal->cover(ems::gro2_continuation_path_v1(snapshot.source_path,i),
                             selected.chain.sealed[i].cut.active)) return std::nullopt;
      }
      ems::Gro2ContinuationWriterV1 writer{
          std::move(selected.chain.retirement),*latest,
          [store](const ems::Gro2ContinuationCutV1& cut) { return store->retain(cut); },
          std::move(selected.chain.sealed)};
      if (route_generation_manifest && config_.route->continuation->manifest->witness &&
          !route_generation_manifest->bind_writer(writer,*store)) return std::nullopt;
      return writer;
    };
    if (config_.route) {
      const auto& wiring=*config_.route;
      route_reference=market_reference::DurableMarketReferenceV1::
          recover_current(wiring.reference_path,wiring.reference_cut);
      if (!wiring.live_candidate_bytes)
        route_decisions=std::make_unique<strategy_sim::DurableQuoteDecisionV1>(
            wiring.decision_path,wiring.decision_config,wiring.reference_path,
            strategy_sim::DecisionJournalOpenModeV1::RecoverExisting);
      rollout_history_only_=route_decisions && route_decisions->requires_rollout();
      if (!route_reference || (route_decisions && !route_decisions->healthy())) {
        start_status_.store(
            route_decisions && route_decisions->status()==
                    strategy_sim::DecisionJournalStatusV1::WriterBusy ?
                PartitionStorageStartStatusV1::WriterBusy :
                PartitionStorageStartStatusV1::RouteUnavailable,
            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
    }
    trading_sim::Grc2SourceWitnessV1 source_witness(
        trading_sim::grc2_source_witness_path_v1(config_.grc1_path),
        config_.binding,
        config_.mode==PartitionStorageOpenModeV1::CreateNew ?
            trading_sim::Grc2SourceWitnessOpenModeV1::CreateNew :
            trading_sim::Grc2SourceWitnessOpenModeV1::RecoverExisting);
    const auto pending_fill=source_witness.pending_fill();
    if (!source_witness.verifies_fill_intents(matches_fill_intent) ||
        (pending_fill && ingress.last_durable_sequence()>pending_fill->sequence)) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    std::optional<execution::TradeReportV1> restore_fill;
    if (pending_fill && source_witness.pending_fill_report()) {
      const auto saved=decode_fill_report(
          *source_witness.pending_fill_report(),*pending_fill,genesis.stream);
      if (!saved || (ingress.last_durable_sequence()==pending_fill->sequence &&
                     !ingress.durable_report_matches(*saved))) {
        start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
      if (ingress.last_durable_sequence()<pending_fill->sequence) restore_fill=saved;
    } else if (pending_fill && ingress.last_durable_sequence()<pending_fill->sequence) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const auto witnessed_source=source_witness.high_water();
    const auto witnessed_cut_current=[&] {
      return witnessed_source &&
          source_cut_state(ingress,*witnessed_source,genesis)!=
              SourceCutState::Unavailable;
    };
    const bool witnessed_before_pending=can_resume && witnessed_source &&
        ingress.last_classified_sequence()<ingress.last_durable_sequence() &&
        same_stream(witnessed_source->stream,genesis.stream) &&
        witnessed_source->file.device==genesis.file.device &&
        witnessed_source->file.inode==genesis.file.inode &&
        ingress.validates_complete_prefix_cut(
            {witnessed_source->sequence,witnessed_source->byte_size,
             witnessed_source->prefix_crc32});
    if (!witnessed_cut_current() && !witnessed_before_pending) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }

    std::unique_ptr<trading_sim::Grc2CausalJournalV1> grc2;
    std::unique_ptr<trading_sim::Grc2TransitionAnchorV1> anchor;
    if (config_.mode==PartitionStorageOpenModeV1::CreateNew) {
      grc2=std::make_unique<trading_sim::Grc2CausalJournalV1>(
          config_.grc2_path,config_.binding,config_.recovery_capacity,
          trading_sim::Grc2JournalOpenModeV1::CreateIfMissing,
          config_.hooks.grc2);
      if (grc2->healthy())
        anchor=std::make_unique<trading_sim::Grc2TransitionAnchorV1>(
            config_.anchor_path,config_.grc2_path,config_.binding,
            trading_sim::Grc2AnchorOpenModeV1::PublishNew,
            *grc2->file_identity(),config_.hooks.anchor);
    } else {
      anchor=std::make_unique<trading_sim::Grc2TransitionAnchorV1>(
          config_.anchor_path,config_.grc2_path,config_.binding,
          trading_sim::Grc2AnchorOpenModeV1::RecoverExisting);
      if (anchor->healthy())
        grc2=std::make_unique<trading_sim::Grc2CausalJournalV1>(
            config_.grc2_path,config_.binding,config_.recovery_capacity,
            trading_sim::Grc2JournalOpenModeV1::RecoverExisting,
            config_.hooks.grc2,anchor->witnessed_cut());
      if (grc2 && grc2->healthy() &&
          !anchor->catch_up(grc2->recovered())) {
        start_status_.store(
            PartitionStorageStartStatusV1::CausalUnavailable,
            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
    }
    if (!grc2 || !grc2->healthy() || !anchor || !anchor->healthy() ||
        !predecessor_matches(predecessor.fd,config_.grc1_path,
                             config_.binding) ||
        !source_authority_matches(manifest_,registry_,config_.binding,
                                  config_.ingress_path)) {
      start_status_.store(PartitionStorageStartStatusV1::CausalUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    recovered_grc2_.assign(grc2->recovered().begin(),grc2->recovered().end());
    if (config_.route) {
      const auto& wiring=*config_.route;
      std::optional<ems::Gro2ContinuationWriterV1> retained;
      const auto unavailable=[&] {
        start_status_.store(PartitionStorageStartStatusV1::RouteUnavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
      };
      if (const auto& continuation=wiring.continuation; continuation && !process_backend) {
        auto selected=ems::Gro2ContinuationManifestSelectionV1{
            {continuation->retirement,continuation->sealed},continuation->store};
        if (const auto& manifest=continuation->manifest) {
          route_generation_manifest.emplace(*manifest,continuation->retirement);
          const auto previous=route_generation_manifest->latest();
          if (!previous || !valid_retained_path(previous->store.path) ||
              !route_generation_manifest->recover_interrupted_rotation(
                  next_retained_paths_valid)) {
            unavailable();
            return;
          }
          auto current=route_generation_manifest->latest();
          if (!current) {
            unavailable();
            return;
          }
          selected=std::move(*current);
        }
        retained=open_retained(std::move(selected));
        if (!retained) {
          unavailable();
          return;
        }
      }
      const auto wal_mode=config_.mode==PartitionStorageOpenModeV1::CreateNew ?
          ems::Gro2WalOpenModeV1::CreateIfMissing :
          ems::Gro2WalOpenModeV1::RecoverExisting;
      if (process_backend) {
        const auto& continuation=*wiring.continuation;
        const auto& manifest=*continuation.manifest;
        auto store=std::make_unique<ems::Gro2ProcessStoreV1>(
            continuation.retirement,manifest,continuation.parallel_history);
#if defined(GTRADER_GRO2_PARALLEL_EVIDENCE)
        // Start only after launching the separate storage process. Parallelize
        // local evidence reads within one check, never across a write or RPC.
        if (continuation.retirement.snapshot.quorum.reserved_append)
          owner_images.emplace();
#endif
        active_generation=store->generation();
        if (!next_retained_paths_valid(active_generation)) {
          unavailable();
          return;
        }
        active_cut_path=ems::gro2_manifest_cut_path_v1(manifest.path,active_generation);
        // Only this owner may pair a process writer with its publication fence.
        route_outbox.reset(new Grc2RouteOutboxV1(
            std::move(store),config_.grc2_path,ingress,*anchor,
            *route_reference,*route_decisions,manifest_,registry_));
      } else if (wiring.live_candidate_bytes) {
        Grc2LiveCandidateSourceV1 candidates{wiring.decision_path,wiring.reference_path,
            wiring.decision_config,wiring.live_candidate_bytes,
            wiring.approved_rollout,wiring.recovered_history,
            wiring.promotion_path,wiring.promotion_binding,
            wiring.promotion_recovered_history,
            wiring.common_path,wiring.common_module_path,
            wiring.common_helper_path,wiring.common_fence_path,
            wiring.common_approval_paths,wiring.common_binding,
            wiring.common_recovered_history};
        if (retained)
          route_outbox=std::make_unique<Grc2RouteOutboxV1>(
              std::move(*retained),config_.grc2_path,ingress,*anchor,*route_reference,
              std::move(candidates),manifest_,registry_);
        else
          route_outbox=std::make_unique<Grc2RouteOutboxV1>(
              wiring.gro2_path,config_.grc2_path,ingress,*anchor,*route_reference,
              std::move(candidates),manifest_,registry_,wal_mode);
      } else {
        if (config_.hooks.route_timing) {
          route_sync=[this,&syncing_route_seal](int fd) noexcept {
            if (syncing_route_seal) return ::fsync(fd);
            const auto& hooks=config_.hooks;
            const auto kind=inflight_kind_.load(std::memory_order_relaxed);
            const auto id=inflight_id_.load(std::memory_order_relaxed);
            if (!id || (kind!=PartitionStorageRequestKindV1::RouteReady &&
                        kind!=PartitionStorageRequestKindV1::RouteClaim))
              return ::fsync(fd);
            hooks.route_timing(hooks.route_timing_context,kind,id,
                PartitionRouteTimingStageV1::WalSyncStarted);
            const auto result=::fsync(fd);
            const auto sync_errno=errno;
            hooks.route_timing(hooks.route_timing_context,kind,id,
                PartitionRouteTimingStageV1::WalSyncFinished);
            errno=sync_errno;
            return result;
          };
        }
        if (retained)
          route_outbox=std::make_unique<Grc2RouteOutboxV1>(
              std::move(*retained),config_.grc2_path,ingress,*anchor,
              *route_reference,*route_decisions,manifest_,registry_,route_sync);
        else
          route_outbox=std::make_unique<Grc2RouteOutboxV1>(
              wiring.gro2_path,config_.grc2_path,ingress,*anchor,
              *route_reference,*route_decisions,manifest_,registry_,wal_mode,
              route_sync,nullptr,nullptr,route_write);
      }
      route_outbox->pause_before_gateway_publish_=config_.hooks.pause_before_gateway_publish;
      route_outbox->entered_before_gateway_publish_=config_.hooks.gateway_publication_entered;
      if (!route_outbox->healthy() || !cut_store_current() ||
          !route_outbox->read_recovery_history()) {
        unavailable();
        return;
      }
    }
    if (needs_recovery_route) {
      std::unique_ptr<ems::DurableGrc1RouteOutboxV1> legacy;
      RecoveredEvidenceVerifiersFactoryV1::ResumeRouteCheck check_route;
      check_route=[&](const execution::TradeReportV1& report,
                       const execution::ExecutionIngressJournal& source)
          -> std::optional<trading_sim::BoundTradeV1> {
        if (!grc2->healthy() || !anchor->healthy() ||
            !predecessor_matches(predecessor.fd,config_.grc1_path,config_.binding))
          return std::nullopt;
        for (const auto& ack:grc2->recovered()) {
          const auto& bound=ack.record.ingress;
          if (bound.sequence==0 ? bound!=genesis :
              !same_stream(bound.stream,genesis.stream) ||
              bound.file.device!=genesis.file.device ||
              bound.file.inode!=genesis.file.inode ||
              !ingress.validates_complete_prefix_cut(
                  {bound.sequence,bound.byte_size,bound.prefix_crc32}))
            return std::nullopt;
        }
        const auto file=source.file_identity();
        const auto cut=source.validated_first_complete_prefix_covering(
            report.envelope.producer_sequence);
        if (!file || !cut) return std::nullopt;
        const auto ingress_event=recovered_completion(
            {report,true,{}},{source.stream(),*file,*cut});
        if (route_outbox) {
          // Classification can advance inside the startup verifier before it
          // asks for the route of a later recovered fill.
          route_outbox->recovery_source_sequence_=ingress.last_classified_sequence();
          BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_,
                                                {});
          const auto resolved=resolver.resolve_recovered(ingress_event);
          return resolved.event ? resolved.event->trade_ : std::nullopt;
        }
        if (recovery_legacy_outbox_path_.empty()) return std::nullopt;
        if (!legacy) {
          recovered_legacy_route_current_=capture_legacy_route_file(recovery_legacy_outbox_path_);
          if (!recovered_legacy_route_current_) return std::nullopt;
          legacy=std::make_unique<ems::DurableGrc1RouteOutboxV1>(
              recovery_legacy_outbox_path_,config_.grc1_path,
              ems::Gro2WalOpenModeV1::RecoverExisting);
        }
        BackgroundIngressResolverV1 resolver(*legacy,manifest_,registry_,{});
        const auto resolved=resolver.resolve_recovered(ingress_event);
        return legacy->healthy() && recovered_legacy_route_current_() && resolved.event
            ? resolved.event->trade_ : std::nullopt;
      };
      if (!initialize_verifiers(check_route) ||
          (recovered_legacy_route_current_ && !recovered_legacy_route_current_())) {
        start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
      if (restore_fill) {
        // This report was admitted before the crash. Restore the saved bytes
        // through the witnessed route without claiming the gateway again.
        const auto complete=[&] {
          if (!route_outbox || !witnessed_source || !prepare_fill || !apply_fill ||
              source_cut_state(ingress,*witnessed_source,genesis)!=SourceCutState::Exact ||
              !ingress.can_append_fresh_trade(*restore_fill)) return false;
          const execution::AsyncIngressSourceCutV1 prior{genesis.stream,genesis.file,
              {witnessed_source->sequence,witnessed_source->byte_size,
               witnessed_source->prefix_crc32}};
          BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_);
          const auto route=resolver.bind_candidate_trade(*restore_fill,&prior);
          if (!route || prepare_fill(*route)!=pending_fill ||
              !source_witness.validates_durable_prefix() ||
              ingress.commit_durable(*restore_fill).ack!=execution::AckLevel::DurableCommitted ||
              ingress.apply_committed().ack!=execution::AckLevel::BusinessApplied)
            return false;
          route_outbox->recovery_source_sequence_=ingress.last_classified_sequence();
          const auto recovered_route=check_route(*restore_fill,ingress);
          return recovered_route && source_witness.validates_durable_prefix() &&
              apply_fill(*recovered_route) && verify_fill(*recovered_route) &&
              source_witness.validates_durable_prefix();
        };
        if (!complete()) {
          start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
      }
      if (route_outbox)
        route_outbox->recovery_source_sequence_=ingress.last_classified_sequence();
    }
    const auto ingress_file=ingress.file_identity();
    if (!ingress_file || ingress_file->device!=genesis.file.device ||
        ingress_file->inode!=genesis.file.inode ||
        !witnessed_cut_current() ||
        !source_authority_matches(manifest_,registry_,config_.binding,
                                  config_.ingress_path) ||
        (!ingress.raw_corrections().empty() && !correction_verifier) ||
        ingress.gap_state() ||
        ingress.quarantined_report() ||
        ingress.last_classified_sequence()!=
            ingress.last_durable_sequence()) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const auto facts=ingress.ledger().snapshot();
    const auto non_economic=ingress.non_economic_snapshot();
    const auto cancels=ingress.cancel_events_snapshot();
    const auto& corrections=ingress.raw_corrections();
    if (facts.size()+non_economic.size()+cancels.size()+corrections.size()>
        config_.recovery_capacity) {
      start_status_.store(PartitionStorageStartStatusV1::CapacityExceeded,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    for (const auto& report:facts)
      recovered_ingress_.push_back({report,true,{}});
    for (const auto& envelope:non_economic) {
      execution::TradeReportV1 report{};
      report.envelope=envelope;
      recovered_ingress_.push_back({report,false,{}});
    }
    for (const auto& [sequence,fact]:cancels) {
      execution::TradeReportV1 report{};
      report.envelope=fact.envelope;
      report.envelope.producer_sequence=sequence;
      recovered_ingress_.push_back({report,false,fact});
    }
    for (const auto& correction:corrections) {
      const auto& key=correction.source_key;
      execution::TradeReportV1 report{};
      report.envelope={key.event_id,key.tenant_id,key.partition_key,
                       key.producer_id,correction.producer_sequence,0,0,1};
      recovered_ingress_.push_back({report,false,{},correction});
    }
    std::vector<std::size_t> correction_indices;
    correction_indices.reserve(corrections.size());
    const auto resolve_correction=[&](std::size_t index)
        -> std::optional<ResolvedIngressEventV1> {
      const auto& recovered=recovered_ingress_[index];
      const auto& correction=*recovered.correction;
      const auto& cut=recovered_source_cuts_[index];
      const auto proof=correction_verifier(correction);
      const auto visibility=ingress.validated_correction_visibility_cut(correction);
      if (!proof || !visibility || !proof->risk_token || !proof->oms_command_id ||
          proof->source_file.device!=cut.file.device ||
          proof->source_file.inode!=cut.file.inode ||
          visibility->sequence!=cut.prefix.sequence ||
          visibility->byte_size!=cut.prefix.byte_size ||
          visibility->crc32!=cut.prefix.crc32 ||
          proof->source_prefix.sequence!=cut.prefix.sequence ||
          proof->source_prefix.byte_size!=cut.prefix.byte_size ||
          proof->source_prefix.crc32!=cut.prefix.crc32 ||
          (allow_correction_publication && (!proof->publication ||
           !proof->publication->matches(correction,proof->risk_token,
               proof->oms_command_id,cut.file,cut.prefix))))
        return std::nullopt;
      ResolvedIngressEventV1 result(recovered_completion(recovered,cut),{},
                                    std::this_thread::get_id());
      result.correction_=correction;
      result.correction_risk_token_=proof->risk_token;
      result.correction_oms_command_=proof->oms_command_id;
      if (allow_correction_publication)
        result.correction_publication_=proof->publication;
      return result;
    };
    std::sort(recovered_ingress_.begin(),recovered_ingress_.end(),
        [](const auto& a,const auto& b) {
          return a.report.envelope.producer_sequence<
                 b.report.envelope.producer_sequence;
        });
    const auto classified_cuts=ingress.validated_classified_prefix_cuts();
    if (!classified_cuts) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    auto cut_it=classified_cuts->begin();
    BackgroundIngressResolverV1 cancel_resolver(
        manifest_,registry_,worker_cancel_verifier);
    for (std::size_t i=0;i<recovered_ingress_.size();++i) {
      const auto& envelope=recovered_ingress_[i].report.envelope;
      if (envelope.tenant_id!=genesis.stream.tenant_id ||
          envelope.producer_id!=genesis.stream.producer_id ||
          envelope.partition_key!=genesis.stream.partition_key ||
          (i && envelope.producer_sequence!=
              recovered_ingress_[i-1].report.envelope.producer_sequence+1)) {
        start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
      while (cut_it!=classified_cuts->end() &&
             cut_it->sequence<envelope.producer_sequence) ++cut_it;
      if (cut_it==classified_cuts->end()) {
        start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
      recovered_source_cuts_.push_back({genesis.stream,*ingress_file,*cut_it});
      recovered_cancel_resolved_.push_back(std::nullopt);
      recovered_correction_resolved_.push_back(std::nullopt);
      if (recovered_ingress_[i].correction) {
        auto resolved=resolve_correction(i);
        if (!resolved) {
          start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
        recovered_correction_resolved_.back()=std::move(resolved);
        correction_indices.push_back(i);
      }
      if (recovered_ingress_[i].cancel) {
        const auto resolved=cancel_resolver.resolve_recovered(recovered_completion(
            recovered_ingress_[i],recovered_source_cuts_.back()));
        const auto after_file=ingress.file_identity();
        const auto after_prefix=ingress.validated_classified_prefix_cut(
            cut_it->sequence);
        if (resolved.status!=ResolveStatusV1::Resolved || !resolved.event ||
            !ingress.validated_wal_cut() ||
            !ingress.path_identity_matches() || !after_file || !after_prefix ||
            after_file->device!=ingress_file->device ||
            after_file->inode!=ingress_file->inode ||
            after_prefix->sequence!=cut_it->sequence ||
            after_prefix->byte_size!=cut_it->byte_size ||
            after_prefix->crc32!=cut_it->crc32) {
          start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
        recovered_cancel_resolved_.back()=*resolved.event;
      }
    }
    std::vector<std::filesystem::path> correction_authority_files;
    std::optional<std::size_t> active_route_authority_index;
    CausalCorrectionEvidenceV1 durable_corrections;
    for (const auto index:correction_indices) {
      if (const auto& publication=recovered_correction_resolved_[index]
              ->correction_publication_)
        durable_corrections.push_back(*publication);
    }
    std::shared_ptr<const CausalCorrectionEvidenceV1> latest_correction_publication;
    std::shared_ptr<const CausalCorrectionEvidenceV1> previous_correction_publication;
    const auto publish_correction_snapshot=[&] {
      // Keep the replaced snapshot alive through the owner handoff.
      previous_correction_publication=std::move(latest_correction_publication);
      latest_correction_publication=
          std::make_shared<const CausalCorrectionEvidenceV1>(durable_corrections);
      return latest_correction_publication;
    };
    std::size_t required_authority_files{};
    const auto witness_path=trading_sim::grc2_source_witness_path_v1(config_.grc1_path);
    const auto correction_updates=[&](const std::filesystem::path& path) {
      return path==config_.ingress_path || path==witness_path;
    };
    if (!correction_indices.empty() || apply_correction) {
      correction_authority_files={config_.grc1_path,config_.grc2_path,
          config_.anchor_path,config_.ingress_path,manifest_.path(),registry_.path(),
          witness_path};
      if (config_.route) {
        const auto& route=*config_.route;
        correction_authority_files.insert(correction_authority_files.end(),
            {route.gro2_path,route.decision_path,route.reference_path});
        if (route.continuation) {
          active_route_authority_index=correction_authority_files.size();
          correction_authority_files.push_back(ems::gro2_continuation_path_v1(
              route.gro2_path,active_generation));
          correction_authority_files.push_back(active_cut_path);
          if (route.continuation->manifest) {
            correction_authority_files.push_back(route.continuation->manifest->path);
            if (route.continuation->manifest->witness)
              correction_authority_files.push_back(route.continuation->manifest->witness->path);
          }
        }
      }
      required_authority_files=correction_authority_files.size();
      if (config_.route) {
        const auto& route=*config_.route;
        for (const auto* file:{&route.promotion_path,&route.common_path,
                              &route.common_fence_path,
                              &route.common_module_path,&route.common_helper_path}) {
          if (!file->empty()) correction_authority_files.push_back(*file);
        }
        if (route.approved_rollout)
          correction_authority_files.push_back(route.approved_rollout->path);
        correction_authority_files.insert(correction_authority_files.end(),
            route.common_approval_paths.begin(),route.common_approval_paths.end());
      }
    }
    const auto rotate_local_writer=[&](const std::filesystem::path& next_cut) {
      const auto& route=*config_.route;
      // Count the sealing sync in the worker's rotation service time.
      syncing_route_seal=true;
      const auto sealed=ems::seal_gro2_continuation_v1(*route_cut_store,*route_outbox->wal_);
      syncing_route_seal=false;
      if (!sealed) return false;
      if (auto* signal=storage_fault(); signal && signal->tracks_payloads() &&
          !signal->cover(ems::gro2_continuation_path_v1(route.gro2_path,active_generation),
                         sealed->cut.active)) return false;
      if (config_.hooks.route_timing)
        config_.hooks.route_timing(config_.hooks.route_timing_context,
            inflight_kind_.load(std::memory_order_relaxed),
            inflight_id_.load(std::memory_order_relaxed),
            PartitionRouteTimingStageV1::RotationSealFinished);
      const bool packed=route.continuation->retirement.snapshot.archive.packed_bytes!=0;
      if (!packed) {
        route_outbox->wal_.reset();
        route_cut_store.reset();
      }
      if (!route_generation_manifest->recover_rotated_writer(
              route_cut_store,route_outbox->wal_,route_sync,next_retained_paths_valid,
              packed ? &*sealed : nullptr)) return false;
      if (config_.hooks.route_timing)
        config_.hooks.route_timing(config_.hooks.route_timing_context,
            inflight_kind_.load(std::memory_order_relaxed),
            inflight_id_.load(std::memory_order_relaxed),
            PartitionRouteTimingStageV1::RotationWriterRecovered);
      auto selected=route_generation_manifest->latest();
      if (!selected || selected->chain.sealed.size()!=active_generation+1 ||
          selected->store.path!=next_cut) return false;
      return true;
    };
    const auto rotate_route_unmeasured=[&] {
      if (!cut_store_current() || active_generation==std::numeric_limits<std::size_t>::max() ||
          !next_retained_paths_valid(active_generation+1)) return false;
      const auto& route=*config_.route;
      const auto next_generation=active_generation+1;
      const auto next_cut=ems::gro2_manifest_cut_path_v1(
          route.continuation->manifest->path,next_generation);
      struct stat info{};
      if (::lstat(next_cut.c_str(),&info)==0 || errno!=ENOENT) return false;
      if (process_backend) {
        // One synchronous request includes sealing and writer recovery.
        // An interrupted seal requires separate recovery before startup.
        auto& store=*route_outbox->process_store_;
        if (!store.rotate() || store.generation()!=next_generation ||
            !next_retained_paths_valid(next_generation)) return false;
      } else if (!rotate_local_writer(next_cut)) {
        return false;
      }
      active_generation=next_generation;
      active_cut_path=next_cut;
      if (!retained_route_current()) return false;
      if (active_route_authority_index) {
        const auto index=*active_route_authority_index;
        correction_authority_files[index]=ems::gro2_continuation_path_v1(
            route.gro2_path,active_generation);
        correction_authority_files[index+1]=active_cut_path;
      }
      return true;
    };
    const auto rotate_route=[&] {
      const auto& hooks=config_.hooks;
      if (!hooks.route_timing) return rotate_route_unmeasured();
      const auto kind=inflight_kind_.load(std::memory_order_relaxed);
      const auto id=inflight_id_.load(std::memory_order_relaxed);
      hooks.route_timing(hooks.route_timing_context,kind,id,
          PartitionRouteTimingStageV1::RotationStarted);
      const auto rotated=rotate_route_unmeasured();
      hooks.route_timing(hooks.route_timing_context,kind,id,
          PartitionRouteTimingStageV1::RotationFinished);
      return rotated;
    };
    const bool can_rotate=process_backend || route_generation_manifest.has_value();
    if (can_rotate) route_outbox->rotate_for_claim_=rotate_route;

    std::vector<struct stat> before_correction_check(correction_authority_files.size());
    std::vector<struct stat> active_route_stamps(correction_authority_files.size());
    std::function<bool()> active_ingress_current;
    const auto capture_active_route=[&] {
      for (std::size_t i=0;i<correction_authority_files.size();++i) {
        if (correction_updates(correction_authority_files[i])) continue;
        auto& stamp=active_route_stamps[i];
        if (::lstat(correction_authority_files[i].c_str(),&stamp)!=0) {
          if (i<required_authority_files || errno!=ENOENT) return false;
          stamp={};
        } else if (!S_ISREG(stamp.st_mode)) {
          return false;
        }
      }
      return true;
    };
    const auto active_route_current=[&] {
      for (std::size_t i=0;i<correction_authority_files.size();++i)
        if (!correction_updates(correction_authority_files[i]) &&
            !path_matches_stamp(correction_authority_files[i],active_route_stamps[i]))
          return false;
      return (!active_ingress_current || active_ingress_current()) &&
          source_witness.durable_state_current() && retained_route_current();
    };
    const auto correction_authority_current=[&](bool verify_process_route=false) {
      // A verifier may do I/O outside these journals. Reject any change to
      // authority already checked by the worker before it publishes Ready,
      // an ingress completion, or a gateway claim.
      for (std::size_t i=0;i<correction_authority_files.size();++i) {
        auto& before=before_correction_check[i];
        if (::lstat(correction_authority_files[i].c_str(),&before)!=0) {
          if (i<required_authority_files || errno!=ENOENT) return false;
          before={};
        } else if (!S_ISREG(before.st_mode)) {
          return false;
        }
      }
      if (!allow_correction_publication) {
        for (const auto index:correction_indices) {
          const auto fresh=resolve_correction(index);
          if (!fresh ||
              !fresh->same_authority(*recovered_correction_resolved_[index]))
            return false;
        }
      }
      for (const auto& expected:durable_corrections) {
        const auto fresh=correction_verifier(expected.event());
        if (!fresh || fresh->publication!=expected) return false;
      }
      for (std::size_t i=0;i<correction_authority_files.size();++i) {
        if (!path_matches_stamp(correction_authority_files[i],
                                before_correction_check[i])) return false;
      }
      // Process mode excludes corrections and fill verifier callbacks.
      // At a routed completion the full observation subsumes the cut check.
      if (verify_process_route)
        return process_backend && correction_indices.empty() && durable_corrections.empty() &&
            !verify_fill && retained_route_current();
      return cut_store_current() &&
          ((durable_corrections.empty() && correction_indices.empty()) ||
           !recovered_legacy_route_current_ || recovered_legacy_route_current_());
    };
    if (route_outbox) {
      BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_,
          worker_cancel_verifier);
      for (std::size_t i=0;i<recovered_ingress_.size();++i) {
        if (recovered_correction_resolved_[i]) {
          recovered_resolved_.push_back(*recovered_correction_resolved_[i]);
          continue;
        }
        const auto result=resolver.resolve_recovered(recovered_completion(
            recovered_ingress_[i],recovered_source_cuts_[i]));
        if (result.status!=ResolveStatusV1::Resolved || !result.event) {
          start_status_.store(PartitionStorageStartStatusV1::RouteUnavailable,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
        recovered_resolved_.push_back(*result.event);
      }
      route_outbox->discard_recovery_history();
    }
    // Even an empty recovered log needs the partition's preload and frozen
    // GRC1 state reconstructed before fresh owner work can be admitted.
    const bool recovery_required=
        config_.mode==PartitionStorageOpenModeV1::RecoverExisting ||
        !recovered_ingress_.empty() || !recovered_grc2_.empty();
    if (!recovery_required && config_.route &&
        !config_.route->gateway_queue->bind_producer()) {
      start_status_.store(PartitionStorageStartStatusV1::RouteUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (guarded && !approved_route_witness(*guarded)) return reject_start();
    const auto publish_start=[&](PartitionStorageStartStatusV1 status) {
      RouteStorageFaultV1::Publication publication(storage_fault());
      if (!publication || faulted() || stop_requested_.load(std::memory_order_acquire))
        return false;
      start_status_.store(status,std::memory_order_release);
      ready_.store(status==PartitionStorageStartStatusV1::Ready,std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return true;
    };
    if (!publish_start(recovery_required ? PartitionStorageStartStatusV1::RecoveryRequired :
                                           PartitionStorageStartStatusV1::Ready))
      return reject_start();
    if (recovery_required) {
      const auto recovery_current=[&] {
        auto* signal=storage_fault();
        return !faulted() && (!signal || signal->observe());
      };
      while (recovery_current() && !stop_requested_.load(std::memory_order_acquire) &&
             !recovery_activation_requested_.load(std::memory_order_acquire))
        std::this_thread::yield();
      if (!recovery_current() || stop_requested_.load(std::memory_order_acquire)) return;
      if (config_.hooks.recovery_validation_entered)
        config_.hooks.recovery_validation_entered->store(
            true,std::memory_order_release);
      while (recovery_current() && config_.hooks.pause_before_recovery_validation &&
             config_.hooks.pause_before_recovery_validation->load(
                 std::memory_order_acquire) &&
             !stop_requested_.load(std::memory_order_acquire))
        std::this_thread::yield();
      if (!recovery_current() || stop_requested_.load(std::memory_order_acquire)) return;
      if (!correction_authority_current()) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
      bool route_evidence_ready=true;
      if (route_outbox) {
        route_evidence_ready=
            route_outbox->healthy() && (!route_decisions || route_decisions->healthy()) &&
            market_reference::DurableMarketReferenceV1::verify_current(
                *route_reference) &&
            recovered_resolved_.size()==recovered_ingress_.size() &&
            route_outbox->read_recovery_history();
        if (route_evidence_ready) {
          BackgroundIngressResolverV1 resolver(
              *route_outbox,manifest_,registry_,
              worker_cancel_verifier);
          if (recovery_capture_settlement_)
            settlement_fills_.reserve(recovered_ingress_.size());
          for (std::size_t i=0;i<recovered_ingress_.size();++i) {
            if (recovered_correction_resolved_[i]) continue;
            const auto fresh=resolver.resolve_recovered(recovered_completion(
                recovered_ingress_[i],recovered_source_cuts_[i]));
            if (fresh.status!=ResolveStatusV1::Resolved || !fresh.event ||
                !fresh.event->same_authority(recovered_resolved_[i])) {
              route_evidence_ready=false;
              break;
            }
            const auto& recovered=recovered_ingress_[i];
            if (recovery_capture_settlement_ && recovered.economic) {
              const auto& source=recovered_source_cuts_[i];
              auto evidence=route_outbox->settlement_evidence_for_source(
                  recovered.report.envelope.correlation_id,source,
                  recovered.report.envelope.producer_sequence);
              if (!evidence) {
                route_evidence_ready=false;
                break;
              }
              settlement_fills_.push_back({recovered.report,source,std::move(*evidence)});
            }
          }
        }
        // Confirm the exact frozen QD1 prefix after capturing its route frames.
        if (route_evidence_ready && recovery_capture_settlement_)
          route_evidence_ready=route_outbox->read_recovery_history();
        route_outbox->discard_recovery_history();
        route_evidence_ready=route_evidence_ready && route_outbox->healthy();
      }
      const bool source_exact=source_cut_state(
          ingress,recovery_activation_cut_,genesis)==SourceCutState::Exact;
      const auto witnessed=source_witness.high_water();
      const bool witness_ready=route_evidence_ready && source_exact && witnessed &&
          (witnessed->sequence==recovery_activation_cut_.sequence ?
              *witnessed==recovery_activation_cut_ :
              witnessed->sequence<recovery_activation_cut_.sequence &&
              source_witness.append(recovery_activation_cut_));
      if (!route_evidence_ready || !grc2->healthy() || !anchor->healthy() ||
          !witness_ready ||
          !predecessor_matches(predecessor.fd,config_.grc1_path,
                               config_.binding) ||
          !source_authority_matches(manifest_,registry_,config_.binding,
                                    config_.ingress_path) ||
          source_cut_state(ingress,recovery_activation_cut_,genesis)!=
              SourceCutState::Exact) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
      if (recovery_capture_settlement_) {
        settlement_source_=source_witness.high_water();
        if (!route_outbox || !settlement_source_ ||
            *settlement_source_!=recovery_activation_cut_) {
          faulted_.store(true,std::memory_order_release);
          return;
        }
      }
      if (config_.route &&
          !config_.route->gateway_queue->bind_producer()) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
      if (!correction_authority_current() || !retained_route_current() ||
          (correction_indices.empty() && recovered_legacy_route_current_ &&
           !recovered_legacy_route_current_())) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
      if (!publish_start(PartitionStorageStartStatusV1::Ready)) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
    }
    // A process-backed enqueue starts with Healthy and a claim starts with
    // Plan. Publication also starts with Plan under the fence. Each response
    // checks the retained cut and witness, and advances() forbids a generation
    // change. Check the expected generation here without a separate Retained
    // request. No external call may intervene before that fresh observation.
    const auto before_route_read=[&] {
      if (!process_backend) return correction_authority_current();
      return correction_indices.empty() && durable_corrections.empty() &&
          !apply_correction && !verify_fill && route_outbox && route_outbox->process_store_ &&
          route_outbox->process_store_->generation()==active_generation;
    };
    const std::function<bool()> route_publication_authority=
        correction_indices.empty() && !apply_correction && !route_cut_store && !process_backend ?
            std::function<bool()>{} :
        std::function<bool()>{[&] {
          const bool current=before_route_read();
          if (!current) faulted_.store(true,std::memory_order_release);
          return current;
        }};
    // A local owner guard may combine adjacent Plan reads under the
    // publication fence. G2W4 still requires both separate Healthy calls
    // before completing Ready and applied ingress.
    const bool local_quorum_guard=process_backend &&
        config_.route->continuation->manifest->quorum_genesis &&
        route_outbox && route_outbox->process_store_ && !route_outbox->live_candidates_ &&
        correction_authority_files.empty() && !verify_fill && !apply_fill;
    const bool tiered_completion=local_quorum_guard &&
        config_.route->continuation->retirement.snapshot.quorum.archive_window_ms;
    const auto refresh_correction_prefixes=[&](
        std::optional<risk::CorrectionJournalPrefixV1> new_prefix) {
      if (durable_corrections.empty()) return true;
      // Only a verified transaction advances GRK. Preserve its former prefix
      // and the immutable bindings of every previously published correction.
      if (!verify_risk_prefix ||
          !verify_risk_prefix(durable_corrections.back().risk_prefix())) return false;
      for (auto& expected:durable_corrections) {
        const auto fresh=correction_verifier(expected.event());
        if (!fresh || !fresh->publication) return false;
        const auto& publication=*fresh->publication;
        if (!new_prefix) new_prefix=publication.risk_prefix();
        if (!publication.matches(expected.event(),expected.risk_token(),
                expected.oms_command_id(),expected.source_file(),expected.source_prefix()) ||
            publication.correction_prefix()!=expected.correction_prefix() ||
            publication.checkpoint_prefix()!=expected.checkpoint_prefix() ||
            publication.oms_prefix()!=expected.oms_prefix() ||
            publication.risk_prefix()!=*new_prefix) return false;
        expected=publication;
      }
      return true;
    };
    const auto complete_correction=[&](const Request& request,
                                      PartitionStorageCompletionV1& done) {
      using Completion=PartitionStorageCompletionStatusV1;
      const auto& event=request.correction;
      const auto& cut=request.correction_cut;
      if (!source_authority_matches(manifest_,registry_,config_.binding,
                                    config_.ingress_path) ||
          !predecessor_matches(predecessor.fd,config_.grc1_path,config_.binding))
        return Completion::Unavailable;
      const auto cut_state=source_cut_state(ingress,cut,genesis);
      if (cut_state==SourceCutState::Unavailable ||
          (cut_state==SourceCutState::Exact && source_witness.high_water()!=cut))
        return Completion::Unavailable;
      if (cut_state!=SourceCutState::Exact || !apply_correction)
        return Completion::IngressRejected;
      if (event.producer_sequence<=cut.sequence)
        return correction_verifier(event) ? Completion::IngressReplay :
                                            Completion::IngressRejected;
      if (event.producer_sequence-cut.sequence!=1 ||
          event.producer_sequence>config_.recovery_capacity ||
          !route_outbox || !verify_risk_prefix || source_witness.pending_fill())
        return Completion::IngressRejected;
      active_ingress_current=capture_legacy_route_file(config_.ingress_path);
      if (!active_ingress_current) return Completion::Unavailable;
      const auto& target=event.target_source_key;
      const auto original=ingress.ledger().find(
          {target.tenant_id,target.producer_id,target.partition_key,target.event_id});
      const auto original_prefix=original ?
          ingress.validated_first_complete_prefix_covering(
              original->envelope.producer_sequence) : std::nullopt;
      if (!original || !original_prefix || !capture_active_route() ||
          !route_outbox->read_recovery_history())
        return Completion::IngressRejected;
      BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_);
      const auto routed=resolver.resolve_recovered(recovered_completion(
          {*original,true,{}},{genesis.stream,genesis.file,*original_prefix}));
      const auto proof=routed.event && routed.event->trade_ && active_route_current()
          ? apply_correction(event,*routed.event->trade_) : std::nullopt;
      route_outbox->discard_recovery_history();
      if (!route_outbox->healthy()) return Completion::Unavailable;
      if (!proof)
        return source_cut_state(ingress,cut,genesis)==SourceCutState::Exact
            ? Completion::IngressRejected : Completion::Unavailable;
      if (!proof->publication || proof->source_prefix.sequence!=event.producer_sequence ||
          !proof->publication->matches(event,proof->risk_token,
              proof->oms_command_id,genesis.file,proof->source_prefix))
        return Completion::Unavailable;

      const trading_sim::Grc2IngressCutV1 witnessed{genesis.stream,genesis.file,
          proof->source_prefix.sequence,proof->source_prefix.byte_size,
          proof->source_prefix.crc32};
      if (!refresh_correction_prefixes(proof->publication->risk_prefix()))
        return Completion::Unavailable;
      durable_corrections.push_back(*proof->publication);
      if (source_cut_state(ingress,witnessed,genesis)!=SourceCutState::Exact ||
          !source_witness.append(witnessed) || !source_witness.validates_durable_prefix())
        return Completion::Unavailable;
      active_ingress_current=capture_legacy_route_file(config_.ingress_path);
      if (!active_ingress_current ||
          !correction_authority_current() ||
          !active_route_current())
        return Completion::Unavailable;
      const auto completion=recovered_completion(
          {request.report,false,{},event},{genesis.stream,genesis.file,proof->source_prefix});
      ResolvedIngressEventV1 resolved(completion,{},std::this_thread::get_id());
      resolved.correction_=event;
      resolved.correction_risk_token_=proof->risk_token;
      resolved.correction_oms_command_=proof->oms_command_id;
      resolved.correction_publication_=proof->publication;
      done.ingress=completion;
      done.correction_evidence=publish_correction_snapshot();
      done.resolved=std::move(resolved);
      return Completion::IngressApplied;
    };
    std::optional<ResolvedIngressEventV1> published_fill;
    const auto fill_authority_current=[&] {
      if (!published_fill || !published_fill->trade_ || !route_outbox ||
          !source_witness.validates_durable_prefix()) return false;
      const BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_);
      const auto current=resolver.resolve(published_fill->completion_);
      return current.event && current.event->same_authority(*published_fill) &&
          verify_fill(*published_fill->trade_) &&
          source_witness.durable_state_current() && retained_route_current();
    };
    unsigned empty_polls=0;
    auto* const signal=storage_fault();
    while (!stop_requested_.load(std::memory_order_acquire)) {
      if (signal && !signal->observe()) return;
      auto pending_handoff=ingress_handoff_.load(std::memory_order_acquire);
      if (pending_handoff==IngressHandoff::Published ||
          pending_handoff==IngressHandoff::RetryRequested) {
        const bool current=correction_authority_current() &&
            (published_fill ? fill_authority_current() : active_route_current());
        if (!current) {
          if (ingress_handoff_.compare_exchange_strong(
                  pending_handoff,IngressHandoff::Revoked,std::memory_order_acq_rel)) {
            faulted_.store(true,std::memory_order_release);
            return;
          }
        } else if (pending_handoff==IngressHandoff::RetryRequested) {
          (void)ingress_handoff_.compare_exchange_strong(
              pending_handoff,IngressHandoff::Published,std::memory_order_acq_rel);
        }
      }
      if (config_.hooks.pause_before_pop &&
          config_.hooks.pause_before_pop->load(std::memory_order_acquire)) {
        if (config_.hooks.pause_observed)
          config_.hooks.pause_observed->store(true,
              std::memory_order_release);
        std::this_thread::yield();
        continue;
      }
      const auto head=request_head_.load(std::memory_order_relaxed);
      const auto tail=request_tail_.load(std::memory_order_acquire);
      if (head==tail) {
        // Never back off while an ingress handoff is being monitored.
        if (pending_handoff!=IngressHandoff::Idle || empty_polls<32) {
          if (empty_polls<32) ++empty_polls;
          std::this_thread::yield();
        } else {
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        continue;
      }
      empty_polls=0;
      const auto completion_tail=completion_tail_.load(
          std::memory_order_relaxed);
      const auto completion_head=completion_head_.load(
          std::memory_order_acquire);
      if (completion_tail-completion_head>=completions_.size()) {
        std::this_thread::yield();
        continue;
      }
      const auto request=std::move(requests_[head%requests_.size()]);
      const bool routing=request.kind==PartitionStorageRequestKindV1::RouteReady ||
          request.kind==PartitionStorageRequestKindV1::RouteClaim;
      const auto route_timing=(routing || config_.hooks.time_all_storage_requests) ?
          config_.hooks.route_timing : nullptr;
      if (route_timing)
        route_timing(config_.hooks.route_timing_context,request.kind,request.id,
            PartitionRouteTimingStageV1::RequestDequeued);
      inflight_kind_.store(request.kind,std::memory_order_release);
      inflight_id_.store(request.id,std::memory_order_release);
      request_head_.store(head+1,std::memory_order_release);
      PartitionStorageCompletionV1 done{};
      done.kind=request.kind;
      done.request_id=request.id;
      done.authority_generation=request.authority_generation;
      // Request-local only. Never carry authority into the next command.
      bool observed_completion=false;
      const bool route_read=routing && route_outbox && request.route_permit && config_.route;
      if (!(route_read ? before_route_read() : correction_authority_current())) {
        done.status=PartitionStorageCompletionStatusV1::Unavailable;
        faulted_.store(true,std::memory_order_release);
      } else if (request.kind==PartitionStorageRequestKindV1::CorrectionIngress) {
        done.status=complete_correction(request,done);
        if (done.status==PartitionStorageCompletionStatusV1::Unavailable)
          faulted_.store(true,std::memory_order_release);
      } else if (request.kind==PartitionStorageRequestKindV1::CausalCommand) {
        const bool source_ready=
            predecessor_matches(predecessor.fd,config_.grc1_path,
                                config_.binding) &&
            source_authority_matches(manifest_,registry_,config_.binding,
                                     config_.ingress_path);
        if (!source_ready) {
          done.status=PartitionStorageCompletionStatusV1::Unavailable;
          faulted_.store(true,std::memory_order_release);
        } else if (const auto cut=source_cut_state(
            ingress,request.causal.ingress,genesis);
            cut!=SourceCutState::Exact) {
          done.status=cut==SourceCutState::Stale ?
              PartitionStorageCompletionStatusV1::CausalStaleCut :
              PartitionStorageCompletionStatusV1::Unavailable;
          if (cut==SourceCutState::Unavailable)
            faulted_.store(true,std::memory_order_release);
        } else {
          const auto write=grc2->append(request.causal);
          if (!write) {
            done.status=grc2->healthy() ?
                PartitionStorageCompletionStatusV1::CausalRejected :
                PartitionStorageCompletionStatusV1::Unavailable;
            if (!grc2->healthy())
              faulted_.store(true,std::memory_order_release);
          } else if (!anchor->witness_write(*write) ||
                     !correction_authority_current() ||
                     source_cut_state(ingress,request.causal.ingress,
                                      genesis)!=SourceCutState::Exact ||
                     !source_authority_matches(manifest_,registry_,
                                               config_.binding,
                                               config_.ingress_path) ||
                     !predecessor_matches(predecessor.fd,
                                          config_.grc1_path,config_.binding)) {
            done.status=PartitionStorageCompletionStatusV1::Unavailable;
            faulted_.store(true,std::memory_order_release);
          } else {
            done.status=PartitionStorageCompletionStatusV1::CausalDurable;
            done.causal_ack=*write;
          }
        }
      } else if (routing) {
        if (!route_read) {
          done.status=PartitionStorageCompletionStatusV1::RouteUnavailable;
        } else if (request.kind==PartitionStorageRequestKindV1::RouteReady) {
          const auto enqueue=[&] {
            return request.fenced_common_candidate ?
                route_outbox->enqueue_fenced_common_plugin_ready(request.id,
                    *request.route_permit,request.candidate_index,
                    request.expected_session) :
                request.common_candidate && request.raw_candidate ?
                route_outbox->enqueue_common_plugin_ready(request.id,
                    *request.route_permit,request.candidate_index,
                    request.expected_session,*request.common_candidate,
                    *request.raw_candidate) :
                request.promoted_candidate && request.raw_candidate ?
                route_outbox->enqueue_promoted_ready(request.id,
                    *request.route_permit,request.candidate_index,
                    request.expected_session,*request.promoted_candidate,
                    *request.raw_candidate) :
                route_outbox->enqueue_ready(request.id,*request.route_permit,
                    request.candidate_index,request.expected_session,
                    request.live_candidate ? &*request.live_candidate : nullptr);
          };
          auto result=enqueue();
          // Appended includes a fresh post-commit quorum read followed by
          // complete active WAL, cut and witness validation. Replay and
          // rotation still take the separate completion path.
          observed_completion=tiered_completion && result==ems::Gro2ReadyStatusV1::Appended;
          if (result==ems::Gro2ReadyStatusV1::SegmentFull && can_rotate)
            result=rotate_route() ? enqueue() : ems::Gro2ReadyStatusV1::IoError;
          done.status=result==ems::Gro2ReadyStatusV1::Appended ||
                              result==ems::Gro2ReadyStatusV1::Replay ?
              PartitionStorageCompletionStatusV1::RouteReady :
              result==ems::Gro2ReadyStatusV1::IoError ?
              PartitionStorageCompletionStatusV1::RouteIoError :
              PartitionStorageCompletionStatusV1::RouteUnavailable;
        } else {
          // For this private process adapter before_route_read checks only
          // owner state and generation. A callback doing I/O cannot share it.
          const auto result=route_outbox->claim_fresh_impl(
              request.id,*request.route_permit,request.candidate_index,
              request.expected_session,*config_.route->gateway_queue,
              route_publication_authority,local_quorum_guard,signal);
          done.status=result==ems::Gro2ClaimStatusV1::Claimed ?
              PartitionStorageCompletionStatusV1::RouteClaimed :
              result==ems::Gro2ClaimStatusV1::AlreadyUnknown ?
              PartitionStorageCompletionStatusV1::RouteAlreadyUnknown :
              result==ems::Gro2ClaimStatusV1::Backpressure ?
              PartitionStorageCompletionStatusV1::RouteBackpressure :
              result==ems::Gro2ClaimStatusV1::IoError ?
              PartitionStorageCompletionStatusV1::RouteIoError :
              PartitionStorageCompletionStatusV1::RouteUnavailable;
        }
        // RouteUnavailable can also mean a business rejection. Preserve the
        // original local storage error even when a retry would succeed.
        if (route_outbox && route_outbox->wal_ && route_outbox->wal_->verification_failed())
          done.status=PartitionStorageCompletionStatusV1::RouteIoError;
        // A lost response during a proof recheck must stop this owner, even
        // when the outbox rejected the claim before publishing the reservation.
        if (process_backend && done.status==PartitionStorageCompletionStatusV1::RouteUnavailable &&
            !retained_route_current())
          done.status=PartitionStorageCompletionStatusV1::RouteIoError;
        if (done.status==PartitionStorageCompletionStatusV1::RouteIoError)
          faulted_.store(true,std::memory_order_release);
      } else {
        execution::AsyncIngressCompletionV1 ingress_done{};
        ingress_done.report=request.report;
        ingress_done.economic=
            request.kind==PartitionStorageRequestKindV1::EconomicIngress;
        const bool new_sequence_over_capacity=
            ingress.last_durable_sequence()>=config_.recovery_capacity &&
            request.report.envelope.producer_sequence>
                ingress.last_durable_sequence();
        if (new_sequence_over_capacity) {
          ingress_done.result={execution::IngressAppendStatus::Invalid,
                               execution::AckLevel::TransportAccepted,
                               execution::AppendStatus::Invalid};
        } else if (ingress_done.economic) {
          const bool fresh=request.report.envelope.producer_sequence>
              ingress.last_durable_sequence();
          std::optional<trading_sim::BoundTradeV1> candidate;
          if (route_outbox && fresh) {
            const BackgroundIngressResolverV1 resolver(
                *route_outbox,manifest_,registry_);
            candidate=resolver.bind_candidate_trade(request.report);
          }
          const auto intent=fresh && candidate && prepare_fill &&
                  ingress.can_append_fresh_trade(request.report)
              ? prepare_fill(*candidate) : std::nullopt;
          const auto fill_image=intent ?
              encode_fill_report(request.report,genesis.stream.epoch) : std::nullopt;
          if (fresh && source_witness.pending_fill() &&
              source_witness.pending_fill()!=intent) {
            ingress_done.result={execution::IngressAppendStatus::Invalid,
                                 execution::AckLevel::TransportAccepted,
                                 execution::AppendStatus::Invalid};
          } else if (route_outbox && fresh && !candidate) {
            ingress_done.result=ingress.quarantine_trade(request.report);
          } else if (fresh && prepare_fill && !intent) {
            ingress_done.result={execution::IngressAppendStatus::Invalid,
                                 execution::AckLevel::TransportAccepted,
                                 execution::AppendStatus::Invalid};
          } else if (intent && (!fill_image ||
                                !source_witness.prepare_fill(*intent,*fill_image) ||
                                config_.hooks.fail_after_fill_intent)) {
            ingress_done.result={execution::IngressAppendStatus::IoError,
                                 execution::AckLevel::TransportAccepted,
                                 execution::AppendStatus::Invalid};
          } else {
            ingress_done.result=ingress.commit_durable(request.report);
          }
          if (ingress_done.result.status==
                  execution::IngressAppendStatus::DurableCommitted &&
              ingress_done.result.ack==execution::AckLevel::DurableCommitted)
            ingress_done.result=ingress.apply_committed();
        } else if (source_witness.pending_fill() &&
                   request.report.envelope.producer_sequence>ingress.last_durable_sequence()) {
          ingress_done.result={execution::IngressAppendStatus::Invalid,
                               execution::AckLevel::TransportAccepted,
                               execution::AppendStatus::Invalid};
        } else {
          ingress_done.result=ingress.append_non_economic(
              request.report.envelope);
        }
        const auto& result=ingress_done.result;
        const bool classified=result.ack==execution::AckLevel::BusinessApplied &&
            (ingress_done.economic ?
                result.status==execution::IngressAppendStatus::BusinessApplied &&
                    result.business_status==execution::AppendStatus::Added :
                result.status==
                    execution::IngressAppendStatus::ClassifiedNonEconomic);
        if (classified) {
          const auto cut=ingress.validated_complete_prefix_cut();
          const auto file=ingress.file_identity();
          if (!cut || !file ||
              cut->sequence!=request.report.envelope.producer_sequence ||
              file->device!=genesis.file.device ||
              file->inode!=genesis.file.inode) {
            done.status=PartitionStorageCompletionStatusV1::Unavailable;
            faulted_.store(true,std::memory_order_release);
          } else {
            const trading_sim::Grc2IngressCutV1 witnessed_cut{
                genesis.stream,*file,cut->sequence,cut->byte_size,
                cut->crc32};
            ingress_done.status=ingress_done.economic ?
                execution::AsyncIngressCompletionStatusV1::BusinessApplied :
                execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic;
            ingress_done.cut=execution::AsyncIngressSourceCutV1{
                genesis.stream,*file,*cut};
            bool reconciled=true;
            if (ingress_done.economic && apply_fill) {
              BackgroundIngressResolverV1 resolver(*route_outbox,manifest_,registry_);
              const auto route=resolver.resolve(ingress_done);
              reconciled=!config_.hooks.fail_before_fill_reconcile &&
                  route.event && route.event->trade_ &&
                  apply_fill(*route.event->trade_) &&
                  verify_fill(*route.event->trade_) &&
                  refresh_correction_prefixes(std::nullopt);
            }
            if (!reconciled || !source_witness.append(witnessed_cut) ||
                source_cut_state(ingress,witnessed_cut,genesis)!=
                    SourceCutState::Exact) {
              ingress_done.status=execution::AsyncIngressCompletionStatusV1::Unavailable;
              ingress_done.cut.reset();
              done.status=PartitionStorageCompletionStatusV1::Unavailable;
              faulted_.store(true,std::memory_order_release);
            } else {
              done.status=ingress_done.economic ?
                  PartitionStorageCompletionStatusV1::IngressApplied :
                  PartitionStorageCompletionStatusV1::IngressNoEconomic;
            }
          }
        } else if (result.status==execution::IngressAppendStatus::Replay &&
                   result.ack==execution::AckLevel::BusinessApplied) {
          ingress_done.status=execution::AsyncIngressCompletionStatusV1::Replay;
          done.status=PartitionStorageCompletionStatusV1::IngressReplay;
        } else if (result.ack==execution::AckLevel::DurableCommitted ||
                   !ingress.healthy() ||
                   result.status==execution::IngressAppendStatus::IoError ||
                   result.status==execution::IngressAppendStatus::NotHealthy ||
                   result.status==execution::IngressAppendStatus::BusinessPending) {
          ingress_done.status=
              result.status==execution::IngressAppendStatus::RawDurable ?
                  execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified :
                  execution::AsyncIngressCompletionStatusV1::Unavailable;
          done.status=PartitionStorageCompletionStatusV1::Unavailable;
          faulted_.store(true,std::memory_order_release);
        } else {
          ingress_done.status=execution::AsyncIngressCompletionStatusV1::Rejected;
          done.status=PartitionStorageCompletionStatusV1::IngressRejected;
        }
        done.ingress=ingress_done;
        if (route_outbox &&
            (done.status==PartitionStorageCompletionStatusV1::IngressApplied ||
             done.status==
                 PartitionStorageCompletionStatusV1::IngressNoEconomic)) {
          BackgroundIngressResolverV1 resolver(
              *route_outbox,manifest_,registry_);
          const auto resolved=resolver.resolve(ingress_done);
          if (resolved.status==ResolveStatusV1::Resolved &&
              resolved.event) {
            done.resolved=*resolved.event;
            // For a process-owned economic report, the resolver ends in a
            // fresh Unknown Plan check after external evidence. Matching
            // the trade and constructing the completion are value-only.
            observed_completion=tiered_completion && ingress_done.economic &&
                done.status==PartitionStorageCompletionStatusV1::IngressApplied &&
                done.resolved->trade_.has_value();
          } else {
            done.status=PartitionStorageCompletionStatusV1::Unavailable;
            faulted_.store(true,std::memory_order_release);
          }
        }
      }
      if ((request.kind==PartitionStorageRequestKindV1::EconomicIngress ||
           request.kind==PartitionStorageRequestKindV1::CorrectionIngress) &&
          done.resolved && config_.hooks.pause_after_ingress_resolution) {
        // Sample before notifying the injector. It may finish changing
        // authority and release the pause before our first loop test.
        if (config_.hooks.pause_after_ingress_resolution->load(std::memory_order_acquire))
          observed_completion=false;
        if (config_.hooks.ingress_resolution_entered)
          config_.hooks.ingress_resolution_entered->store(
              true,std::memory_order_release);
        while (config_.hooks.pause_after_ingress_resolution->load(
                   std::memory_order_acquire)) {
          observed_completion=false;
          std::this_thread::yield();
        }
      }
      using Completion=PartitionStorageCompletionStatusV1;
      const bool route_observed=done.status==Completion::RouteReady ||
          done.status==Completion::RouteAlreadyUnknown;
      const bool routed_completion=route_observed ||
          (request.kind==PartitionStorageRequestKindV1::EconomicIngress &&
           done.status==Completion::IngressApplied);
      const auto completion_current=[&] {
        if (!observed_completion)
          return correction_authority_current(process_backend && routed_completion);
        return routed_completion && before_route_read() &&
            route_outbox->candidate_source_active() &&
            route_outbox->process_store_->completion_link_current();
      };
      if ((done.status==Completion::IngressApplied ||
           done.status==Completion::IngressNoEconomic ||
           done.status==Completion::IngressReplay || route_observed) &&
          (!completion_current() ||
           (request.kind==PartitionStorageRequestKindV1::EconomicIngress &&
            done.status==Completion::IngressApplied && verify_fill &&
            (!done.resolved || !done.resolved->trade_ ||
             !verify_fill(*done.resolved->trade_))) ||
           (request.kind==PartitionStorageRequestKindV1::CorrectionIngress &&
            done.status==Completion::IngressApplied && !active_route_current()) ||
           (routed_completion && !process_backend && !retained_route_current()))) {
        done.status=Completion::Unavailable;
        done.ingress.reset();
        done.resolved.reset();
        faulted_.store(true,std::memory_order_release);
      }
      if (request.kind==PartitionStorageRequestKindV1::EconomicIngress &&
          done.status==Completion::IngressApplied && verify_fill &&
          done.resolved && !durable_corrections.empty())
        done.correction_evidence=publish_correction_snapshot();
      if (done.status==PartitionStorageCompletionStatusV1::Unavailable &&
          request.authority_generation &&
          (request.kind==PartitionStorageRequestKindV1::EconomicIngress ||
           request.kind==PartitionStorageRequestKindV1::NonEconomicIngress ||
           request.kind==PartitionStorageRequestKindV1::CorrectionIngress ||
           request.kind==PartitionStorageRequestKindV1::CausalCommand))
        done.revocation=IngressAuthorityRevocationV1{
            genesis.stream,genesis.file,request.authority_generation};
      const bool publish_fill=verify_fill &&
          request.kind==PartitionStorageRequestKindV1::EconomicIngress &&
          done.status==Completion::IngressApplied;
      published_fill=publish_fill ? done.resolved : std::nullopt;
      if (publish_fill || (request.kind==PartitionStorageRequestKindV1::CorrectionIngress &&
                           done.status==Completion::IngressApplied))
        ingress_handoff_.store(IngressHandoff::Published,std::memory_order_release);
      completions_[completion_tail%completions_.size()]=done;
      if (route_timing)
        route_timing(config_.hooks.route_timing_context,request.kind,request.id,
            PartitionRouteTimingStageV1::CompletionPublishing);
      {
        RouteStorageFaultV1::Publication publication(signal);
        // stop() records the still-inflight request as unresolved.
        if (!publication) return;
        completion_tail_.store(completion_tail+1,std::memory_order_release);
      }
      if (publish_fill && config_.hooks.fill_completion_enqueued)
        config_.hooks.fill_completion_enqueued->store(true,std::memory_order_release);
      inflight_id_.store(0,std::memory_order_release);
      if (faulted()) return;
    }
  } catch (...) {
    faulted_.store(true,std::memory_order_release);
    if (!startup_done_.load(std::memory_order_acquire)) {
      start_status_.store(PartitionStorageStartStatusV1::SourceUnavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
    }
  }
}

} // namespace gtrader::execution_projection
