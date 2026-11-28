#include <gtrader/ems/async_grc1_outbox_worker_v1.hpp>

#include <limits>

namespace gtrader::ems {

AsyncGrc1OutboxWorkerV1::AsyncGrc1OutboxWorkerV1(
    std::filesystem::path gro2_path,std::filesystem::path grc1_path,
    GatewayClaimQueueV1& claims,std::size_t request_capacity,
    std::size_t completion_capacity,
    std::vector<std::shared_ptr<const AsyncOutboxEvidenceV1>> evidence,
    AsyncOutboxWorkerHooksV1 hooks)
    :gro2_path_(std::move(gro2_path)),grc1_path_(std::move(grc1_path)),
     claims_(claims),hooks_(hooks),evidence_(std::move(evidence)) {
  if (gro2_path_.empty() || grc1_path_.empty() || !request_capacity ||
      !completion_capacity || evidence_.empty() ||
      request_capacity>std::numeric_limits<std::uint64_t>::max()/2 ||
      completion_capacity>std::numeric_limits<std::uint64_t>::max()/2)
    return;
  for (const auto& item:evidence_)
    if (!item || !item->valid()) return;
  requests_.resize(request_capacity);
  completions_.resize(completion_capacity);
  unresolved_.reserve(request_capacity+1);
  valid_=true;
}
AsyncGrc1OutboxWorkerV1::~AsyncGrc1OutboxWorkerV1() { stop(); }

void AsyncGrc1OutboxWorkerV1::run() noexcept {
  try {
    if (!claims_.bind_producer()) {
      startup_done_.store(true,std::memory_order_release);
      return;
    }
    DurableGrc1RouteOutboxV1 outbox(gro2_path_,grc1_path_,
        Gro2WalOpenModeV1::CreateIfMissing,hooks_.sync,
        hooks_.pause_before_gateway_publish,
        hooks_.entered_before_gateway_publish);
    const bool healthy=outbox.healthy();
    ready_.store(healthy,std::memory_order_release);
    startup_done_.store(true,std::memory_order_release);
    if (!healthy) return;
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
      if (head==tail) {
        std::this_thread::yield();
        continue;
      }
      if (hooks_.pause_before_pop &&
          hooks_.pause_before_pop->load(std::memory_order_acquire)) {
        std::this_thread::yield();
        continue;
      }
      const auto request=*requests_[head%requests_.size()];
      requests_[head%requests_.size()].reset();
      inflight_plan_id_.store(request.plan_id,std::memory_order_release);
      request_head_.store(head+1,std::memory_order_release);
      AsyncOutboxCompletionV1 completion;
      completion.plan_id=request.plan_id;
      const auto& evidence=*evidence_[request.evidence_index];
      const auto& journals=evidence.journals();
      if (const auto* cut=std::get_if<
              trading_sim::VerifiedRiskOmsCutV1>(&request.credential)) {
        completion.ready=outbox.enqueue_ready(request.plan_id,*cut,
            journals.reference(),journals.decisions(),evidence.candidate(),
            journals.manifest(),journals.registry(),journals.sources(),
            request.expected_venue_session_id);
        if (completion.ready==Gro2ReadyStatusV1::Appended ||
            completion.ready==Gro2ReadyStatusV1::Replay)
          completion.claim=outbox.claim_fresh(request.plan_id,*cut,
              journals.reference(),journals.decisions(),
              evidence.candidate(),journals.manifest(),
              journals.registry(),journals.sources(),
              evidence.gate(),claims_,request.expected_venue_session_id);
      } else {
        const auto& receipt=std::get<
            trading_sim::ReplayedRiskOmsReceiptV1>(request.credential);
        completion.claim=outbox.claim_recovered(request.plan_id,receipt,
            journals.reference(),journals.decisions(),evidence.candidate(),
            journals.manifest(),journals.registry(),journals.sources(),
            evidence.gate(),claims_,request.expected_venue_session_id);
      }
      completions_[completion_tail%completions_.size()]=completion;
      completion_tail_.store(completion_tail+1,std::memory_order_release);
      inflight_plan_id_.store(0,std::memory_order_release);
      if (!outbox.healthy()) {
        faulted_.store(true,std::memory_order_release);
        return;
      }
    }
  } catch (...) {
    faulted_.store(true,std::memory_order_release);
    startup_done_.store(true,std::memory_order_release);
  }
}

