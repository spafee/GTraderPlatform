#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <charconv>
#include <chrono>
#include <thread>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using S=ContinuousTradingV1;
using B=BusinessStepV1;
using D=MemorySettlementDeliveryV1;
using R=MemoryBusinessGroupV1::Replay;
using U=std::uint64_t;
using Path=std::filesystem::path;
using Config=BusinessGroupConfigV1;
void require(bool ok,const char* step) {
  if (!ok) throw std::runtime_error(step);
}

// One immutable snapshot per segment in a private offline directory.
// Publish with a no-replace link only after the entire file is synced.
class Sink final:public D::Consumer {
  Path dir_;
  static std::vector<U> encode(const D::Receipt& r) {
    const auto& k=r.key;
    std::vector<U> data{k.consumer,k.scope.tenant,k.scope.partition,k.scope.generation,
                        k.scope.revision,k.ordinal};
    data.insert(data.end(),r.committed.begin(),r.committed.end());
    return data;
  }
public:
  explicit Sink(Path dir):dir_(std::move(dir)) {}
  D::Attempt submit(const D::Receipt& r,const D::Receipt* prior) override {
    if (prior) return D::Attempt::Rejected;
    const auto bytes=encode(r);
    const auto temp=dir_/"pending";
    const int fd=open(temp.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    if (fd<0) return D::Attempt::Unknown;
    const auto status=runtime::journal_commit_bytes_v1(fd,
        {reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()*sizeof(U)});
    if (close(fd) || status!=runtime::JournalCommitStatusV1::Durable ||
        link(temp.c_str(),(dir_/"committed").c_str())) return D::Attempt::Unknown;
    return D::Attempt::Submitted;
  }
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    const int fd=open(dir_.c_str(),O_RDONLY|O_DIRECTORY);
    if (fd<0) return {};
    const int rc=fsync(fd);
    if (close(fd) || rc) return {};
    std::ifstream file(dir_/"committed",std::ios::binary|std::ios::ate);
    const auto n=file.tellg();
    if (n<0 || n>66000 || n%sizeof(U)) return {};
    std::vector<U> bytes(std::size_t(n)/sizeof(U));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()),n)) return {};
    auto header=encode({key,{}});
    if (bytes.size()<=header.size() || !std::equal(header.begin(),header.end(),bytes.begin())) return {};
    return D::Receipt{key,{bytes.begin()+header.size(),bytes.end()}};
  }
};
Config initial() {
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=2;
  c.memory_budget_bytes=1ULL<<20;
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,20,3,7},10,300,7,99,contracts::Side::Buy,100,1,99,1,10},
      {{1,1,"USD",2},{2,1,"America/New_York"},{1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}},
      902,1,802,602,2,91,43,1,{},1};
  c.partitions.push_back(p);
  return c;
}
R::Funding terms(const Config& c,U opening) {
  return {c.group,10,c.partitions.front().reference.currency,opening,100,2};
}
std::unique_ptr<D> settle(S::Source source,const Config& c,const Path& dir,
                          FencedCounterV1& counter,const MemoryRouteFactV1& order,U opening) {
  const auto local=source.copy(dir/"local");
  const auto origin=source.copy(dir/"origin");
  require(local && origin && origin->cut.attempted==source.progress().published,"published tail");
  R::BudgetPool pool(1<<22);
  const auto tip=source.progress().published;
  auto replay=source.verify(dir/"local",*local,tip,pool);
  require(bool(replay),"open replay");
  replay->advance(UINT64_MAX);
  const auto& p=c.partitions.front();
  R::AccountCut account{terms(c,opening),{origin->cut.attempted,1,0,opening-2,opening-102,100,0,2,0},p.limit};
  R::PositionCut position{10,7,99,1};
  R::OrderCut closed{10,7,99,order.plan.order_id,order.plan.reservation_id,order.plan.intent_id,
                     {0,1,0,99,0,1,true,false,false,false,false,0}};
  auto evidence=counter.history();
  require(bool(evidence),"receiver history");
  R::Reconciliation proof{*origin,c.group.generation,p.scope.trading_day,{&account,1},
                         {&position,1},{&closed,1},{&*evidence,1}};
  std::array ends{&counter};
  const auto pin=std::make_shared<S::Source>(source);
  auto item=D::prepare_current(*replay,18,dir/"local",proof,ends,
      [origin,weak=std::weak_ptr<S::Source>(pin)] {
        const auto observer=weak.lock();
        return observer && observer->progress().published==origin->cut.attempted ?
          origin : std::nullopt;},pool,65536);
  require(bool(item),"reconciliation");
  Sink sink(dir);
  (void)item->submit_once(sink,dir);
  require(item->resolve(sink)==D::Status::Confirmed,"settlement");
  return item;
}
void run(const Path& dir,std::span<const U> days,bool loss=false) {
  const U opening=loss ? 204 : 100000000;
  Config c=initial();
  c.partitions[0].scope.trading_day=days.front();
  const auto funding=terms(c,opening);
  auto session=S::start(c,{c.group,days.front(),1,100},{3,1ULL<<30,18,days.size()},
                        {&funding,1},dir/"primary-1");
  require(bool(session),"configuration");
  for (U i=0;i<days.size();++i) {
    const auto& p=c.partitions.front();
    const U t=100*(i+1),term=i+1;
    const auto path=dir/std::to_string(term);
    require(std::filesystem::create_directory(path),"new segment directory");
    auto next=S::successor(c,days[std::min<U>(i+1,days.size()-1)]).value();
    auto ready=std::async(std::launch::async,[&] {
      return S::prepare(next,{next.group,next.partitions[0].scope.trading_day,term+1,t+100},
                        dir/("primary-"+std::to_string(term+1)));});
    FencedCounterV1 counter(p.scope,p.limit,1,8);
    auto channel=counter.activate(*counter.cut(),term,0,1);
    S::Handle h{};
    strategy_sim::NormalizedTopOfBookV1 q{p.strategy.source,1,7,99,t+1,t+2,
        {2,1,std::uint32_t(days[i])},98,99,2,4};
    MemoryRouteFactV1 order{};
    require(channel && session->quote(0,q,t+3,t+3,h)==B::Reserved &&
            session->submit(h,t+4,order)==B::Submitted,"memory order");
    require(counter.try_command(*channel,term,p.scope,order,{t+1,t+2,t+3,10},t+4)
            ==CounterDispatchV1::Applied,"counter order");
    MemoryRouteFactV1 fill{0,MemoryRouteKindV1::Fill,order.plan,1,2,701,501,0,1,99};
    require(counter.try_report(p.scope,fill)==CounterDispatchV1::Applied &&
            session->report(h,p.scope,fill,t+5)==B::Reported && counter.revoke(*channel),"fill");
    auto prepared=ready.get();
    // The scripted harness may pace the next synthetic day at a control
    // boundary. No live quote, report or dispatch waits for a writer.
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!session->monitor(0,10).value().free_segments) {
      require(std::chrono::steady_clock::now()<deadline,"drain capacity exhausted");
      session->poll_drains();
      std::this_thread::yield();
    }
    require(prepared && session->arm(*prepared) && session->advance(t+100),"roll");
    S::Handle pending{};
    if (loss) {
      q.source=next.partitions.front().strategy.source;
      q.exchange_time_ns+=100;
      q.receive_time_ns+=100;
      require(session->quote(0,q,t+103,t+103,pending)==B::Reserved,"reserve before mark");
    }
    auto receipt=std::async(std::launch::async,settle,session->source(h.segment).value(),
                            std::cref(c),path,std::ref(counter),std::cref(order),opening).get();
    const auto window=session->window(h.segment).value();
    require(!window.unverified_rows && !window.receiver_ack &&
            window.published==window.unacknowledged_rows,"local verification is not a peer receipt");
    const RollingAccountsV1::Mark mark{p.reference.instrument,loss ? 98 : 99};
    require(!session->retire(*receipt,h.segment,{}) &&
            !session->retire(*receipt,h.segment+1,{&mark,1}) &&
            session->retire(*receipt,h.segment,{&mark,1}),"retire");
    if (loss) {
      require(!session->exposure(10) && session->submit(pending,t+104,order)==B::Refused &&
              session->withdraw(pending,t+105)==B::Withdrawn && session->exposure(10) &&
              session->exposure(10)->available<102,"loss must block dispatch");
      return;
    }
    const auto monitor=session->sample(0,10,t+100).value();
    require(monitor.state.live_segments==1 && session->position(10,7,99)==std::int64_t(term) &&
            session->exposure(10)->available==opening-term*102,"carry");
    std::cout<<"day="<<days[i]<<" segment="<<h.segment<<" order="<<h.order
             <<" confirmed=1 position="<<term<<" available="<<session->exposure(10)->available
             <<" live="<<monitor.state.live_segments<<" pending_rows="<<monitor.backlog
             <<" published="<<window.published<<" primary_gap="<<window.primary_gap
             <<" replay_verified="<<window.verified_copy<<" peer_gap="<<window.unacknowledged_rows
             <<" next_bytes="<<monitor.next_bytes<<" protects="<<monitor.protecting
             <<" draining="<<monitor.draining<<" free_segments="<<monitor.free_segments
             <<" free_bytes="<<monitor.free_bytes<<" failed_writers="<<monitor.failed_writers<<" bytes="<<monitor.state.planned_bytes<<'\n';
    c=std::move(next);
  }
}
}
int main(int argc,char** argv) try {
  if (argc==2 && std::string_view(argv[1])=="--self-test") {
    char tmp[]="/tmp/continuous-sim-XXXXXX";
    require(mkdtemp(tmp)!=nullptr,"temporary directory");
    run(tmp,std::array<U,4>{20241128,20241128,20241129,20241202});
    const auto loss=Path(tmp)/"loss";
    require(std::filesystem::create_directory(loss),"loss directory");
    run(loss,std::array<U,1>{20241128},true);
    std::filesystem::remove_all(tmp);
    return 0;
  }
  require(argc>=4 && std::string_view(argv[1])=="--offline",
          "usage: gtrader_continuous_sim --offline NEW_DIRECTORY YYYYMMDD [YYYYMMDD ...]");
  std::vector<U> days;
  for (int i=3;i<argc;++i) {
    std::string_view s=argv[i];
    U day{};
    auto parsed=std::from_chars(s.data(),s.end(),day);
    require(s.size()==8 && parsed.ec==std::errc{} && parsed.ptr==s.end() &&
            (days.empty() || days.back()<=day) &&
            contracts::TradingDayV1{2,1,std::uint32_t(day)}.valid(),"invalid trading day");
    days.push_back(day);
  }
  require(std::filesystem::create_directory(argv[2]),"new directory required");
  run(argv[2],days);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"offline simulation stopped: "<<e.what()<<'\n';
  return 1;
}
