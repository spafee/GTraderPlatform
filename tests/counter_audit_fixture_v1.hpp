#pragma once
#include <gtrader/execution_projection/counter_audit_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include <cstdio>
#include <cassert>
#include <future>

namespace gtrader::execution_projection::counter {
struct CounterAuditFixtureV1 {
  using Path=std::filesystem::path;
  using Audit=CounterAuditV1;
  using Replay=MemoryBusinessGroupV1::Replay;
  Path path;
  runtime::ReplayManifestV1 manifest;
  std::shared_ptr<CounterJournalV1> journal;
  CounterAuditFixtureV1(runtime::ReplayScopeV1 scope,const Path& dir)
     :path(dir/"native.events"),manifest{scope,CounterCodecV1::domain,CounterCodecV1::schema,
          1,2,3,4,0,false},journal(std::make_shared<CounterJournalV1>(manifest,512,path)) {}

  runtime::ReplaySealV1 verify(const ContinuousTradingV1& owner,std::span<const BusinessGroupConfigV1> configs,
              std::span<const CounterRoutesV1::Route> routes,
              std::span<const Replay::Funding> funding,U expected_fills,bool unresolved=false) {
    const auto through=journal->cut();
    const auto saved=journal->finish();
    assert(!through.first_loss && through.attempted && saved.seal);
    Audit::Archive raw{path,*saved.seal,through.attempted};
    std::vector<Audit::Segment> segments;
    for (auto c:configs) {
      auto id=c.group.generation;
      auto source=owner.source(id);
      assert(source);
      auto file=path.parent_path()/("business-"+std::to_string(id));
      auto tip=owner.published(id);
      auto seal=std::async(std::launch::async,[&]{return source->copy(file);}).get();
      assert(seal && tip==seal->cut.attempted);
      c.memory_budget_bytes=1ULL<<27;
      segments.push_back({c,{file,*seal,tip}});
    }
    auto begin=std::chrono::steady_clock::now();
    Replay::BudgetPool pool(1ULL<<30);
    auto check=[&]{return Audit::inspect(manifest,raw,segments,routes,funding,pool,512);};
    const auto result=check();
    if (!result.matched() && !unresolved)
      std::fprintf(stderr,"counter mismatch at %llu business=%llu field=%.*s\n",
                   (unsigned long long)result.ordinal,(unsigned long long)result.published,
                   int(result.difference.size()),result.difference.data());
    assert(result.fills==expected_fills);
    if (unresolved) assert(result.difference=="unresolved_notice");
    else assert(result.matched());
    assert(pool.available()==1ULL<<30);
    if (routes.front().trader) {
      auto wrong=std::vector<CounterRoutesV1::Route>(routes.begin(),routes.end());
      wrong.front().trader=std::make_shared<TapTraderModeV1>(
          wrong.front().binding.scope.tenant_id,Id("another-trader"));
      assert(Audit::inspect(manifest,raw,segments,wrong,funding,pool,512).difference=="trader");
    }
    ++raw.published;
    assert(check().difference=="counter_cut");
    --raw.published;
    --segments.front().archive.published;
    assert(check().difference=="owner_cut");
    ++segments.front().archive.published;
    auto altered=std::vector<Replay::Funding>(funding.begin(),funding.end());
    ++altered.front().fee_per_lot;
    assert(Audit::inspect(manifest,raw,segments,routes,altered,pool,512).difference=="initial");

    using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
    auto input=Source::load(path,*saved.seal,CounterCodecV1{});
    assert(input);
    CounterReplaySessionV1 full(manifest,{},*input),resumed(manifest,{},*input);
    full.advance(UINT64_MAX,0);
    assert(!full.snapshot());
    auto middle=through.attempted/2;
    for (U i=0;i<middle;++i) assert(full.step());
    auto prefix=full.snapshot();
    assert(prefix && resumed.resume_after(middle,*prefix));
    full.advance(UINT64_MAX);
    assert(resumed.step());
    auto second=resumed.snapshot();
    CounterReplaySessionV1 again(manifest,{},*input);
    assert(second && again.resume_after(middle+1,*second));
    again.advance(UINT64_MAX,5);
    assert(again.complete() && full.complete() && again.state()==full.state());
    const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-begin).count();
    std::printf("counter_records=%llu segments=%zu fills=%llu snapshot=%llu "
                "audit_and_negative_checks_us=%lld journal_bytes=%llu\n",
                (unsigned long long)through.attempted,segments.size(),(unsigned long long)result.fills,
                (unsigned long long)middle,(long long)elapsed,(unsigned long long)std::filesystem::file_size(path));
    return *saved.seal;
  }
};
}