AsyncOutboxStartStatusV1 AsyncGrc1OutboxWorkerV1::start() noexcept {
  if (!valid_) return AsyncOutboxStartStatusV1::InvalidConfig;
  if (submit_state_.load(std::memory_order_acquire)&1U)
    return AsyncOutboxStartStatusV1::Stopped;
  if (ever_started_) return AsyncOutboxStartStatusV1::AlreadyStarted;
  ever_started_=true;
  try {
    worker_=std::thread([this] { run(); });
  } catch (...) {
    return AsyncOutboxStartStatusV1::ThreadError;
  }
  while (!startup_done_.load(std::memory_order_acquire))
    std::this_thread::yield();
  return ready_.load(std::memory_order_acquire) ?
      AsyncOutboxStartStatusV1::Ready :
      AsyncOutboxStartStatusV1::Unavailable;
}

bool AsyncGrc1OutboxWorkerV1::bind_owner() noexcept {
  if (!valid_ || owner_bound_) return false;
  owner_=std::this_thread::get_id();
  owner_bound_=true;
  return true;
}

AsyncOutboxSubmitStatusV1 AsyncGrc1OutboxWorkerV1::submit_fresh(
    std::uint64_t plan_id,
    const trading_sim::VerifiedRiskOmsCutV1& cut,
    std::size_t evidence_index,
    std::uint64_t expected_venue_session_id) noexcept {
  return enqueue(Request{plan_id,cut,evidence_index,
                         expected_venue_session_id});
}

AsyncOutboxSubmitStatusV1 AsyncGrc1OutboxWorkerV1::submit_recovered(
    std::uint64_t plan_id,
    const trading_sim::ReplayedRiskOmsReceiptV1& receipt,
    std::size_t evidence_index,
    std::uint64_t expected_venue_session_id) noexcept {
  return enqueue(Request{plan_id,receipt,evidence_index,
                         expected_venue_session_id});
}

AsyncOutboxSubmitStatusV1 AsyncGrc1OutboxWorkerV1::enqueue(
    Request request) noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return AsyncOutboxSubmitStatusV1::WrongThread;
  std::uint32_t state=submit_state_.load(std::memory_order_acquire);
  for (;;) {
    if (state&1U) return AsyncOutboxSubmitStatusV1::NotReady;
    if (submit_state_.compare_exchange_weak(state,state+2U,
            std::memory_order_acq_rel)) break;
  }
  const auto finish=[&](AsyncOutboxSubmitStatusV1 status) {
    submit_state_.fetch_sub(2U,std::memory_order_release);
    return status;
  };
  if (!request.plan_id)
    return finish(AsyncOutboxSubmitStatusV1::InvalidPlan);
  if (request.evidence_index>=evidence_.size())
    return finish(AsyncOutboxSubmitStatusV1::InvalidEvidence);
  if (!ready_.load(std::memory_order_acquire) ||
      stop_requested_.load(std::memory_order_acquire) || faulted())
    return finish(AsyncOutboxSubmitStatusV1::NotReady);
  const auto tail=request_tail_.load(std::memory_order_relaxed);
  if (tail==std::numeric_limits<std::uint64_t>::max())
    return finish(AsyncOutboxSubmitStatusV1::Backpressure);
  const auto head=request_head_.load(std::memory_order_acquire);
  if (tail-head>=requests_.size())
    return finish(AsyncOutboxSubmitStatusV1::Backpressure);
  requests_[tail%requests_.size()].emplace(std::move(request));
  if (hooks_.entered_before_publish)
    hooks_.entered_before_publish->store(true,std::memory_order_release);
  while (hooks_.pause_before_publish &&
         hooks_.pause_before_publish->load(std::memory_order_acquire))
    std::this_thread::yield();
  request_tail_.store(tail+1,std::memory_order_release);
  return finish(AsyncOutboxSubmitStatusV1::Accepted);
}

std::optional<AsyncOutboxCompletionV1>
AsyncGrc1OutboxWorkerV1::try_poll() noexcept {
  if (!owner_bound_ || owner_!=std::this_thread::get_id())
    return std::nullopt;
  const auto head=completion_head_.load(std::memory_order_relaxed);
  const auto tail=completion_tail_.load(std::memory_order_acquire);
  if (head==tail) return std::nullopt;
  const auto completion=completions_[head%completions_.size()];
  completion_head_.store(head+1,std::memory_order_release);
  return completion;
}

void AsyncGrc1OutboxWorkerV1::stop() noexcept {
  if (stop_joined_) return;
  submit_state_.fetch_or(1U,std::memory_order_acq_rel);
  while (submit_state_.load(std::memory_order_acquire)!=1U)
    std::this_thread::yield();
  stop_requested_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  const auto inflight=inflight_plan_id_.load(std::memory_order_acquire);
  if (inflight) unresolved_.push_back(inflight);
  const auto head=request_head_.load(std::memory_order_acquire);
  const auto tail=request_tail_.load(std::memory_order_acquire);
  for (auto at=head;at<tail;++at)
    unresolved_.push_back(requests_[at%requests_.size()]->plan_id);
  stop_joined_=true;
}

} // namespace gtrader::ems
