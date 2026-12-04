#include <gtrader/execution/async_ingress_worker_v1.hpp>

#include <algorithm>
#include <limits>
#include <utility>

namespace gtrader::execution {
namespace {
bool valid_capacity(std::size_t value) noexcept {
  return value>=1 && value<=65536;
}
bool matches(const runtime::EventEnvelopeV1& envelope,
             IngressStreamV1 stream) noexcept {
  return envelope.valid() && envelope.tenant_id==stream.tenant_id &&
      envelope.producer_id==stream.producer_id &&
      envelope.partition_key==stream.partition_key;
}
}

AsyncIngressWorkerV1::AsyncIngressWorkerV1(
    std::filesystem::path path,IngressStreamV1 stream,
    IngressFileIdentityV1 expected_file,std::size_t request_capacity,
    std::size_t completion_capacity,std::size_t recovery_capacity,
    AsyncIngressWorkerHooksV1 hooks)
    :path_(std::move(path)),stream_(stream),expected_file_(expected_file),
     hooks_(std::move(hooks)),
     valid_(!path_.empty() &&
            (!hooks_.strict_economic_admission || hooks_.admit_economic) &&
            (!hooks_.verify_reconciliation || hooks_.strict_economic_admission) &&
            stream.tenant_id && stream.producer_id &&
            stream.partition_key && stream.epoch && expected_file.device &&
            expected_file.inode && valid_capacity(request_capacity) &&
            valid_capacity(completion_capacity) &&
            valid_capacity(recovery_capacity)) {
  if (!valid_) return;
  requests_.resize(request_capacity);
  completions_.resize(completion_capacity);
  recovered_.reserve(recovery_capacity);
  unresolved_.reserve(request_capacity+completion_capacity+1);
}

AsyncIngressWorkerV1::~AsyncIngressWorkerV1() { stop(); }

AsyncIngressStartStatusV1 AsyncIngressWorkerV1::start() noexcept {
  if (!valid_) return AsyncIngressStartStatusV1::InvalidConfig;
  if (ever_started_ || submission_.closed())
    return AsyncIngressStartStatusV1::AlreadyStarted;
  ever_started_=true;
  try {
    worker_=std::thread([this] { run(); });
  } catch (...) {
    return AsyncIngressStartStatusV1::ThreadError;
  }
  while (!startup_done_.load(std::memory_order_acquire))
    std::this_thread::yield();
  const auto status=start_status_.load(std::memory_order_acquire);
  if (status!=AsyncIngressStartStatusV1::Ready) stop();
  return status;
}

bool AsyncIngressWorkerV1::bind_owner() noexcept {
  if (!valid_ || owner_bound_ ||
      start_status_.load(std::memory_order_acquire)!=
          AsyncIngressStartStatusV1::Ready ||
      !ready_.load(std::memory_order_acquire)) return false;
  owner_=std::this_thread::get_id();
  owner_bound_=true;
  return true;
}

AsyncIngressSubmitStatusV1 AsyncIngressWorkerV1::try_submit_trade(
    const TradeReportV1& report) noexcept {
  return enqueue({report,true,{}});
}

AsyncIngressSubmitStatusV1 AsyncIngressWorkerV1::try_submit_non_economic(
    const runtime::EventEnvelopeV1& envelope) noexcept {
  TradeReportV1 report{};
  report.envelope=envelope;
  return enqueue({report,false,{}});
}

AsyncIngressSubmitStatusV1 AsyncIngressWorkerV1::try_submit_cancel(
    const contracts::ExternalCancelConfirmedV1& fact) noexcept {
  if ((!hooks_.verify_cancel_convergence && !hooks_.make_cancel_verifier) ||
      !fact.valid())
    return AsyncIngressSubmitStatusV1::Invalid;
  TradeReportV1 report{};
  report.envelope=fact.envelope;
  return enqueue({report,false,fact});
}

AsyncIngressSubmitStatusV1 AsyncIngressWorkerV1::enqueue(
    Request request) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return AsyncIngressSubmitStatusV1::WrongThread;
  const auto ticket=submission_.try_enter();
  if (!ticket) return AsyncIngressSubmitStatusV1::NotReady;
  if (!matches(request.report.envelope,stream_))
    return AsyncIngressSubmitStatusV1::Invalid;
  if (!ready_.load(std::memory_order_acquire) ||
      stop_requested_.load(std::memory_order_acquire) || faulted())
    return AsyncIngressSubmitStatusV1::NotReady;
  const auto tail=request_tail_.load(std::memory_order_relaxed);
  if (tail==std::numeric_limits<std::uint64_t>::max())
    return AsyncIngressSubmitStatusV1::Backpressure;
  const auto head=request_head_.load(std::memory_order_acquire);
  if (tail-head>=requests_.size())
    return AsyncIngressSubmitStatusV1::Backpressure;
  requests_[tail%requests_.size()].emplace(request);
  request_tail_.store(tail+1,std::memory_order_release);
  return AsyncIngressSubmitStatusV1::TransportAccepted;
}

