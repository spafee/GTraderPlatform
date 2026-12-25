#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/system_config_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <unistd.h>

using Path=std::filesystem::path;
using gtrader::execution_projection::SystemConfigV1;

int main() {
  const auto shipped=SystemConfigV1::load(GTRADER_SYSTEM_CONFIG);
  assert(shipped && shipped->daily_order_slots==500000);
  char tmp[]="/tmp/gt-config-XXXXXX";
  assert(::mkdtemp(tmp));
  const Path file=Path(tmp)/"system.conf";
  assert(!SystemConfigV1::load(file));
  const auto parse=[&](const char* value) {
    std::ofstream(file)<<value;
    return SystemConfigV1::load(file);
  };
  assert(parse("# defaults")->daily_order_slots==500000);
  assert(parse(" daily_order_slots = 750000 # custom\r\n")->daily_order_slots==750000);
  assert(parse("daily_order_slots=1")->daily_order_slots==1);
  assert(parse("daily_order_slots=1000000")->daily_order_slots==1000000);
  assert(parse("daily_order_slots=1000001")->daily_order_slots==1000001);
  for (auto text:{"daily_order_slots=0","daily_order_slots=-1","daily_order_slots=18446744073709551615",
                  "daily_order_slots=18446744073709551616","daily_order_slots=42x","daily_order_slots=",
                  "daily_order_slots=1\ndaily_order_slots=2","daily_order_slot=10"})
    assert(!parse(text));
  std::filesystem::remove_all(tmp);
}
