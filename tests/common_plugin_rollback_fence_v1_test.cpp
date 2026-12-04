#include <gtrader/strategy_sim/common_plugin_rollback_fence_v1.hpp>

#include <cstdlib>
#include <filesystem>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) std::abort(); } while (false)

int main() {
  namespace fs=std::filesystem;
  char pattern[]="/tmp/gtrader-gqf2-reject-XXXXXX";
  CHECK(::mkdtemp(pattern));
  const auto dir=fs::canonical(pattern);
  std::array<std::uint8_t,32> prior{},rollback{};
  prior[0]=1;
  rollback[0]=2;
  CHECK(!gtrader::strategy_sim::CommonPluginRollbackFenceV1::verify(
      dir/"missing.gqf2",dir/"missing.gqp2",prior,rollback,1));
  if (::geteuid()!=0)
    CHECK(!gtrader::strategy_sim::CommonPluginRollbackFenceV1::publish(
        dir/"fence.gqf2",dir/"missing.gqp2",prior,rollback));
  fs::remove_all(dir);
}
