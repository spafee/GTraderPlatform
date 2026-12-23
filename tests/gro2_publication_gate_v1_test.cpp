#include "route_publication_gate_v1.hpp"
#include <cassert>
#include <sys/wait.h>
#include <unistd.h>

using Gate=gtrader::execution_projection::detail::RoutePublicationGateV1;

namespace {
void wait_success(pid_t child) {
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
}

void cross_process(bool admitted) {
  auto gate=Gate::create();
  assert(gate && gate->issue(1));
  if (admitted) assert(gate->enter(1));
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    const auto drained=gate->revoke();
    ::_exit(drained!=admitted && gate->vetoed() && !gate->issue(2) ? 0 : 1);
  }
  wait_success(child);
  assert(gate->vetoed() && !gate->enter(1));
  if (admitted) {
    assert(!gate->revoke() && !gate->leave(2) && !gate->revoke());
    assert(gate->leave(1));
  }
  assert(gate->revoke() && !gate->leave(1) && !gate->issue(2));
}
}

int main() {
  auto gate=Gate::create();
  assert(gate && !gate->issue(0) && !gate->issue(UINT64_MAX) &&
         !gate->enter(0) && !gate->enter(UINT64_MAX) && !gate->leave(0));
  for (std::uint64_t seq=1;seq<=100000;++seq) {
    assert(!gate->enter(seq) && !gate->issue(seq+1));
    assert(gate->issue(seq) && !gate->issue(seq) && !gate->issue(seq+1));
    assert(!gate->enter(seq-1) && !gate->enter(seq+1) && !gate->leave(seq));
    assert(gate->enter(seq) && !gate->enter(seq) && !gate->issue(seq+1));
    assert(gate->leave(seq) && !gate->leave(seq) && !gate->enter(seq));
  }
  assert(!gate->vetoed() && gate->revoke() && !gate->issue(100001));
  cross_process(false);
  cross_process(true);

  // An interrupted publisher cannot clear its own in-flight state.
  auto orphan=Gate::create();
  assert(orphan && orphan->issue(1));
  const auto child=::fork();
  assert(child>=0);
  if (!child) ::_exit(orphan->enter(1) ? 0 : 1);
  wait_success(child);
  assert(!orphan->revoke() && orphan->vetoed() && !orphan->issue(2) && !orphan->revoke());
}
