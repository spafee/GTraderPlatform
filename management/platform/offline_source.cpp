// This executable owns an isolated simulation. The management process never
// obtains an order-entry handle. Only a sealed segment crosses the boundary.
#include "simulation_v1.hpp"
#include <array>
#include <string>

namespace {
constexpr U opening=100000000, margin=100, fee=2;
constexpr auto bound=std::chrono::seconds(12);

void run_segment(const Path& root, U day) {
  Config config=initial();
  config.group.generation=day*100; // unique initial generation for this isolated simulation
  auto& partition=config.partitions.front();
  partition.scope.trading_day=day;
  const R::Funding terms{config.group,10,partition.reference.currency,opening,margin,fee};
  // Each day is an independent simulation namespace. Never use this single
  // account as the opening state of a later business day.
  auto live=S::start(config,{config.group,day,1,100},{3,1ULL<<30,18,1},
                     {&terms,1},root/"primary");
  require(bool(live),"owner");
  auto next=S::successor(config,day).value();
  auto standby=S::prepare(next,{next.group,day,2,200},root/"standby");
  require(bool(standby),"standby");
  FencedCounterV1 counter(partition.scope,partition.limit,1,8);
  auto channel=counter.activate(*counter.cut(),1,0,1);
  S::Handle h{};
  strategy_sim::NormalizedTopOfBookV1 quote{partition.strategy.source,1,7,99,101,102,
      {2,1,std::uint32_t(day)},98,99,2,4};
  MemoryRouteFactV1 order{};
  MemoryRouteFactV1 fill{};
  {
    runtime::HotPathIoScopeV1 hot;
    require(channel && live->quote(0,quote,103,103,h)==B::Reserved &&
            live->submit(h,104,order)==B::Submitted,"memory simulation");
    require(counter.try_command(*channel,1,partition.scope,order,{101,102,103,10},104)
            ==CounterDispatchV1::Applied,"simulated acceptance");
    fill={0,MemoryRouteKindV1::Fill,order.plan,1,2,701,501,0,1,99};
    require(counter.try_report(partition.scope,fill)==CounterDispatchV1::Applied &&
            live->report(h,partition.scope,fill,105)==B::Reported,"counter evidence");
  }
  require(counter.revoke(*channel),"revoke simulation channel");
  require(live->arm(*standby) && live->advance(200),"isolate segment");
  // From this point only cold-side control and replay are permitted.
  const auto source=std::make_shared<S::Source>(live->source(h.segment).value());
  const auto limit=std::chrono::steady_clock::now()+bound;
  for(;;) {
    const auto w=live->window(h.segment).value();
    require(!w.failed && std::chrono::steady_clock::now()<limit,"archive unavailable");
    if(w.published && w.primary_confirmed==w.published) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const U published=source->progress().published;
  const auto& plan=order.plan;
  auto delivery=std::async(std::launch::async,[&]{
    const auto origin=source->copy(root/"authority");
    const auto local=source->copy(root/"replay");
    require(origin && local && published && origin->cut.attempted==published,"owner seal");
    R::BudgetPool pool(1<<22);
    auto replay=source->verify(root/"replay",*local,published,pool);
    require(bool(replay),"cold replay");
    replay->advance(UINT64_MAX);
    require(plan.account_id==10 && plan.venue_id==7 && plan.instrument_id==99 &&
            plan.side==contracts::Side::Buy && plan.lots==1,"mapping");
    R::AccountCut account{terms,{published,1,0,opening-fee,opening-fee-margin,margin,0,fee,0},partition.limit};
    R::PositionCut position{10,7,99,1};
    R::OrderCut closed{10,7,99,plan.order_id,plan.reservation_id,plan.intent_id,
                       {0,1,0,99,0,1,true,false,false,false,false,0}};
    auto history=counter.history();
    require(bool(history),"receiver history");
    R::Reconciliation proof{*origin,config.group.generation,day,{&account,1},{&position,1},
                            {&closed,1},{&*history,1}};
    std::array ends{&counter};
    return D::prepare_current(*replay,18,root/"replay",proof,ends,[source,origin]{
      return source->progress().published==origin->cut.attempted ? origin : std::nullopt;
    },pool,65536);
  }).get();
  require(delivery && delivery->status()==D::Status::Ready,"prepare_current");
  const auto& key=delivery->key();
  const auto w=live->window(h.segment).value();
  require(!w.unverified_rows && !w.primary_gap && w.verified_copy==published &&
          key.ordinal==published,"shared cutoff");
  std::async(std::launch::async,[&]{
    Sink consumer(root);
    bool attempted=false;
    auto report=[&] {
      auto status=delivery->status();
      const char* state=status==D::Status::Ready?"prepared":
        status==D::Status::Confirmed?"confirmed":status==D::Status::Rejected?"rejected":
        status==D::Status::Conflict?"conflict":"unknown";
      std::cout<<"{\"day\":"<<day<<",\"segment\":"<<h.segment<<",\"tenant\":"<<key.scope.tenant
        <<",\"partition\":"<<key.scope.partition<<",\"generation\":"<<key.scope.generation
        <<",\"revision\":"<<key.scope.revision<<",\"consumer\":"<<key.consumer
        <<",\"cutoff\":"<<key.ordinal<<",\"published\":"<<w.published
        <<",\"archive\":"<<w.primary_confirmed<<",\"verified\":"<<w.verified_copy
        <<",\"receiver\":"<<w.receiver_ack<<",\"payload\":"<<delivery->payload_bytes()
        <<",\"account\":"<<plan.account_id<<",\"order\":"<<plan.order_id
        <<",\"venue\":"<<plan.venue_id<<",\"instrument\":"<<plan.instrument_id
        <<",\"event\":"<<fill.event_id<<",\"fill\":"<<fill.execution_id
        <<",\"lots\":"<<fill.lots<<",\"price\":"<<fill.price_ticks
        <<",\"opening\":"<<opening<<",\"margin\":"<<margin<<",\"fee\":"<<fee
        <<",\"state\":\""<<state<<"\",\"receipt\":\""<<consumer.stamp<<"\"}"<<std::endl;
    };
    report();
    std::string operation;
    while(std::getline(std::cin,operation)){
      if(operation=="submit" && !attempted){
        attempted=true;
        (void)delivery->submit_once(consumer,root);
        (void)delivery->resolve(consumer);
      } else if(operation=="resolve" && attempted){
        (void)delivery->resolve(consumer);
      } else if(operation!="observe"){
        throw std::runtime_error("forbidden operation");
      }
      report();
    }
  }).get();
}
}
int main(int argc, char** argv) try {
  require(argc==4 && std::string_view(argv[1])=="--offline","usage: --offline NEW_DIRECTORY YYYYMMDD");
  const std::string_view text=argv[3];
  U day{};
  const auto result=std::from_chars(text.begin(),text.end(),day);
  require(text.size()==8 && result.ec==std::errc{} && result.ptr==text.end() &&
          contracts::TradingDayV1{2,1,std::uint32_t(day)}.valid(),"invalid day");
  require(std::filesystem::create_directory(argv[2]),"new directory required");
  run_segment(argv[2],day);
  return 0;
} catch(const std::exception& e){
  std::cerr<<"Offline source stopped: "<<e.what()<<'\n';
  return 1;
}
