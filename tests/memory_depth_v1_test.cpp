#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {
using namespace gtrader;
using namespace execution_projection;
using U=std::uint64_t;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Receiver=FencedCounterV1;
using Dispatch=CounterDispatchV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Clock=std::chrono::steady_clock;
using Path=std::filesystem::path;

struct Load {
  U accounts=100,bindings=1000,inflight=1000,orders=3000,groups=1,rate=0;
  bool parse(int argc,char** argv) {
    for (int i=1;i<argc;i+=2) {
      if (i+1==argc) return false;
      const std::string_view key=argv[i],value=argv[i+1];
      U n{};
      const auto end=value.data()+value.size();
      auto result=std::from_chars(value.data(),end,n);
      if (result.ec!=std::errc{} || result.ptr!=end) return false;
      if (key=="--accounts") accounts=n;
      else if (key=="--bindings") bindings=n;
      else if (key=="--inflight") inflight=n;
      else if (key=="--orders") orders=n;
      else if (key=="--groups") groups=n;
      else if (key=="--rate") rate=n;
      else return false;
    }
    return groups && accounts && accounts<=bindings && bindings<=orders &&
        orders<=5000000 && rate<=1000000 && inflight>=2 && inflight<=orders/groups &&
        accounts%groups==0 && bindings%accounts==0 && orders%bindings==0 &&
        orders/groups%inflight==0;
  }
};

BusinessGroupConfigV1 config(const Load& load,U index) {
  const U accounts=load.accounts/load.groups,bindings=load.bindings/load.groups;
  const U count=load.orders/load.bindings;
  test::MemoryFixture f;
  BusinessGroupConfigV1 c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=load.inflight;
  c.coalesce_archive=true;
  for (U r=0;r<bindings;++r) {
    const U id=index*bindings+r,offset=index*load.orders/load.groups+1+r;
    BusinessPartitionV1 p{{1,10,7,99,31,90,7+id,42,20241128,300,20,3+id,7},
        f.strategy,f.reference,offset,1,offset,offset,
        (load.inflight+accounts-1)/accounts,91,43,1,{}};
    p.scope.account_id=p.strategy.account=p.reference.book.account_id=10+index*accounts+r%accounts;
    p.scope.instrument_id=p.strategy.instrument=p.reference.instrument.instrument_id=99+id;
    p.strategy.source.partition=p.scope.feed_partition;
    p.strategy.intent_id_base+=id*count;
    p.strategy.max_sequence=p.order_capacity=count;
    p.strategy.lots=1;
    c.partitions.push_back(p);
  }
  return c;
}

// A source gap is different from legitimate reverse completion of orders.
// Exercise isolation separately so the stress run must seal without gaps.
void source_gap(const Path& file) {
  const auto c=config({1,1,2,2},0);
  auto group=Group::start(c,file);
  test::MemoryFixture f;
  Fact order{};
  assert(group && group->quote(0,f.quote(1),105,105)==Step::Reserved);
  assert(group->submit(0,106,order)==Step::Submitted);
  Fact gap{0,Kind::Fill,order.plan,1,3,701,501,0,1,99};
  assert(group->report(0,c.partitions.front().scope,gap,107)==Step::Isolated);
  assert(group->quote(0,f.quote(2),108,108)==Step::Isolated);
  assert(group->account_reserved(10)==1 && group->active_count()==1 && !group->finish());
}

struct Endpoint {
  Receiver venue;
  std::optional<Receiver::Channel> channel;
  U sequence=1,fills=0;

  Endpoint(const BusinessPartitionV1& p,U term)
      :venue(p.scope,p.limit,p.order_capacity,5*p.order_capacity),
       channel(venue.activate(*venue.cut(),term,0,1)) { assert(channel); }
};

struct Pending { U lane; Fact order; };

