#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/positions/position_delta_projection.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-source-generation-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 new_stream{1,90,7,43};
  const auto first_path=dir/"generation-1.gtm";
  const auto second_path=dir/"generation-2.gtm";
  execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
  {
    execution::ExecutionIngressJournal old_wal(dir/"old.wal",old_stream);
    assert(old_wal.healthy() && registry.register_source(old_wal));
  }
  const auto first=execution_flow::DurableSourceManifestV1::publish(
      first_path,1,registry,{old_stream});
  assert(first && first->matches(registry));
  const auto alternate_first_path=dir/"alternate-generation-1.gtm";
  const auto alternate_first=execution_flow::DurableSourceManifestV1::publish(
      alternate_first_path,1,registry,{old_stream});
  assert(alternate_first && alternate_first->matches(registry) &&
         alternate_first->file_identity()!=first->file_identity());
  assert(!execution_flow::DurableSourceManifestV1::publish_next(
      second_path,2,registry,{old_stream},*first));
  assert(!fs::exists(second_path));
  {
    execution::ExecutionIngressJournal new_wal(dir/"new.wal",new_stream);
    assert(new_wal.healthy() && registry.register_source(new_wal));
  }
  const auto illegal=dir/"unlinked.gtm";
  assert(!execution_flow::DurableSourceManifestV1::publish(
      illegal,2,registry,{old_stream,new_stream}));
  assert(!fs::exists(illegal));
  assert(!execution_flow::DurableSourceManifestV1::publish_next(
      second_path,3,registry,{old_stream,new_stream},*first));
  assert(!execution_flow::DurableSourceManifestV1::publish_next(
      second_path,2,registry,{new_stream},*first));
  assert(!fs::exists(second_path));
  const auto second=execution_flow::DurableSourceManifestV1::publish_next(
      second_path,2,registry,{new_stream,old_stream},*first);
  assert(second && second->matches(registry));
  {
    std::ifstream first_file(first_path,std::ios::binary);
    std::ifstream second_file(second_path,std::ios::binary);
    char first_magic[4]{},second_magic[4]{};
    first_file.read(first_magic,4);
    second_file.read(second_magic,4);
    assert(std::string(first_magic,4)=="GTM2");
    assert(std::string(second_magic,4)=="GTM3");
  }
  {
    const auto torn=dir/"torn-generation-2.gtm";
    fs::copy_file(second_path,torn);
    fs::resize_file(torn,fs::file_size(torn)-1);
    assert(!execution_flow::DurableSourceManifestV1::recover(torn));
    const auto corrupt=dir/"corrupt-generation-2.gtm";
    fs::copy_file(second_path,corrupt);
    std::fstream file(corrupt,std::ios::in|std::ios::out|std::ios::binary);
    file.seekp(30); file.put('x'); file.close();
    assert(!execution_flow::DurableSourceManifestV1::recover(corrupt));
  }
  assert(!first->matches(registry));
  const auto direct=execution_flow::DurableSourceManifestV1::recover(
      second_path);
  assert(direct && !direct->matches(registry));
  const auto recovered_first=execution_flow::DurableSourceManifestV1::recover(
      first_path);
  assert(recovered_first);
  const auto recovered_second=
      execution_flow::DurableSourceManifestV1::recover_next(
          second_path,*recovered_first,registry);
  assert(recovered_second && recovered_second->matches(registry));
  {
    auto subscription=execution_flow::open_manifest_sources(
        *recovered_second,registry);
    assert(subscription && subscription->generation==2 &&
           subscription->manifest_file==recovered_second->file_identity() &&
           subscription->sources.size()==2);
  }
  assert(!execution_flow::open_manifest_sources(*first,registry));
  const auto absent_wal=dir/"old-wal-hidden";
  fs::rename(dir/"old.wal",absent_wal);
  assert(!execution_flow::open_manifest_sources(*recovered_second,registry));
  fs::rename(absent_wal,dir/"old.wal");
  assert(!execution_flow::DurableSourceManifestV1::recover_next(
      second_path,*alternate_first,registry));
  const auto projection=positions::PositionDeltaProjectionV1::rebuild(
      *recovered_second,registry);
  assert(projection && projection->source_fact_count()==0 &&
         projection->snapshot_token() &&
         projection->snapshot_token()->manifest_generation==2 &&
         projection->snapshot_token()->sources.size()==2);
  const auto detached=dir/"detached-first.gtm";
  fs::rename(first_path,detached);
  fs::copy_file(detached,first_path);
  assert(!recovered_second->matches(registry));
  assert(!execution_flow::open_manifest_sources(*recovered_second,registry));
  assert(!execution_flow::DurableSourceManifestV1::recover_next(
      second_path,*recovered_first,registry));
  fs::remove(first_path);
  fs::rename(detached,first_path);
  assert(recovered_second->matches(registry));
  const execution::IngressStreamV1 third_stream{1,90,7,44};
  {
    execution::ExecutionIngressJournal third_wal(dir/"third.wal",third_stream);
    assert(third_wal.healthy() && registry.register_source(third_wal));
  }
  const auto third_path=dir/"generation-3.gtm";
  const auto third=execution_flow::DurableSourceManifestV1::publish_next(
      third_path,3,registry,{old_stream,new_stream,third_stream},
      *recovered_second);
  assert(third && third->matches(registry));
  const auto recovered_third=execution_flow::DurableSourceManifestV1::
      recover_next(third_path,*recovered_second,registry);
  assert(recovered_third && recovered_third->matches(registry));
  fs::rename(first_path,detached);
  fs::copy_file(detached,first_path);
  assert(!recovered_third->matches(registry));
  fs::remove(first_path);
  fs::rename(detached,first_path);
  assert(recovered_third->matches(registry));
  const execution::IngressStreamV1 older_epoch{1,90,7,41};
  {
    execution::ExecutionIngressJournal older_wal(dir/"older.wal",older_epoch);
    assert(older_wal.healthy() && registry.register_source(older_wal));
  }
  const auto fourth_path=dir/"generation-4.gtm";
  assert(!execution_flow::DurableSourceManifestV1::publish_next(
      fourth_path,4,registry,
      {old_stream,new_stream,third_stream,older_epoch},*recovered_third));
  assert(!fs::exists(fourth_path));
  {
    const auto bad_dir=dir/"out-of-order";
    fs::create_directory(bad_dir);
    execution_flow::DurableIngressSourceRegistry bad_registry(
        bad_dir/"sources.gts");
    {
      execution::ExecutionIngressJournal initial(bad_dir/"initial.wal",
                                                 old_stream);
      assert(initial.healthy() && bad_registry.register_source(initial));
    }
    const auto bad_first=execution_flow::DurableSourceManifestV1::publish(
        bad_dir/"first.gtm",1,bad_registry,{old_stream});
    assert(bad_first);
    const execution::IngressStreamV1 epoch_44{1,90,7,44};
    const execution::IngressStreamV1 epoch_43{1,90,7,43};
    {
      execution::ExecutionIngressJournal first_new(bad_dir/"epoch-44.wal",
                                                  epoch_44);
      execution::ExecutionIngressJournal second_new(bad_dir/"epoch-43.wal",
                                                   epoch_43);
      assert(first_new.healthy() && second_new.healthy());
      assert(bad_registry.register_source(first_new));
      assert(bad_registry.register_source(second_new));
    }
    const auto bad_second_path=bad_dir/"second.gtm";
    assert(!execution_flow::DurableSourceManifestV1::publish_next(
        bad_second_path,2,bad_registry,
        {old_stream,epoch_44,epoch_43},*bad_first));
    assert(!fs::exists(bad_second_path));
  }
  fs::remove_all(dir);
}
