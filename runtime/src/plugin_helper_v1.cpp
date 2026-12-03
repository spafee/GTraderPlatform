#include <gtrader/runtime/plugin_abi_v1.hpp>

#include <array>
#include <bit>
#include <charconv>
#include <cerrno>
#include <cstdint>
#include <dlfcn.h>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using Query=decltype(&gtrader_plugin_query_v1);
static_assert(sizeof(Query)==sizeof(void*));
constexpr std::uint32_t kMaxPayload=4096;

bool trusted_module(const char* path,struct stat& info) noexcept {
  return path && path[0]=='/' && ::lstat(path,&info)==0 &&
      S_ISREG(info.st_mode) &&
      (info.st_uid==::geteuid() || info.st_uid==0) &&
      (info.st_mode&022)==0;
}

bool owns_query(void* symbol,const struct stat& requested) noexcept {
  Dl_info location{};
  struct stat owner{};
  return symbol && ::dladdr(symbol,&location)!=0 && location.dli_fname &&
      ::stat(location.dli_fname,&owner)==0 &&
      requested.st_dev==owner.st_dev && requested.st_ino==owner.st_ino;
}

template<class T> bool parse_number(const char* text,T& out) noexcept {
  if (!text || !*text) return false;
  const auto value=std::string_view(text);
  const auto parsed=std::from_chars(value.data(),value.data()+value.size(),out);
  return parsed.ec==std::errc{} && parsed.ptr==value.data()+value.size();
}

int nibble(char value) noexcept {
  if (value>='0' && value<='9') return value-'0';
  if (value>='a' && value<='f') return value-'a'+10;
  return -1;
}

bool decode_hex(const char* text,std::array<std::uint8_t,kMaxPayload>& bytes,
    std::uint32_t& size) noexcept {
  if (!text) return false;
  const auto value=std::string_view(text);
  if (value.empty() || value.size()>kMaxPayload*2 || value.size()%2) return false;
  size=static_cast<std::uint32_t>(value.size()/2);
  for (std::size_t index=0;index<size;++index) {
    const auto high=nibble(value[index*2]),low=nibble(value[index*2+1]);
    if (high<0 || low<0) return false;
    bytes[index]=static_cast<std::uint8_t>((high<<4)|low);
  }
  return true;
}

bool write_all(const std::uint8_t* bytes,std::uint32_t size) noexcept {
  while (size) {
    const auto written=::write(STDOUT_FILENO,bytes,size);
    if (written<0 && errno==EINTR) continue;
    if (written<=0) return false;
    bytes+=written;
    size-=static_cast<std::uint32_t>(written);
  }
  return true;
}
}

int main(int argc,char** argv) {
  if (argc!=6) return 2;
  struct stat requested{};
  if (!trusted_module(argv[1],requested)) return 2;
  gtrader::runtime::PluginCapabilityV1 capability{};
  std::uint32_t output_capacity{};
  std::uint32_t input_size{};
  std::array<std::uint8_t,kMaxPayload> input{},output{};
  if (!parse_number(argv[2],capability.high) ||
      !parse_number(argv[3],capability.low) ||
      !decode_hex(argv[4],input,input_size) ||
      !parse_number(argv[5],output_capacity) ||
      output_capacity==0 || output_capacity>kMaxPayload) return 2;
  void* module=::dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
  if (!module) return 2;
  const auto symbol=::dlsym(module,"gtrader_plugin_query_v1");
  if (!owns_query(symbol,requested)) return 2;
  const auto query=std::bit_cast<Query>(symbol);
  gtrader_plugin_api_v1 api{};
  if (query(GTRADER_PLUGIN_ABI_V1,sizeof(api),&api)!=GTRADER_PLUGIN_OK ||
      gtrader::runtime::validate_plugin_descriptor_v1(
          api,capability,input_size,output_capacity)!=
          gtrader::runtime::PluginDescriptorStatusV1::Ok) return 2;
  std::uint32_t output_size=0;
  if (api.evaluate(input.data(),input_size,output.data(),output_capacity,
          &output_size)!=GTRADER_PLUGIN_OK || output_size>output_capacity)
    return 2;
  return write_all(output.data(),output_size) ? 0 : 2;
}
