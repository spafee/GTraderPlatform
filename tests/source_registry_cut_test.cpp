#include <gtrader/execution_flow/source_registry.hpp>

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
  std::string pattern="/tmp/gtrader-registry-cut-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto registry_path=dir/"sources.gts";
  const auto first_path=dir/"first.gtw";
  const auto second_path=dir/"second.gtw";
  const auto third_path=dir/"third.gtw";
  const execution::IngressStreamV1 first_stream{1,90,7,42};
  const execution::IngressStreamV1 second_stream{1,90,7,43};
  const execution::IngressStreamV1 third_stream{1,90,7,44};
  execution_flow::SourceRegistryCutV1 original_cut;
  {
    execution::ExecutionIngressJournal first(first_path,first_stream);
    execution::ExecutionIngressJournal second(second_path,second_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(first.healthy() && second.healthy() && registry.healthy());
    assert(registry.register_source(first));
    assert(registry.register_source(second));
    const auto captured=registry.capture_cut();
    assert(captured && captured->version==1 &&
           captured->sources.size()==2 && captured->byte_size>0);
    original_cut=*captured;
    assert(registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Exact));
    assert(registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Prefix));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(registry.healthy());
    assert(registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Exact));
    execution::ExecutionIngressJournal third(third_path,third_stream);
    assert(third.healthy() && registry.register_source(third));
    assert(!registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Exact));
    assert(registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Prefix));
    const auto expanded=registry.capture_cut();
    assert(expanded && expanded->sources.size()==3 &&
           expanded->byte_size>original_cut.byte_size);
    assert(registry.verify_cut(*expanded,
        execution_flow::SourceCutMatchMode::Exact));

    const auto moved_registry=dir/"sources.moved";
    fs::rename(registry_path,moved_registry);
    fs::copy_file(moved_registry,registry_path);
    assert(!registry.verify_cut(*expanded,
        execution_flow::SourceCutMatchMode::Exact));
    assert(!registry.capture_cut());
    fs::remove(registry_path);
    fs::rename(moved_registry,registry_path);
    assert(registry.verify_cut(*expanded,
        execution_flow::SourceCutMatchMode::Exact));

    const int fd=::open(registry_path.c_str(),O_RDWR);
    assert(fd>=0);
    std::uint8_t saved{};
    assert(::pread(fd,&saved,1,10)==1);
    const std::uint8_t changed=saved^1;
    assert(::pwrite(fd,&changed,1,10)==1 && ::fsync(fd)==0);
    assert(!registry.verify_cut(*expanded,
        execution_flow::SourceCutMatchMode::Exact));
    assert(::pwrite(fd,&saved,1,10)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    assert(registry.verify_cut(*expanded,
        execution_flow::SourceCutMatchMode::Exact));

    const auto moved_wal=dir/"first.moved";
    fs::rename(first_path,moved_wal);
    fs::copy_file(moved_wal,first_path);
    assert(!registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Prefix));
    fs::remove(first_path);
    fs::rename(moved_wal,first_path);
    assert(registry.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Prefix));

    auto wrong_version=*expanded;
    wrong_version.version=2;
    assert(!registry.verify_cut(wrong_version,
        execution_flow::SourceCutMatchMode::Exact));
    assert(!registry.verify_cut(*expanded,
        static_cast<execution_flow::SourceCutMatchMode>(255)));
    auto wrong_member=*expanded;
    wrong_member.sources[0].stream.epoch=999;
    assert(!registry.verify_cut(wrong_member,
        execution_flow::SourceCutMatchMode::Exact));
  }
  {
    const int fd=::open(registry_path.c_str(),O_WRONLY|O_APPEND);
    assert(fd>=0);
    assert(::write(fd,"GTS1\0",5)==5 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    execution_flow::DurableIngressSourceRegistry recovered(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(recovered.healthy());
    assert(recovered.verify_cut(original_cut,
        execution_flow::SourceCutMatchMode::Prefix));
    auto beyond=original_cut;
    beyond.byte_size=fs::file_size(registry_path)+1;
    assert(!recovered.verify_cut(beyond,
        execution_flow::SourceCutMatchMode::Prefix));
  }
  fs::remove_all(dir);
}
