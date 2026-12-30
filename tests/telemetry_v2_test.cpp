#include "../applications/continuous_sim/telemetry_v2.hpp"
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Metrics=continuous_sim::TelemetryV2;
using Policy=continuous_sim::PolicyV2;
using Path=std::filesystem::path;
using Session=ContinuousTradingV1;
using U=std::uint64_t;
using Kind=MemoryRouteKindV1;
void require(bool ok,const char* message) {
  if (!ok) throw std::runtime_error(message);
}
std::string read(const Path& path) {
  std::ifstream file(path);
  require(bool(file),"missing projection");
  std::ostringstream data;
  data<<file.rdbuf();
  return data.str();
}
void contains(const std::string& text,std::string_view wanted) {
  if (text.find(wanted)==std::string::npos)
    throw std::runtime_error("missing "+std::string(wanted));
}
BusinessGroupConfigV1 fixture() {
  BusinessGroupConfigV1 c{};
  c.group={1,99,7,11};
  auto& p=c.partitions.emplace_back();
  p.scope={1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  p.strategy={{1,20,3,7},10,300,7,99,contracts::Side::Buy,100,2,99,1,10};
  p.reference={{1,1,"USD",2},{2,1,"America/New_York"},{1,10,300,1},
               {7,99,1,1,2,{1,2},{1,0},{100,0}}};
  p.limit=4;
  return c;
}
Policy check_policy(const Path& dir) {
  const auto path=dir/"policy";
  const std::string good="schema=2\nversion=11\ntenant=1\nreference_version=1\n"
    "valid_from=20241128\nvalid_through=20241129\nallow_buy=1\nmax_order_lots=2\n"
    "max_account_lots=4\nmargin_per_lot=100\nfee_per_lot=2\n";
  const auto load=[&] { return Policy::load(path,20241128,20241129); };
  auto deny=[&]{
    try { (void)load(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("bad configuration accepted");
  };
  deny();
  std::ofstream(path)<<good;
  const auto policy=load();
  require(policy.permits(fixture()) && policy.external() &&
          !Policy::load({},20241128,20241129).external(),"permitted policy");
  for (const auto& [key,replacement]:std::array<std::pair<std::string,std::string>,12>{{
         {"schema=2","schema=3"},{"version=11","version=10"},{"tenant=1","tenant=2"},
         {"reference_version=1","reference_version=0"},{"valid_from=20241128","valid_from=20241129"},
         {"valid_through=20241129","valid_through=20241128"},{"20241128","20240230"},
         {"allow_buy=1","allow_buy=0"},{"margin_per_lot=100","margin_per_lot=1"},
         {"fee_per_lot=2","fee_per_lot=0"},{"max_order_lots=2","max_order_lots=2.0"},
         {"max_account_lots=4","max_account_lots=0"}}}) {
    auto data=good;
    data.replace(good.find(key),key.size(),replacement);
    std::ofstream(path)<<data;
    deny();
  }
  for (const auto& data:{good+"unknown=1",good+"fee_per_lot=2",good.substr(0,good.rfind("fee")),
                         std::string(1025,'1')}) {
    std::ofstream(path)<<data;
    deny();
  }
  auto invalid=fixture();
  auto& p=invalid.partitions.front();
  p.limit=5;
  require(!policy.permits(invalid),"shared risk over policy");
  bool denied=false;
  try { Metrics metrics(dir,invalid,policy); }
  catch (const std::runtime_error&) { denied=true; }
  require(denied && !std::filesystem::exists(dir/"telemetry"),"disabled binding started");
  p.limit=4;
  p.strategy.lots=3;
  require(!policy.permits(invalid),"order over policy");
  p.strategy.lots=2;
  p.strategy.side=contracts::Side::Sell;
  require(!policy.permits(invalid),"unsupported side");
  p.strategy.side=contracts::Side::Buy;
  p.reference.instrument.revision=2;
  require(!policy.permits(invalid),"stale reference");
  p.reference.instrument.revision=1;
  invalid.group.revision=10;
  require(!policy.permits(invalid),"stale scope");
  // A modified file is not a live source of admissions.
  require(policy.permits(fixture()),"policy was not pinned");
  return policy;
}
void check_output(const Path& dir,Policy policy) {
  auto c=fixture();
  Metrics metrics(dir,c,policy);
  metrics.begin(c);
  Session::Monitor m{};
  m.state.day=20241128;
  m.state.segment=7;
  m.state.active=2;
  m.state.available_slots=30;
  m.state.planned_bytes=1900;
  m.backlog=16;
  m.pending_business=4;
  std::array<SupervisorV1::Measurement,SupervisorV1::names.size()> alarms{};
  auto& backlog=alarms[std::size_t(SupervisorV1::Cause::Backlog)];
  backlog.sample(10,100);
  backlog.sample(16,103);
  alarms[std::size_t(SupervisorV1::Cause::Telemetry)].sample(2,101);
  m.protecting=true;
  m.alarm=Session::Alarm::Protecting;
  MemoryRouteFactV1 order{0,Kind::Submit,{1,2,1,10,UINT64_MAX,1,4,7,99,2,5,
                                      contracts::Side::Buy,100,31},1,0,8,0,0,2,0};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    for (U i=1;i<=1000;++i) {
      order.plan.order_id=UINT64_MAX-i+1;
      metrics.order(order,1,2,2+i,3+i,300);
    }
    metrics.order(order,1,2,1,4,300);
    for (auto cause:{Metrics::Reject::Quote,Metrics::Reject::Submit,Metrics::Reject::Dispatch,
                     Metrics::Reject::Report,Metrics::Reject::Pressure,Metrics::Reject::Cancel})
      metrics.reject(cause);
    metrics.sample(m,2,3,4,alarms);
    backlog.sample(0,107);
    require(!metrics.close(),"close blocked the owner");
  }
  test::count_owner_allocations=false;
  require(!test::owner_allocations && !test::owner_deallocations,"allocating in order loop");
  c.group.generation=8;
  c.partitions.front().scope.trading_day=20241129;
  metrics.begin(c);
  auto event=order;
  event.kind=Kind::Fill;
  event.source_sequence=2;
  event.execution_id=70;
  event.price_ticks=100;
  execution::ExecutionCorrectionV2 change{};
  change.kind=execution::CorrectionKindV2::Replace;
  change.revision=1;
  change.venue_id=7;
  change.target={1,7,31,70};
  change.replacement=contracts::ReplacementTradeV2{
      10,99,contracts::Side::Buy,event.plan.order_id,1,2,99};
  test::count_owner_allocations=true;
  {
    runtime::HotPathIoScopeV1 hot;
    metrics.report(event,7,20241128,300);
    metrics.report(change,7,20241128,300);
    event.kind=Kind::CancelRequest;
    event.cancel_request_id=123;
    metrics.report(event,8,20241129,300);
    event.kind=Kind::Rejected;
    metrics.report(event,8,20241129,300);
    metrics.account(10,Session::Exposure{2,1,2,100,200,4,1144});
    metrics.position(10,7,99,-1);
    metrics.account(11,{});
    metrics.position(11,7,99,{});
  }
  test::count_owner_allocations=false;
  require(!test::owner_allocations && !test::owner_deallocations,"allocating in report loop");
  const auto root=dir/"telemetry";
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  while (!std::filesystem::exists(root/"status.json")) {
    require(std::chrono::steady_clock::now()<deadline,"no asynchronous status");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const auto running=read(root/"status.json");
  contains(running,"\"state\":\"running\"");
  contains(running,"\"alarm_dropped_through\":0");
  contains(running,"\"alarm_events\":{\"backlog\":1,\"stalled\":0");
  contains(running,"\"alarm_details\":{\"backlog\":{\"samples\":2,\"duration_ns\":3,"
                   "\"peak\":16,\"last_recovery_ns\":0,\"active\":true}");
  m.state.day=20241129;
  m.state.segment=8;
  m.state.active=0;
  m.backlog=0;
  metrics.sample(m,2,3,4,alarms);
  require(metrics.close() && metrics.close() && metrics.written()>1000 && !metrics.dropped(),
          "incomplete projection");
  auto bindings=read(root/"bindings.jsonl");
  for (auto key:{"\"version\":\"11\"","\"buy_allowed\":true","\"order_lots\":\"2\"",
                 "\"fee_per_lot\":\"2\"","\"margin_per_lot\":\"100\"",
                 "\"account_limit_lots\":\"4\"","\"policy_source\":\"file\""})
    contains(bindings,key);
  auto rows=read(root/"events-0.jsonl");
  for (auto key:{"\"order\":\"18446744073709551615\"","\"execution\":\"70\"",
                 "\"kind\":\"correction\"","\"price_ticks\":\"99\"","\"available\":\"1144\"",
                 "\"net_lots\":\"-1\"","\"exposure\":null","\"net_lots\":null"})
    contains(rows,key);
  require(rows.find("risk_token")==rows.npos,"private capability exported");
  const auto fill=rows.find("\"kind\":\"fill\"");
  require(fill!=rows.npos,"missing fill");
  const auto start=rows.rfind('\n',fill)+1;
  contains(rows.substr(start,fill-start),"\"generation\":\"7\",\"day\":\"20241128\"");
  const auto status=read(root/"status.json");
  contains(status,"\"alarm_details\":{\"backlog\":{\"samples\":2,\"duration_ns\":7,"
                  "\"peak\":16,\"last_recovery_ns\":7,\"active\":false}");
  contains(status,"\"telemetry_dropped\":{\"samples\":1,\"duration_ns\":0,"
                  "\"peak\":2,\"last_recovery_ns\":0,\"active\":true}");
  for (auto key:{"\"state\":\"closed\"","\"timed\":1000,","\"orders\":1001,","\"invalid_times\":1,",
                 "\"b_c_ns\":{\"p50\":500,\"p99\":990,\"p999\":999,\"max\":1000}",
                 "\"generation\":\"8\"","\"peak_backlog\":16,","\"backlog\":0,","\"dropped\":0,",
                 "\"peak_active\":2,","\"planned_bytes\":1900,","\"free_slots\":30,",
                 "\"cancel_requests\":1,","\"venue_rejects\":1,","\"corrections\":1,",
                 "\"quote\":1,\"submit\":1,\"dispatch\":1,\"report\":1,\"pressure\":1,\"cancel\":1"})
    contains(status,key);
}
void check_failure(const Path& dir) {
  // Existing output is never replaced. The producer can saturate the
  // bounded queue even when the writer cannot start.
  const auto c=fixture();
  const auto startup=dir/"startup";
  std::filesystem::create_directory(startup);
  {
    Metrics initial(startup,c);
    initial.sample(Session::Monitor{},0,0,0,{});
    require(initial.close(),"startup observation");
  }
  const auto early=read(startup/"telemetry/status.json");
  require(early.find("\"alarm_")==early.npos,"fabricated alarm before first supervisor poll");
  const auto failed=dir/"failed";
  std::filesystem::create_directories(failed/"telemetry");
  std::ofstream(failed/"telemetry/status.json")<<"original";
  Metrics metrics(failed,c);
  {
    runtime::HotPathIoScopeV1 hot;
    for (U i=0;i<2*Metrics::queue_capacity;++i) metrics.reject(Metrics::Reject::Pressure);
    metrics.sample(Session::Monitor{},0,0,0,{});
  }
  require(!metrics.close() && !metrics.written() && metrics.dropped()==Metrics::queue_capacity+2 &&
          read(failed/"telemetry/status.json")=="original","output failure or silent drop");
  const auto aborted=dir/"aborted";
  std::filesystem::create_directory(aborted);
  { Metrics unfinished(aborted,c); }
  const auto status=read(aborted/"telemetry/status.json");
  contains(status,"\"state\":\"aborted\"");
  contains(status,"\"monitor\":null");
  require(status.find("\"alarm_")==status.npos,"unsampled alarm counters");
  contains(status,"\"a_d_ns\":null");
}
} // namespace

int main() try {
  char temp[]="/tmp/projection-v2-XXXXXX";
  require(mkdtemp(temp)!=nullptr,"test directory");
  const Path dir(temp);
  const auto policy=check_policy(dir);
  check_output(dir,policy);
  check_failure(dir);
  std::filesystem::remove_all(dir);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<e.what()<<'\n';
  return 1;
}
