#pragma once

#include <cassert>
#include <string_view>
#include <unistd.h>
#ifdef __linux__
#include <sys/resource.h>
#endif

namespace gtrader::test {

// Use two separate runs. No measurement syscall may land between strace
// markers. Process totals would include the independent writer's real I/O.
inline void memory_window(bool trace,std::string_view marker) {
  if (trace) {
    assert(::write(STDERR_FILENO,marker.data(),marker.size())==static_cast<ssize_t>(marker.size()));
    return;
  }
#ifdef __linux__
  static thread_local struct rusage before{};
  static thread_local bool inside{};
  if (marker.starts_with("GTRADER_HOT_BEGIN:")) {
    assert(!inside && ::getrusage(RUSAGE_THREAD,&before)==0);
    inside=true;
  } else {
    struct rusage after{};
    assert(inside && marker.starts_with("GTRADER_HOT_END:"));
    assert(::getrusage(RUSAGE_THREAD,&after)==0);
    assert(after.ru_inblock==before.ru_inblock && after.ru_oublock==before.ru_oublock &&
           after.ru_majflt==before.ru_majflt);
    inside=false;
  }
#endif
}

} // namespace gtrader::test