std::optional<AsyncIngressCompletionV1>
AsyncIngressWorkerV1::try_poll() noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return std::nullopt;
  const auto head=completion_head_.load(std::memory_order_relaxed);
  const auto tail=completion_tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  const auto result=completions_[head%completions_.size()];
  completion_head_.store(head+1,std::memory_order_release);
  return result;
}

std::size_t AsyncIngressWorkerV1::pending_completions() const noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id()) return 0;
  const auto head=completion_head_.load(std::memory_order_acquire);
  const auto tail=completion_tail_.load(std::memory_order_acquire);
  return static_cast<std::size_t>(tail-head);
}

std::span<const RecoveredIngressEventV1>
AsyncIngressWorkerV1::recovered() const noexcept {
  if (faulted() || !startup_done_.load(std::memory_order_acquire) ||
      start_status_.load(std::memory_order_acquire)!=
          AsyncIngressStartStatusV1::Ready) return {};
  return recovered_;
}

std::optional<AsyncIngressSourceCutV1>
AsyncIngressWorkerV1::recovered_cut() const noexcept {
  if (faulted() || !startup_done_.load(std::memory_order_acquire) ||
      start_status_.load(std::memory_order_acquire)!=
          AsyncIngressStartStatusV1::Ready) return std::nullopt;
  return recovered_cut_;
}

std::span<const std::uint64_t>
AsyncIngressWorkerV1::unresolved_event_ids() const noexcept {
  return stop_joined_ ? std::span<const std::uint64_t>(unresolved_) :
                        std::span<const std::uint64_t>{};
}

void AsyncIngressWorkerV1::stop() noexcept {
  if (stop_joined_) return;
  submission_.close();
  while (!submission_.close_complete())
    std::this_thread::yield();
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  const auto completion_head=completion_head_.load(std::memory_order_acquire);
  const auto completion_tail=completion_tail_.load(std::memory_order_acquire);
  for (auto at=completion_head;at<completion_tail;++at)
    unresolved_.push_back(completions_[at%completions_.size()]
                              .report.envelope.event_id);
  const auto inflight=inflight_event_id_.load(std::memory_order_acquire);
  if (inflight) unresolved_.push_back(inflight);
  const auto head=request_head_.load(std::memory_order_acquire);
  const auto tail=request_tail_.load(std::memory_order_acquire);
  for (auto at=head;at<tail;++at)
    unresolved_.push_back(requests_[at%requests_.size()]->report.envelope.event_id);
  stop_joined_=true;
}

