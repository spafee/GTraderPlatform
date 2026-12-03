#include <gtrader/strategy_sim/quote_signal_plugin.h>

#include <bit>
#include <charconv>
#include <cstdint>
#include <dlfcn.h>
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
}

int main(int argc,char** argv) {
  if (argc!=10) return 2;
  struct stat requested{};
  if (::lstat(argv[1],&requested)!=0 || !S_ISREG(requested.st_mode) ||
      (requested.st_uid!=::geteuid() && requested.st_uid!=0) ||
      (requested.st_mode&022)!=0) return 2;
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
  const char result[3]={'Q','1',signal ? 'Y' : 'N'};
  return ::write(STDOUT_FILENO,result,sizeof(result))==
      static_cast<ssize_t>(sizeof(result)) ? 0 : 2;
}
