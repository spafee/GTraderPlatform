#pragma once

#include <sys/types.h>
#include <unistd.h>

namespace gtrader::runtime {

class ForkBoundOwnerV1 {
protected:
  const pid_t owner_pid_{::getpid()};
};

// Local offline serialization across threads and cooperating processes.
// Each outer guard opens a separate lock-file description; nested calls in
// the same thread reuse it. Kernel flock releases on close or process exit.
class RetirementPublicationFenceV1 {
  pid_t owner_pid_{};
public:
  explicit RetirementPublicationFenceV1(pid_t owner_pid=::getpid());
  ~RetirementPublicationFenceV1();
  RetirementPublicationFenceV1(const RetirementPublicationFenceV1&)=delete;
  RetirementPublicationFenceV1& operator=(
      const RetirementPublicationFenceV1&)=delete;
};

// Scheduling only. This never authorizes publication or replaces the
// exclusive retirement fence. Contention is reported without waiting.
class BaselineRefreshWindowV1 final {
  pid_t pid_{::getpid()};
  int descriptor_{-1};
public:
  enum class Use { Trading, Refresh };
  explicit BaselineRefreshWindowV1(Use);
  ~BaselineRefreshWindowV1();
  BaselineRefreshWindowV1(const BaselineRefreshWindowV1&)=delete;
  BaselineRefreshWindowV1& operator=(const BaselineRefreshWindowV1&)=delete;
  [[nodiscard]] bool acquired() const noexcept {
    return descriptor_>=0 && pid_==::getpid();
  }
};

} // namespace gtrader::runtime
