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

} // namespace gtrader::runtime
