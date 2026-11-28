#include <gtrader/execution_flow/historical_fact_archive_v1.hpp>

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
  std::string pattern="/tmp/gtrader-historical-facts-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto old_path=dir/"old.gtw";
  const auto active_path=dir/"active.gtw";
  const auto gtc_path=dir/"active.gtc";
  const auto archive_path=dir/"history.gha";
  const execution::IngressStreamV1 old_stream{1,90,7,42};
  const execution::IngressStreamV1 active_stream{1,90,7,43};
  execution_flow::HistoricalFactArchiveCutV1 saved_cut{};
  {
    execution::ExecutionIngressJournal old(old_path,old_stream);
    execution::ExecutionIngressJournal active(active_path,active_stream);
    execution::DurableCorrectionJournalV2 corrections(gtc_path);
    execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
    assert(old.healthy() && active.healthy() && corrections.healthy());
    assert(registry.register_source(old) && registry.register_source(active));
    const auto manifest=execution_flow::DurableSourceManifestV1::publish(
        dir/"sources.gtm",1,registry,{old_stream,active_stream});
    assert(manifest);
    const execution::TradeReportV1 fill{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    assert(old.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(active.append_non_economic({800,1,7,90,1,800,700,1}).ack==
           execution::AckLevel::BusinessApplied);
    execution::ExecutionCorrectionV2 reverse{
        801,1,7,90,43,2,900,700,{1,7,4001,500},0,1,
        execution::CorrectionKindV2::Reverse};
    reverse.source_key={1,90,7,43,801};
    reverse.target_source_key={1,90,7,42,700};
    assert(active.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    assert(corrections.commit(reverse)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(active.classify_raw_correction(reverse,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    const auto archive=execution_flow::HistoricalFactArchiveV1::publish(
        archive_path,registry,*manifest,
        {{&old,true,nullptr},{&active,false,&corrections}});
    assert(archive);
    assert(archive->sources().size()==2);
    assert(archive->facts().size()==3);
    assert(archive->registry_cut().sources.size()==2);
    assert(archive->manifest_generation()==1);
    saved_cut=archive->bound_cut();
    assert(archive->verify_active_prefixes(registry,{&active}));
    assert(!execution_flow::HistoricalFactArchiveV1::publish(
        dir/"duplicate.gha",registry,*manifest,
        {{&old,true,nullptr},{&old,false,nullptr}}));
    assert(!execution_flow::HistoricalFactArchiveV1::publish(
        dir/"incomplete.gha",registry,*manifest,
        {{&old,true,nullptr},{&active,false,nullptr}}));
    int sync_calls{};
    assert(!execution_flow::HistoricalFactArchiveV1::publish(
        dir/"failed-sync.gha",registry,*manifest,
        {{&old,true,nullptr},{&active,false,&corrections}},
        [&](int) { ++sync_calls; return -1; }));
    assert(sync_calls==1);
    assert(!execution_flow::HistoricalFactArchiveV1::recover(
        dir/"failed-sync.gha"));
    assert(active.append_non_economic({802,1,7,90,3,800,700,1}).ack==
           execution::AckLevel::BusinessApplied);
    assert(archive->verify_active_prefixes(registry,{&active}));
    const int fd=::open(active_path.c_str(),O_RDWR);
    assert(fd>=0);
    std::uint8_t saved{};
    assert(::pread(fd,&saved,1,10)==1);
    const auto changed=static_cast<std::uint8_t>(saved^1);
    assert(::pwrite(fd,&changed,1,10)==1 && ::fsync(fd)==0);
    assert(!archive->verify_active_prefixes(registry,{&active}));
    assert(::pwrite(fd,&saved,1,10)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    assert(archive->verify_active_prefixes(registry,{&active}));
  }
  {
    const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
        archive_path,saved_cut);
    assert(archive && archive->facts().size()==3);
    assert(archive->sources().size()==2);
    assert(archive->facts()[0].sequence==10);
    const auto moved=dir/"old.moved";
    fs::rename(old_path,moved);
    assert(execution_flow::HistoricalFactArchiveV1::recover(
        archive_path,saved_cut));
    fs::rename(moved,old_path);
  }
  {
    const auto copied=dir/"copied.gha";
    fs::copy_file(archive_path,copied);
    assert(execution_flow::HistoricalFactArchiveV1::recover(copied));
    assert(!execution_flow::HistoricalFactArchiveV1::recover(
        copied,saved_cut));
    fs::resize_file(copied,fs::file_size(copied)-1);
    assert(!execution_flow::HistoricalFactArchiveV1::recover(copied));
    fs::remove(copied);
    fs::copy_file(archive_path,copied);
    const int fd=::open(copied.c_str(),O_RDWR);
    assert(fd>=0);
    std::uint8_t saved{};
    assert(::pread(fd,&saved,1,20)==1);
    const auto changed=static_cast<std::uint8_t>(saved^1);
    assert(::pwrite(fd,&changed,1,20)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    assert(!execution_flow::HistoricalFactArchiveV1::recover(copied));
  }
  fs::remove_all(dir);
}
