#include <gtrader/execution_flow/active_source_prefix_cut_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-active-prefix-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"active.gtw";
  const auto registry_path=dir/"sources.gts";
  const execution::IngressStreamV1 stream{1,90,7,2};
  execution::ExecutionIngressJournal ingress(
      wal,stream,{},execution::IngressOpenMode::CreateIfMissing,{},
      [](const execution::TradeReportV1&) { return true; });
  execution_flow::DurableIngressSourceRegistry registry(registry_path);
  assert(ingress.healthy() && registry.healthy());
  assert(registry.register_source(ingress));
  const auto genesis=execution_flow::capture_active_source_prefix_v1(
      registry,ingress);
  assert(genesis && !genesis->classified_sequence && !genesis->byte_size);
  assert(ingress.enable_strict_trade_admission());
  const auto policy_only=execution_flow::capture_active_source_prefix_v1(
      registry,ingress);
  assert(policy_only && !policy_only->classified_sequence &&
         policy_only->byte_size &&
         execution_flow::verify_active_source_prefix_v1(
             registry,*genesis,ingress) &&
         execution_flow::verify_active_source_prefix_v1(
             registry,*policy_only,ingress));
  assert(ingress.append_non_economic({1,1,7,90,1,1,1,1}).ack==
         execution::AckLevel::BusinessApplied);
  const auto cut=execution_flow::capture_active_source_prefix_v1(
      registry,ingress);
  assert(cut && cut->byte_size>policy_only->byte_size &&
         execution_flow::verify_active_source_prefix_v1(
             registry,*policy_only,ingress));
  assert(execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));

  const int registry_fd=::open(registry_path.c_str(),O_RDWR);
  assert(registry_fd>=0);
  std::uint8_t registry_saved{};
  assert(::pread(registry_fd,&registry_saved,1,10)==1);
  const auto registry_changed=static_cast<std::uint8_t>(registry_saved^1);
  assert(::pwrite(registry_fd,&registry_changed,1,10)==1 &&
         ::fsync(registry_fd)==0);
  assert(!execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));
  assert(::pwrite(registry_fd,&registry_saved,1,10)==1 &&
         ::fsync(registry_fd)==0);
  assert(::close(registry_fd)==0);
  assert(execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));

  assert(ingress.append_non_economic({2,1,7,90,2,1,1,1}).ack==
         execution::AckLevel::BusinessApplied);
  assert(execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));
  auto false_second=*cut;
  false_second.classified_sequence=2;
  assert(!execution_flow::verify_active_source_prefix_v1(
      registry,false_second,ingress));

  const int fd=::open(wal.c_str(),O_RDWR);
  assert(fd>=0);
  std::uint8_t saved{};
  assert(::pread(fd,&saved,1,10)==1);
  const auto changed=static_cast<std::uint8_t>(saved^1);
  assert(::pwrite(fd,&changed,1,10)==1 && ::fsync(fd)==0);
  assert(!execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));
  assert(::pwrite(fd,&saved,1,10)==1 && ::fsync(fd)==0);
  assert(::close(fd)==0);
  assert(execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));

  const auto moved=dir/"active.moved";
  fs::rename(wal,moved);
  fs::copy_file(moved,wal);
  assert(!execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));
  fs::remove(wal);
  fs::rename(moved,wal);
  assert(execution_flow::verify_active_source_prefix_v1(
      registry,*cut,ingress));
  fs::remove_all(dir);
}
