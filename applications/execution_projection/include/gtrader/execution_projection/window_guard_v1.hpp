#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <unistd.h>

namespace gtrader { namespace execution_projection {

// Offline receiver. A trusted coordinator provisions one immutable window
// to one process incarnation over an ordered authenticated control channel.
// A local deadline is set BEFORE sending the poll, never by a remote clock.
// Only one control thread may call poll, apply or disconnect. The hot paths
// only observe the atomic deadline. This is not a durable ownership grant.
class WindowGuardV1 {
public:
  typedef std::uint64_t Word;
  typedef std::array<Word,15> Binding; // full MemoryScopeV1, base, count
  struct Observation {
    Binding binding;
    Word incarnation,challenge,term,revision,cut,recovery;
    bool allowed;
  };
private:
  const Binding binding_;
  const Word incarnation_,ttl_;
  const pid_t process_;
  std::atomic<Word> deadline_;
  Word pending_,requested_,term_,revision_,cut_,recovery_;
  bool armed_,blocked_;
  static Word now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
  }
public:
  WindowGuardV1(Binding binding,Word instance,Word ttl_ns)
      :binding_(binding),incarnation_(instance),ttl_(ttl_ns),process_(::getpid()),
       deadline_(0),pending_(0),requested_(0),term_(0),revision_(0),cut_(0),recovery_(0),
       armed_(false),blocked_(false) {}
  // Cold handoff only, serialized with poll/apply/disconnect on BOTH
  // guards. An ordinary heartbeat or a new process ID cannot mint a cut.
  bool supersedes(const WindowGuardV1& old) const noexcept {
    return process_==old.process_ && incarnation_>old.incarnation_ &&
           binding_==old.binding_ && term_>=old.term_ && cut_>old.cut_ &&
           recovery_==revision_ && recovery_>old.revision_ && permits();
  }
  const Binding& binding() const {return binding_;}
  bool permits() const noexcept {
    const Word until=deadline_.load(std::memory_order_acquire);
    return until && process_==::getpid() && now()<until;
  }
  void disconnect() {
    deadline_.store(0,std::memory_order_release);
    requested_=0;
    blocked_=true;
  }
  Word poll() {
    if (!incarnation_ || !binding_[14] || !ttl_ || ttl_>1000000000ULL ||
        pending_==UINT64_MAX || process_!=::getpid()) {disconnect();return 0;}
    if (requested_ || (armed_ && !permits())) disconnect();
    requested_=now();
    return ++pending_;
  }
  bool apply(const Observation& o) {
    const auto at=now();
    if (process_!=::getpid() || !requested_ || o.binding!=binding_ ||
        o.incarnation!=incarnation_ || o.challenge!=pending_ || !o.term ||
        !o.revision || !o.cut || o.term<term_ || o.revision<revision_ ||
        o.cut<cut_ || o.recovery<recovery_ || o.recovery>o.revision ||
        (o.revision==revision_ && (o.cut!=cut_ || o.recovery!=recovery_)) ||
        at<requested_ || at-requested_>=ttl_) {
      disconnect();
      return false;
    }
    const Word until=requested_+ttl_;
    requested_=0;
    const bool stopped=blocked_ || (armed_ && at>=deadline_.load(std::memory_order_acquire));
    const bool fresh=revision_!=0 && o.recovery>recovery_ && o.recovery>revision_ && o.cut>cut_;
    term_=o.term;
    revision_=o.revision;
    cut_=o.cut;
    recovery_=o.recovery;
    if (!o.allowed || until<=at || (stopped && !fresh)) {
      disconnect();
      return false;
    }
    armed_=true;
    blocked_=false;
    deadline_.store(until,std::memory_order_release);
    return true;
  }
};
}} // namespace gtrader::execution_projection
