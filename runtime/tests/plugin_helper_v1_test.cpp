#include <gtrader/runtime/plugin_abi_v1.h>
#include <gtrader/runtime/plugin_sha256_v1.hpp>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {
struct Reply { int status{}; std::string bytes; };

Reply run(const char* helper,const char* module,const char* high,
    const char* low) {
  const int artifact_fd=::open(module,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(artifact_fd>=0);
  std::array<std::uint8_t,32> digest{};
  assert(gtrader::runtime::plugin_sha256_fd_v1(artifact_fd,digest));
  ::close(artifact_fd);
  constexpr char digits[]="0123456789abcdef";
  std::array<char,65> digest_hex{};
  for (std::size_t i=0;i<digest.size();++i) {
    digest_hex[i*2]=digits[digest[i]>>4];
    digest_hex[i*2+1]=digits[digest[i]&15];
  }
  int fds[2]{};
  assert(::pipe(fds)==0);
  const pid_t child=::fork();
  assert(child>=0);
  if (child==0) {
    ::close(fds[0]);
    assert(::dup2(fds[1],STDOUT_FILENO)>=0);
    ::close(fds[1]);
    ::execl(helper,helper,module,high,low,"0102","1",digest_hex.data(),nullptr);
    _exit(127);
  }
  ::close(fds[1]);
  Reply reply{};
  std::array<char,32> buffer{};
  for (;;) {
    const auto count=::read(fds[0],buffer.data(),buffer.size());
    if (count>0) reply.bytes.append(buffer.data(),static_cast<std::size_t>(count));
    else if (count==0) break;
    else assert(errno==EINTR);
  }
  ::close(fds[0]);
  assert(::waitpid(child,&reply.status,0)==child);
  return reply;
}
}

int main(int argc,char** argv) {
  assert(argc==6);
  constexpr auto quote_high="5860677713452291633";
  constexpr auto quote_low="6001406379876441905";
  constexpr auto second_high="4996819942232774193";
  constexpr auto second_low="4848201154194005809";
  const auto quote=run(argv[1],argv[2],quote_high,quote_low);
  assert(WIFEXITED(quote.status) && WEXITSTATUS(quote.status)==0);
  assert(quote.bytes==std::string(1,'\x03'));
  const auto cross=run(argv[1],argv[3],quote_high,quote_low);
  assert(WIFEXITED(cross.status) && WEXITSTATUS(cross.status)!=0);
  assert(cross.bytes.empty());
  const auto second=run(argv[1],argv[3],second_high,second_low);
  assert(WIFEXITED(second.status) && WEXITSTATUS(second.status)==0);
  assert(second.bytes==std::string(1,'\x03'));
  const auto crash=run(argv[1],argv[4],quote_high,quote_low);
  assert(WIFSIGNALED(crash.status));
  assert(crash.bytes.empty());
  const auto wrong_abi=run(argv[1],argv[5],quote_high,quote_low);
  assert(WIFEXITED(wrong_abi.status) && WEXITSTATUS(wrong_abi.status)!=0);
  assert(wrong_abi.bytes.empty());
}
