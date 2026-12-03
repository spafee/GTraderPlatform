#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>

#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using Query=decltype(&gtrader_quote_signal_query_v1);
static_assert(sizeof(Query)==sizeof(void*));

template<class T> bool parse(const char* value,T& out) {
  if (!value) return false;
  const char* end=value;
  while (*end) ++end;
  const auto result=std::from_chars(value,end,out);
  return result.ec==std::errc{} && result.ptr==end;
}

bool owns_entry_point(void* symbol,const struct stat& requested) {
  Dl_info location{};
  struct stat module{};
  return symbol && ::dladdr(symbol,&location)!=0 && location.dli_fname &&
         ::stat(location.dli_fname,&module)==0 &&
         requested.st_dev==module.st_dev && requested.st_ino==module.st_ino;
}
int nibble(char value) {
  if (value>='0' && value<='9') return value-'0';
  if (value>='a' && value<='f') return value-'a'+10;
  return -1;
}
bool parse_digest(const char* value,std::array<std::uint8_t,32>& digest) {
  if (!value) return false;
  bool nonzero=false;
  for (std::size_t index=0;index<digest.size();++index) {
    if (!value[index*2] || !value[index*2+1]) return false;
    const int high=nibble(value[index*2]),low=nibble(value[index*2+1]);
    if (high<0 || low<0) return false;
    digest[index]=static_cast<std::uint8_t>((high<<4)|low);
    nonzero|=digest[index]!=0;
  }
  return nonzero && value[64]=='\0';
}
bool same_snapshot(const struct stat& value,const struct stat& initial) {
  if (!S_ISREG(value.st_mode) || value.st_mode!=initial.st_mode ||
      value.st_dev!=initial.st_dev || value.st_ino!=initial.st_ino ||
      value.st_size!=initial.st_size) return false;
#ifdef __APPLE__
  return value.st_mtimespec.tv_sec==initial.st_mtimespec.tv_sec &&
      value.st_mtimespec.tv_nsec==initial.st_mtimespec.tv_nsec &&
      value.st_ctimespec.tv_sec==initial.st_ctimespec.tv_sec &&
      value.st_ctimespec.tv_nsec==initial.st_ctimespec.tv_nsec;
#else
  return value.st_mtim.tv_sec==initial.st_mtim.tv_sec &&
      value.st_mtim.tv_nsec==initial.st_mtim.tv_nsec &&
      value.st_ctim.tv_sec==initial.st_ctim.tv_sec &&
      value.st_ctim.tv_nsec==initial.st_ctim.tv_nsec;
#endif
}
bool same_artifact(int fd,const char* path,const struct stat& initial,
    const std::array<std::uint8_t,32>& expected) {
  struct stat opened{},named{};
  std::array<std::uint8_t,32> observed{};
  return ::fstat(fd,&opened)==0 && same_snapshot(opened,initial) &&
      gtrader::strategy_sim::detail::quote_signal_sha256_fd_v1(fd,observed) &&
      observed==expected && ::lstat(path,&named)==0 &&
      same_snapshot(named,initial);
}
}

int main(int argc,char** argv) {
  if (argc!=10 && argc!=11) return 2;
  const bool required=argc==11;
  std::array<std::uint8_t,32> expected{};
  if (required && !parse_digest(argv[10],expected)) return 2;
  struct stat requested{};
  if (::lstat(argv[1],&requested)!=0 || !S_ISREG(requested.st_mode) ||
      (requested.st_uid!=::geteuid() && requested.st_uid!=0) ||
      (requested.st_mode&022)!=0) return 2;
  int artifact_fd=-1;
  if (required) {
    artifact_fd=::open(argv[1],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    struct stat opened{};
    if (artifact_fd<0 || ::fstat(artifact_fd,&opened)!=0 ||
        opened.st_dev!=requested.st_dev || opened.st_ino!=requested.st_ino ||
        !same_artifact(artifact_fd,argv[1],requested,expected)) return 2;
  }
  gtrader_quote_signal_input_v1 input{};
  input.struct_size=sizeof(input);
  if (!parse(argv[2],input.side) || !parse(argv[3],input.sequence) ||
      !parse(argv[4],input.evaluation_time_ns) ||
      !parse(argv[5],input.bid_ticks) || !parse(argv[6],input.ask_ticks) ||
      !parse(argv[7],input.threshold_ticks) ||
      !parse(argv[8],input.bid_lots) || !parse(argv[9],input.ask_lots))
    return 2;
  void* module=::dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
  if (!module) return 2;
  const auto symbol=::dlsym(module,"gtrader_quote_signal_query_v1");
  if (!owns_entry_point(symbol,requested)) return 2;
  const auto query=std::bit_cast<Query>(symbol);
  gtrader_quote_signal_api_v1 api{};
  if (query(GTRADER_QUOTE_SIGNAL_ABI_V1,sizeof(api),&api)!=GTRADER_QUOTE_SIGNAL_OK ||
      api.abi_version!=GTRADER_QUOTE_SIGNAL_ABI_V1 ||
      api.struct_size!=sizeof(api) || !api.evaluate) return 2;
  std::uint32_t signal=2;
  if (api.evaluate(&input,&signal)!=GTRADER_QUOTE_SIGNAL_OK || signal>1) return 2;
  if (required && !same_artifact(artifact_fd,argv[1],requested,expected))
    return 2;
  const char result[3]={'Q','1',signal ? 'Y' : 'N'};
  return ::write(STDOUT_FILENO,result,sizeof(result))==
      static_cast<ssize_t>(sizeof(result)) ? 0 : 2;
}