// Groups are sequential independent account sets, never concurrent workers.
// Each wave fills every physical slot before the first response is delivered.
void exercise(const Load& load,U index,const Path& file) {
  const auto c=config(load,index);
  const U accounts=load.accounts/load.groups,bindings=c.partitions.size();
  const U orders=load.orders/load.groups,depth=load.inflight;
  auto group=Group::start(c,file);
  if (!group) {
    std::cerr<<"Failed to start owner. Check per-group memory budget and archive path.\n";
    std::exit(1);
  }
  std::vector<std::unique_ptr<Endpoint>> endpoints;
  for (const auto& p:c.partitions) endpoints.push_back(std::make_unique<Endpoint>(p,c.group.generation));
  std::vector<Pending> pending(depth);
  std::vector<U> held(accounts);
  test::MemoryFixture fixture;
  const U paced=index==0 ? std::min(depth,load.rate) : 0;
  U now=100,reports=0,late=0,peak=0,burst_ns=0;
  const auto start=Clock::now();
  for (U first=0;first<orders;first+=depth) {
    const bool last=first+depth==orders;
    for (U i=first;i<first+depth;++i) {
      const U r=i%bindings,ordinal=i/bindings;
      const auto& p=c.partitions[r];
      auto& endpoint=*endpoints[r];
      auto& work=pending[i-first];
      auto q=fixture.quote(ordinal+1);
      q.instrument=p.scope.instrument_id;
      q.source=p.strategy.source;
      q.exchange_time_ns=q.receive_time_ns=++now;
      if (i<paced) std::this_thread::sleep_until(start+std::chrono::nanoseconds(i*1000000000/load.rate));
      assert(group->quote(r,q,now,now)==Step::Reserved);
      const auto lane=group->order_lane(r,ordinal);
      assert(lane);
      work.lane=*lane;
      assert(group->submit(*lane,now,work.order)==Step::Submitted);
      assert(endpoint.venue.try_command(*endpoint.channel,c.group.generation,p.scope,work.order,
             {now,now,now,p.strategy.max_age_ns},now)==Dispatch::Applied);
      if (i+1==paced)
        burst_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
      assert(group->find_order(work.order.plan.order_id)==lane);
      ++held[r%accounts];
    }
    peak=std::max(peak,group->active_count());
    assert(group->active_count()==depth);
    for (U a=0;a<accounts;++a)
      assert(group->account_reserved(c.partitions[a].scope.account_id)==held[a]);

    // Withhold all responses through the cancel burst. Simulate lost
    // connections by revoking the channels. Independent reports remain live.
    if (last) {
      for (U j=0;j<depth;++j) {
        const U r=(first+j)%bindings;
        auto& endpoint=*endpoints[r];
        Fact cancel{};
        assert(group->cancel(pending[j].lane,10000000+first+j,++now,cancel)==Step::CancelRequested);
        assert(endpoint.venue.try_command(*endpoint.channel,c.group.generation,
            c.partitions[r].scope,cancel,{},now)==Dispatch::Applied);
      }
      for (U r=0;r<bindings;++r) {
        auto& e=*endpoints[r];
        assert(e.venue.revoke(*e.channel) && !e.venue.active_reserved(*e.channel));
        assert(group->revoke(r,++now)==Step::Revoked);
      }
      assert(group->active_count()==depth);
    }

    for (U j=depth;j-->0;) {
      const U i=first+j,r=i%bindings;
      const auto& [lane,order]=pending[j];
      const auto& scope=c.partitions[r].scope;
      auto& endpoint=*endpoints[r];
      const auto deliver=[&](Fact fact) {
        assert(endpoint.venue.try_report(scope,fact)==Dispatch::Applied);
        assert(group->report(lane,scope,fact,++now)==Step::Reported);
        assert(group->report(lane,scope,fact,++now)==Step::Replay);
        ++reports;
      };
      if (last) {
        assert(endpoint.venue.try_command(*endpoint.channel,c.group.generation,scope,
                                         order,{},now)==Dispatch::Fenced);
        deliver({0,Kind::Cancelled,order.plan,order.quote_sequence,++endpoint.sequence,
                 20000000+i,0,10000000+i,1});
        assert(group->balance(lane)->cancelled && group->balance(lane)->reserved==1);
        if (j%2) continue; // Unproven residuals must remain frozen.
        ++late;
      }
      deliver({0,Kind::Fill,order.plan,order.quote_sequence,++endpoint.sequence,
               30000000+i,40000000+i,0,1,99});
      ++endpoint.fills;
      --held[r%accounts];
      assert(!group->active_slot(lane) && group->balance(lane)->external==1);
    }
    assert(group->active_count()==(last ? depth/2 : 0));
    for (U a=0;a<accounts;++a)
      assert(group->account_reserved(c.partitions[a].scope.account_id)==held[a]);
  }
  std::vector<Receiver::History> histories;
  for (U r=0;r<bindings;++r) {
    const auto& scope=c.partitions[r].scope;
    const auto history=endpoints[r]->venue.history();
    assert(history && !history->cut.reserved && history->cut.orders==orders/bindings);
    assert(group->position(scope.account_id,scope.venue_id,scope.instrument_id)==
        std::int64_t(endpoints[r]->fills));
    histories.push_back(*history);
  }
  const auto capacity=group->capacity(0);
  assert(capacity && capacity->published_rows==2*orders+depth+bindings+reports);
  assert(group->finish());
  const auto result=group->compare_counter_facts(histories);
  assert(result.complete && result.compared==orders+depth+reports);
  std::cout<<"group="<<index+1<<" accounts="<<accounts<<" bindings="<<bindings
           <<" orders="<<orders<<" peak_inflight="<<peak<<" cancellations="<<depth
           <<" late_fills="<<late<<" frozen="<<depth/2<<" duplicate_reports="<<reports
           <<" compared="<<result.compared<<" planned_owner_bytes="<<capacity->planned_bytes
           <<" paced_samples="<<paced<<" burst_ns="<<burst_ns
           <<" burst_orders_per_s="<<(burst_ns ? paced*1e9/burst_ns : 0)<<std::endl;
}
} // namespace

int main(int argc,char** argv) {
  Load load;
  if (!load.parse(argc,argv)) {
    std::cerr<<"Usage: --accounts N --bindings N --inflight N --orders N --groups N --rate N\n"
             <<"Require equal groups, bindings per account, orders per binding and full waves.\n";
    return 2;
  }
  auto name=(std::filesystem::temp_directory_path()/"memory-depth-XXXXXX").string();
  if (!::mkdtemp(name.data())) return 1;
  const Path root(name);
  source_gap(root/"gap");
  for (U i=0;i<load.groups;++i) {
    exercise(load,i,root/"depth");
    std::filesystem::remove(root/"depth");
  }
  std::filesystem::remove_all(root);
  std::cout<<"sequential_groups="<<load.groups<<" distinct_accounts="<<load.accounts
           <<" distinct_bindings="<<load.bindings<<" cumulative_orders="<<load.orders
           <<" target_burst_per_s="<<load.rate<<'\n';
}
