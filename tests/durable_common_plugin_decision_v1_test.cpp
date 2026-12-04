#include <gtrader/strategy_sim/durable_common_plugin_decision_v1.hpp>

#include <cstdlib>
#define CHECK(condition) do { if (!(condition)) std::abort(); } while (false)
#include <cstdlib>
#include <filesystem>
#include <type_traits>
#include <unistd.h>

using namespace gtrader::strategy_sim;
namespace fs=std::filesystem;

int main() {
  static_assert(!std::is_aggregate_v<CommonQuoteSignalEvidenceV1>);
  static_assert(!std::is_constructible_v<CommonQuoteSignalEvidenceV1,bool,
      gtrader::runtime::ApprovedPluginEvaluationV1>);
  char pattern[]="/tmp/gtrader-gqp2-reject-XXXXXX";
  CHECK(::mkdtemp(pattern));
  const auto dir=fs::canonical(pattern);
  CommonPluginDecisionHeaderV1 header;
  header.qd_path=dir/"missing.gqd";
  header.qd_device=1;
  header.qd_inode=2;
  header.selected.manifest.generation=3;
  header.selected.manifest.effective_sequence=4;
  header.selected.manifest.stage=
      gtrader::runtime::PluginRolloutStageV1::PromotionCandidate;
  StrategyIntentConfigV1 config;
  const auto journal=dir/"decision.gqp2";
  {
    DurableCommonPluginDecisionV1 writer(journal,header,config,
        dir/"missing.grf",{},CommonPluginDecisionOpenModeV1::CreateNew);
    CHECK(writer.status()==CommonPluginDecisionStatusV1::Corrupt);
    CHECK(!writer.record(1));
    CHECK(!fs::exists(journal));
  }
  {
    DurableCommonPluginDecisionV1 reader(journal,header,config,
        dir/"missing.grf",{},CommonPluginDecisionOpenModeV1::RecoverExisting);
    CHECK(reader.status()==CommonPluginDecisionStatusV1::Corrupt);
    CHECK(!fs::exists(journal));
  }
  fs::remove_all(dir);
}