void AsyncIngressWorkerV1::run() noexcept {
  try {
    ExecutionIngressJournal journal(path_,stream_,hooks_.before_sync,
        IngressOpenMode::RecoverExisting,expected_file_,
        hooks_.strict_economic_admission ?
            std::function<bool(const TradeReportV1&)>(
                [this](const TradeReportV1& report) {
                  return hooks_.admit_economic(report)==
                      EconomicAdmissionStatusV1::Authorized;
                }) : std::function<bool(const TradeReportV1&)>{},
        hooks_.verify_reconciliation);
    if (!journal.healthy()) {
      recovered_unclassified_=journal.unclassified_raw_report();
      const auto recovery=journal.recovery_status();
      start_status_.store(
          recovery==JournalRecoveryStatus::UnclassifiedRaw ?
              AsyncIngressStartStatusV1::UnclassifiedRaw :
          recovery==JournalRecoveryStatus::WriterBusy ?
              AsyncIngressStartStatusV1::WriterBusy :
          recovery==JournalRecoveryStatus::SourceMismatch ?
              AsyncIngressStartStatusV1::SourceMismatch :
              AsyncIngressStartStatusV1::Unavailable,
          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const auto file=journal.file_identity();
    if (!file || file->device!=expected_file_.device ||
        file->inode!=expected_file_.inode) {
      start_status_.store(AsyncIngressStartStatusV1::SourceMismatch,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    AsyncIngressCancelVerifierV1 worker_cancel_verifier;
    if (hooks_.make_cancel_verifier) {
      try {
        worker_cancel_verifier=hooks_.make_cancel_verifier(journal);
      } catch (...) {
        worker_cancel_verifier={};
      }
      if (!worker_cancel_verifier) {
        start_status_.store(AsyncIngressStartStatusV1::Unavailable,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
    }
    const auto& verify_cancel_convergence=worker_cancel_verifier ?
        worker_cancel_verifier : hooks_.verify_cancel_convergence;
    const auto& verify_recovered_cancel=worker_cancel_verifier ?
        worker_cancel_verifier : hooks_.verify_recovered_cancel;
    if (!journal.raw_corrections().empty() || journal.gap_state() ||
        journal.quarantined_report() ||
        journal.last_classified_sequence()!=journal.last_durable_sequence()) {
      start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    const auto facts=journal.ledger().snapshot();
    const auto informational=journal.non_economic_snapshot();
    const auto cancels=journal.cancel_events_snapshot();
    if (!cancels.empty() && !verify_recovered_cancel) {
      start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (hooks_.strict_economic_admission) {
      for (const auto& report:facts) {
        // The final WAL check revalidates V9 witnesses. Ordinary and V8
        // records still require the legacy startup admission recheck.
        if (!journal.recovered_via_reconciliation(
                report.envelope.producer_sequence) &&
            hooks_.admit_economic(report)!=
                EconomicAdmissionStatusV1::Authorized) {
          start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
      }
    }
    if (facts.size()+informational.size()+cancels.size()>
        recovered_.capacity()) {
      start_status_.store(AsyncIngressStartStatusV1::CapacityExceeded,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    for (const auto& report:facts) recovered_.push_back({report,true,{}});
    for (const auto& envelope:informational) {
      TradeReportV1 report{};
      report.envelope=envelope;
      recovered_.push_back({report,false,{}});
    }
    for (const auto& [sequence,fact]:cancels) {
      TradeReportV1 report{};
      report.envelope=fact.envelope;
      report.envelope.producer_sequence=sequence;
      recovered_.push_back({report,false,fact});
    }
    std::sort(recovered_.begin(),recovered_.end(),
        [](const auto& a,const auto& b) {
          return a.report.envelope.producer_sequence<
                 b.report.envelope.producer_sequence;
        });
    for (std::size_t i=0;i<recovered_.size();++i) {
      if (!matches(recovered_[i].report.envelope,stream_) ||
          (i && (recovered_[i-1].report.envelope.producer_sequence==
                         std::numeric_limits<std::uint64_t>::max() ||
                  recovered_[i].report.envelope.producer_sequence!=
                      recovered_[i-1].report.envelope.producer_sequence+1))) {
        start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
    }
    if (hooks_.strict_economic_admission &&
        !journal.enable_strict_trade_admission()) {
      start_status_.store(AsyncIngressStartStatusV1::Unavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (!journal.validated_wal_cut() || (recovered_.empty() ?
          !journal.validated_empty_source_cut() :
          recovered_.back().report.envelope.producer_sequence!=
              journal.last_classified_sequence())) {
      start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    if (!recovered_.empty()) {
      const auto prefix=journal.validated_complete_prefix_cut();
      if (!prefix || prefix->sequence!=journal.last_durable_sequence()) {
        start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                            std::memory_order_release);
        startup_done_.store(true,std::memory_order_release);
        return;
      }
      recovered_cut_=AsyncIngressSourceCutV1{stream_,*file,*prefix};
      for (const auto& event:recovered_) {
        if (!event.cancel) continue;
        const auto cancel_prefix=journal.validated_classified_prefix_cut(
            event.report.envelope.producer_sequence);
        const auto before_file=journal.file_identity();
        if (!cancel_prefix || !verify_recovered_cancel ||
            !verify_recovered_cancel(*event.cancel,
                AsyncIngressSourceCutV1{stream_,*file,*cancel_prefix}) ||
            !journal.validated_wal_cut() ||
            !journal.validates_complete_prefix_cut(*cancel_prefix) ||
            !journal.path_identity_matches()) {
          start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
        const auto after_prefix=journal.validated_classified_prefix_cut(
            event.report.envelope.producer_sequence);
        const auto after_file=journal.file_identity();
        if (!before_file || !after_file || !after_prefix ||
            before_file->device!=after_file->device ||
            before_file->inode!=after_file->inode ||
            after_prefix->sequence!=cancel_prefix->sequence ||
            after_prefix->byte_size!=cancel_prefix->byte_size ||
            after_prefix->crc32!=cancel_prefix->crc32) {
          start_status_.store(AsyncIngressStartStatusV1::UnsupportedSource,
                              std::memory_order_release);
          startup_done_.store(true,std::memory_order_release);
          return;
        }
      }
    }
    start_status_.store(AsyncIngressStartStatusV1::Ready,
                        std::memory_order_release);
    ready_.store(true,std::memory_order_release);
    startup_done_.store(true,std::memory_order_release);

    while (!stop_requested_.load(std::memory_order_acquire)) {
      const auto completion_tail=completion_tail_.load(
          std::memory_order_relaxed);
      const auto completion_head=completion_head_.load(
          std::memory_order_acquire);
      if (completion_tail==std::numeric_limits<std::uint64_t>::max() ||
          completion_tail-completion_head>=completions_.size()) {
        std::this_thread::yield();
        continue;
      }
      const auto head=request_head_.load(std::memory_order_relaxed);
      const auto tail=request_tail_.load(std::memory_order_acquire);
      if (head==tail || (hooks_.pause_before_pop &&
          hooks_.pause_before_pop->load(std::memory_order_acquire))) {
        std::this_thread::yield();
        continue;
      }
      const auto request=*requests_[head%requests_.size()];
      requests_[head%requests_.size()].reset();
      inflight_event_id_.store(request.report.envelope.event_id,
                               std::memory_order_release);
      request_head_.store(head+1,std::memory_order_release);
      AsyncIngressCompletionV1 completion;
      completion.report=request.report;
      completion.economic=request.economic;
      if (hooks_.verify_reconciliation && !journal.validated_wal_cut()) {
        // Leave the default unavailable result without writing this request.
        faulted_.store(true,std::memory_order_release);
      } else if (request.economic) {
        if (hooks_.strict_economic_admission) {
          completion.result=journal.commit_raw_trade(request.report);
        } else {
          completion.result=journal.commit_durable(request.report);
        }
        if ((completion.result.status==IngressAppendStatus::RawDurable ||
             completion.result.status==IngressAppendStatus::DurableCommitted) &&
            completion.result.ack==AckLevel::DurableCommitted) {
          if (hooks_.entered_after_durable)
            hooks_.entered_after_durable->store(true,
                std::memory_order_release);
          while (hooks_.pause_after_durable &&
                 hooks_.pause_after_durable->load(std::memory_order_acquire) &&
                 !stop_requested_.load(std::memory_order_acquire))
            std::this_thread::yield();
          if (stop_requested_.load(std::memory_order_acquire)) return;
          if (hooks_.verify_reconciliation && !journal.validated_wal_cut()) {
            completion.result.status=IngressAppendStatus::AdmissionUnavailable;
          } else {
            completion.result=hooks_.strict_economic_admission ?
                journal.classify_raw_trade() : journal.apply_committed();
          }
        }
      } else if (request.cancel) {
        completion.cancel=request.cancel;
        completion.result=journal.append_cancel_confirmed(*request.cancel);
      } else {
        completion.result=journal.append_non_economic(
            request.report.envelope);
      }
      const auto& result=completion.result;
      const bool classified=
          result.ack==AckLevel::BusinessApplied &&
          (request.cancel ?
              (result.status==IngressAppendStatus::DurableCommitted ||
               result.status==IngressAppendStatus::Replay) :
          request.economic ?
              result.status==IngressAppendStatus::BusinessApplied &&
                  result.business_status==AppendStatus::Added :
              result.status==IngressAppendStatus::ClassifiedNonEconomic);
      if (classified) {
        const auto prefix=request.cancel ?
            journal.validated_classified_prefix_cut(
                request.cancel->envelope.producer_sequence) :
            journal.validated_complete_prefix_cut();
        const auto current_file=journal.file_identity();
        if (!prefix || !current_file ||
            current_file->device!=expected_file_.device ||
            current_file->inode!=expected_file_.inode ||
            prefix->sequence!=request.report.envelope.producer_sequence) {
          if (hooks_.verify_reconciliation)
            completion.result={IngressAppendStatus::AdmissionUnavailable,
                               AckLevel::DurableCommitted,
                               AppendStatus::Invalid};
          completion.status=AsyncIngressCompletionStatusV1::Unavailable;
          faulted_.store(true,std::memory_order_release);
        } else {
          completion.cut=AsyncIngressSourceCutV1{stream_,*current_file,
                                                *prefix};
          if (request.cancel) {
            const bool before=journal.validates_complete_prefix_cut(*prefix) &&
                verify_cancel_convergence(*request.cancel,*completion.cut);
            const auto after=journal.validated_classified_prefix_cut(
                request.cancel->envelope.producer_sequence);
            const auto after_file=journal.file_identity();
            if (!before || !after ||
                after->sequence!=prefix->sequence ||
                after->byte_size!=prefix->byte_size ||
                after->crc32!=prefix->crc32 || !after_file ||
                after_file->device!=current_file->device ||
                after_file->inode!=current_file->inode) {
              completion.status=AsyncIngressCompletionStatusV1::Unavailable;
              faulted_.store(true,std::memory_order_release);
            } else {
              completion.status=
                  AsyncIngressCompletionStatusV1::CancelConverged;
            }
          } else {
            completion.status=request.economic ?
                AsyncIngressCompletionStatusV1::BusinessApplied :
                AsyncIngressCompletionStatusV1::ClassifiedNoEconomic;
          }
        }
      } else if (result.status==IngressAppendStatus::Replay &&
                 result.ack==AckLevel::BusinessApplied) {
        if (hooks_.verify_reconciliation && !journal.validated_wal_cut()) {
          completion.result={};
          faulted_.store(true,std::memory_order_release);
        } else {
          completion.status=AsyncIngressCompletionStatusV1::Replay;
        }
      } else if (result.status==IngressAppendStatus::AdmissionUnavailable &&
                 result.ack==AckLevel::DurableCommitted &&
                 hooks_.strict_economic_admission) {
        completion.status=
            AsyncIngressCompletionStatusV1::RawDurableUnclassified;
        faulted_.store(true,std::memory_order_release);
      } else if (result.ack==AckLevel::DurableCommitted) {
        completion.status=AsyncIngressCompletionStatusV1::DurableUnapplied;
        faulted_.store(true,std::memory_order_release);
      } else if (!journal.healthy() ||
                 result.status==IngressAppendStatus::IoError ||
                 result.status==IngressAppendStatus::NotHealthy ||
                 result.status==IngressAppendStatus::BusinessPending) {
        completion.status=AsyncIngressCompletionStatusV1::Unavailable;
        faulted_.store(true,std::memory_order_release);
      } else {
        completion.status=AsyncIngressCompletionStatusV1::Rejected;
      }
      completions_[completion_tail%completions_.size()]=completion;
      completion_tail_.store(completion_tail+1,std::memory_order_release);
      inflight_event_id_.store(0,std::memory_order_release);
      if (faulted()) return;
    }
  } catch (...) {
    faulted_.store(true,std::memory_order_release);
    if (!startup_done_.load(std::memory_order_acquire)) {
      start_status_.store(AsyncIngressStartStatusV1::Unavailable,
                          std::memory_order_release);
      startup_done_.store(true,std::memory_order_release);
    }
  }
}

} // namespace gtrader::execution
