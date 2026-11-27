#include <gtrader/gateway_sim/simulated_terminal_candidate_v1.hpp>

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-sim-terminal-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto terminal_path=dir/"source.gtt";
  const execution::IngressStreamV1 stream{1,90,7,42};
  {
    execution::ExecutionIngressJournal source(wal,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(source.healthy() && registry.register_source(source));
    const runtime::EventEnvelopeV1 first{1,1,7,90,1,1,1,1};
    assert(source.append_non_economic(first).ack==
           execution::AckLevel::BusinessApplied);
    assert(!gateway_sim::SimulatedTerminalCandidateV1::publish(
        terminal_path,source,registry,2));
    assert(!fs::exists(terminal_path));
    const auto published=gateway_sim::SimulatedTerminalCandidateV1::publish(
        terminal_path,source,registry,1);
    assert(published && published->matches(source,registry));
    assert(!gateway_sim::SimulatedTerminalCandidateV1::publish(
        terminal_path,source,registry,1));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    execution::ExecutionIngressJournal source(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    const auto recovered=gateway_sim::SimulatedTerminalCandidateV1::recover(
        terminal_path);
    assert(registry.healthy() && source.healthy() && recovered);
    assert(recovered->terminal_sequence()==1 &&
           recovered->matches(source,registry));
    const runtime::EventEnvelopeV1 second{2,1,7,90,2,1,1,1};
    assert(source.append_non_economic(second).ack==
           execution::AckLevel::BusinessApplied);
    assert(!recovered->matches(source,registry));
    const auto uncertain_path=dir/"uncertain.gtt";
    const auto uncertain=gateway_sim::SimulatedTerminalCandidateV1::publish(
        uncertain_path,source,registry,2,
        [](int) { errno=EIO; return -1; });
    assert(!uncertain && fs::exists(uncertain_path));
    const auto surviving=gateway_sim::SimulatedTerminalCandidateV1::recover(
        uncertain_path);
    assert(surviving && surviving->matches(source,registry));
    assert(!gateway_sim::SimulatedTerminalCandidateV1::publish(
        uncertain_path,source,registry,2));
    const auto old=dir/"old-source.gtt";
    fs::rename(terminal_path,old);
    fs::copy_file(old,terminal_path);
    assert(!recovered->matches(source,registry));
    fs::resize_file(terminal_path,fs::file_size(terminal_path)-1);
    assert(!gateway_sim::SimulatedTerminalCandidateV1::recover(terminal_path));
    const auto old_wal=dir/"old-source.gtw";
    fs::rename(wal,old_wal);
    fs::copy_file(old_wal,wal);
    assert(!surviving->matches(source,registry));
    fs::remove(wal);
    fs::rename(old_wal,wal);
    assert(surviving->matches(source,registry));
  }
  fs::remove_all(dir);
}
