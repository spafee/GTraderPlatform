#pragma once

#include <cassert>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>

template<typename Action>
auto trace_risk_owner(bool enabled,std::string_view label,Action action,
                           bool inject=false) {
  if (!enabled) return action();
  const auto begin="GTRADER_RISK_BEGIN:"+std::string(label)+"\n";
  const auto end="GTRADER_RISK_END:"+std::string(label)+"\n";
  assert(::write(STDERR_FILENO,begin.data(),begin.size())==
         static_cast<ssize_t>(begin.size()));
  if (inject && std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
    const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(fd>=0 && ::close(fd)==0);
  }
  auto result=action();
  assert(::write(STDERR_FILENO,end.data(),end.size())==
         static_cast<ssize_t>(end.size()));
  return result;
}
