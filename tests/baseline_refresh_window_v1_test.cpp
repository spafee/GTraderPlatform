#include <gtrader/runtime/retirement_publication_fence.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <csignal>
#include <sys/wait.h>

using Window=gtrader::runtime::BaselineRefreshWindowV1;
using Use=Window::Use;

int main() {
  // A different owner stopping must not release the last live reservation.
  {
    const Window first(Use::Trading);
    assert(first.acquired());
    {
      const Window second(Use::Trading);
      assert(second.acquired() && !Window(Use::Refresh).acquired());
    }
    assert(!Window(Use::Refresh).acquired());
  }
  int pipefd[2]{};
  assert(::pipe(pipefd)==0);
  pid_t child{};
  {
    const Window refresh(Use::Refresh);
    assert(refresh.acquired());
    child=::fork();
    assert(child>=0);
    if (!child) {
      ::close(pipefd[0]);
      // An inherited object confers no admission. The parent's real
      // reservation must still exclude a newly opened trading descriptor.
      if (refresh.acquired() || Window(Use::Trading).acquired() ||
          ::write(pipefd[1],"R",1)!=1) ::_exit(1);
      for (;;) ::pause();
    }
    assert(::close(pipefd[1])==0);
    char ready{};
    assert(::read(pipefd[0],&ready,1)==1 && ready=='R');
    assert(::close(pipefd[0])==0);
  }
  // The child remains alive, but atfork closed its duplicate.
  assert(Window(Use::Trading).acquired());
  int status{};
  assert(::kill(child,SIGKILL)==0 && ::waitpid(child,&status,0)==child && WIFSIGNALED(status));
  assert(::pipe(pipefd)==0);
  child=::fork();
  assert(child>=0);
  if (!child) {
    ::close(pipefd[0]);
    const Window live(Use::Trading);
    if (!live.acquired() || ::write(pipefd[1],"T",1)!=1) ::_exit(2);
    for (;;) ::pause();
  }
  assert(::close(pipefd[1])==0);
  char ready{};
  assert(::read(pipefd[0],&ready,1)==1 && ready=='T');
  assert(::close(pipefd[0])==0);
  assert(!Window(Use::Refresh).acquired());
  assert(::kill(child,SIGKILL)==0 && ::waitpid(child,&status,0)==child && WIFSIGNALED(status));
  assert(Window(Use::Refresh).acquired());
}
