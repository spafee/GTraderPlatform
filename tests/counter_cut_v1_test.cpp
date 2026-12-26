#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_cut_v1.hpp>
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include "counter_routes_fixture_v1.hpp"
#include <cassert>
#include <cerrno>
#include <fstream>
#include <future>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace execution_projection::counter;
using Cut=CounterCutV1;
using Path=std::filesystem::path;
using F=IbkrFixture;
using Replay=MemoryBusinessGroupV1::Replay;
using D=MemorySettlementDeliveryV1;
using Step=BusinessStepV1;

const Binding binding=F::binding();
const runtime::ReplayScopeV1 scope{1,99,7,11};
const Replay::Funding funding{scope,10,binding.reference.currency,90000,100,2};
// Controller and independent venue fixture agree on one order, one ACK,
// two trades and the header. Never calculate the tip from observed rows.
const Cut::Window window{scope,7,0,1,11,71,6,8001,9};
const std::array<U,4> requests{21,22,23,24};
const runtime::ReplayManifestV1 manifest{scope,CounterCodecV1::domain,CounterCodecV1::schema,1,1,1,1,0};

struct Independent final:IReportSink {
  bool apply(const Report&) override { std::abort(); }
  std::array<std::vector<Row>,4> data;
  std::array<Cut::Answer,4> answers{};
  Independent() {
    // A separate query session with no activation, without access to the
    // original bridge, ticket, archive, order IDs or account observations.
    OfflineGatewayV1<IbkrProtocol> query(binding,*this,1,4,4);
    assert(query.connect(71) && query.login(71,F::login()));
    read_all(query);
    assert(query.stage()==Stage::Synchronizing);
  }
  void read_all(auto& query) {
    const auto read=[&](U k,Query kind,const auto& native) {
      const Request request{kind,71,requests[k]};
      assert(query.query(request));
      for (const auto& row:native) assert(query.page({request,false,0},&row));
      const Page end{request,true,0};
      assert(query.end(end));
      auto rows=query.rows(request);
      assert(rows && rows->size()==native.size());
      data[k].assign(rows->begin(),rows->end());
      answers[k]={binding,window,end,native.size(),true,data[k]};
    };
    read(0,Query::Order,std::array{F::order("000001","1",State::Filled,4)});
    read(1,Query::Trade,std::array{F::trade("000001","1","000101",1),
                                   F::trade("000001","1","000102",3)});
    auto position=F::position();
    position.signed_lots=4;
    read(2,Query::Position,std::array{position});
    auto funds=F::funds();
    funds.value=Id("895.92");
    read(3,Query::Funds,std::array{funds});
  }
};

struct Files {
  runtime::ReplaySealV1 journal,original,copy;
};
enum class Run { Original,ReadOnly,Correction,Isolation };
Files produce(const BusinessGroupConfigV1& c,const Path& path,Run run=Run::Original) {
  auto journal=std::make_shared<CounterJournalV1>(manifest,32,path/"events");
  CounterRoutesV1::Route route{binding,4,4};
  auto group=CounterRoutesV1::start(c,{scope,20241128,1,90},{2,1ULL<<27,18,8},
      {&funding,1},path/"primary",{&route,1},1,journal);
  assert(group);
  auto* g=group->attach<IbkrProtocol>(0);
  RouteFixtureV1<F> f;
  Ticket t;
  assert(g && f.start(*g,binding,7,11,701));
  assert(f.depth(*g,{11,1,103,104},105,105,t)==Step::Reserved);
  assert(f.submit(*g,t,1,106)==Step::Submitted && f.received(*g,1));
  assert(f.accept(*g,1,107)==Outcome::Applied);
  assert(f.fill(*g,1,101,1,108)==Outcome::Applied);
  assert(f.fill(*g,1,102,3,109)==Outcome::Applied);
  U records=9;
  if (run==Run::ReadOnly) {
    g->disconnect();
    assert(g->connect(71) && g->login(71,F::login()) && g->stage()==Stage::ReadOnly);
    assert(!g->activate({binding.scope,7,71,801,true}));
    Independent reads;
    reads.read_all(*g);
    assert(g->stage()==Stage::ReadOnly && !g->activate({binding.scope,7,71,801,true}));
    Ticket denied;
    assert(f.depth(*g,{71,1,110,111},112,112,denied)==Step::Refused);
    assert(f.submit(*g,t,2,113)==Step::Refused);
    records+=10; // disconnect, five query rows and four end markers
  } else if (run==Run::Isolation) {
    auto wrong=F::trade("000001","1","000102",3);
    wrong.account=Id("DU999");
    assert(g->trade(11,wrong,110)==Outcome::Frozen);
    ++records;
  } else if (run==Run::Correction) {
    execution::ExecutionCorrectionV2 change{901,1,7,501,601,1,901,703,
      {1,7,31,703},0,1,execution::CorrectionKindV2::Replace,
      {1,501,7,601,901},{1,90,7,42,703},contracts::ReplacementTradeV2{10,99,Side::Buy,902,1,3,98}};
    assert(g->correct(t,"000102",change,110)==Step::Corrected);
    ++records;
  }
  assert(!group->evidence_lost());
  auto archived=journal->finish();
  assert(archived.seal && archived.seal->cut.attempted==records);
  return std::async(std::launch::async,[&,source=group->owner().source(7).value()]{
    return Files{*archived.seal,source.copy(path/"origin").value(),source.copy(path/"copy").value()};
  }).get();
}

void compare(const Path& path,const Files& files) {
  const Cut::Anchor pin{binding,window,files.journal,32,requests};
  Independent external;
  auto& a=external.answers;
  auto check=[&]{return Cut::compare(pin,path/"events",a);};
  auto match=check();
  assert(match.status==Cut::Status::Matched && !match.first && match.original==9 &&
         match.query_evidence==0 && match.notices==3 && match.booked==3 &&
         match.independent_rows==5 && match.funds && match.funds->available==89592 &&
         !match.funds->commission);
  auto stale=pin;
  --stale.window.published;
  assert(Cut::compare(stale,path/"events",a).status==Cut::Status::Unknown);
  stale=pin;
  stale.window.snapshot=0;
  assert(Cut::compare(stale,path/"events",a).first.field=="anchor");
  stale=pin;
  // An independently pinned later cutoff must reject a perfectly valid
  // sealed prefix even if every individual answer agrees with that prefix.
  ++stale.window.through;
  assert(Cut::compare(stale,path/"events",a).first.field=="anchor");
  stale=pin;
  --stale.seal.cut.attempted;
  assert(Cut::compare(stale,path/"events",a).status==Cut::Status::Unknown);
  stale=pin;
  stale.seal.cut.first_loss=6;
  assert(Cut::compare(stale,path/"events",a).first.ordinal==6);
  for (auto* id:{&a[0].window.owner.generation,&a[0].window.term,&a[1].window.segment,
                 &a[1].window.snapshot,&a[1].window.through,&a[0].window.published,&a[2].window.connection,
                 &a[1].binding.scope.venue_id,&a[2].binding.scope.venue_session_id,
                 &a[3].binding.scope.account_id,&a[2].binding.scope.trading_day,
                 &a[1].end.request.connection,&a[3].end.request.id}) {
    ++*id;
    assert(check().first.field=="query.identity");
    --*id;
  }
  a[1].exhaustive=false;
  assert(check().status==Cut::Status::Unknown);
  a[1].exhaustive=true;
  a[1].end.last=false;
  assert(check().first.field=="query.incomplete");
  a[1].end.last=true;
  a[1].end.error=1;
  assert(check().first.field=="query.incomplete");
  a[1].end.error=0;
  a[1].rows=a[1].rows.first(1);
  assert(check().first.field=="query.incomplete");
  --a[1].count;
  assert(check().first.field=="trade.absent");
  ++a[1].count;
  a[1].rows=external.data[1];
  auto& order=std::get<Order>(external.data[0][0]);
  ++order.filled;
  assert(check().first.field=="order.filled");
  --order.filled;
  ++order.session;
  assert(check().first.field=="order.session");
  --order.session;
  auto& trade=std::get<Trade>(external.data[1][1]);
  ++trade.lots;
  auto diff=check();
  assert(diff.status==Cut::Status::Conflict && diff.first.field=="trade.lots" &&
         diff.first.ordinal==9 && diff.order==902 && diff.query==Query::Trade &&
         diff.request==22 && diff.row==2 && std::get<U>(diff.expected)==3 && std::get<U>(diff.actual)==4);
  --trade.lots;
  trade.execution=Id("unattributed");
  auto extra=check();
  assert(extra.status==Cut::Status::Unknown && extra.query_only &&
         std::get<Trade>(*extra.query_only).execution==trade.execution && !extra.first.ordinal);
  trade.execution=Id("000101");
  assert(check().first.field=="trade.duplicate");
  trade.execution=Id("000102");
  ++trade.price_ticks;
  assert(check().first.field=="trade.price");
  --trade.price_ticks;
  auto& position=std::get<Position>(external.data[2][0]);
  --position.lots;
  assert(check().first.field=="position.long");
  ++position.lots;
  auto& funds=std::get<Funds>(external.data[3][0]);
  funds.available=89591;
  assert(check().status==Cut::Status::Conflict);
  funds.available.reset();
  funds.equity=funds.purchasing_power=89592;
  auto unknown=check();
  assert(unknown.status==Cut::Status::Unknown && unknown.first.field=="funds.available" &&
         unknown.funds && !unknown.funds->available);
  funds.available=89592;
  assert(check().status==Cut::Status::Matched);
  runtime::HotPathIoScopeV1 hot;
  assert(check().status==Cut::Status::Unknown);
}

// Re-seal deliberately inconsistent notifications to exercise the semantic
// check independently of the file checksum. The query evidence is unchanged.
void notices(const Path& path,const Files& files) {
  using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
  auto source=Source::load(path/"events",files.journal,CounterCodecV1{});
  assert(source);
  using Action=CounterActionV1;
  Independent independent;
  U run=0;
  auto check=[&](bool duplicate,auto edit) {
    const auto file=path/("notice-"+std::to_string(++run));
    CounterJournalV1 journal(manifest,32,file);
    for (const auto& r:source->records()) {
      auto e=r.input;
      if (e.action==Action::TradeNotice && e.execution.view()=="000102") {
        if (duplicate) assert(journal.append(e,r.expected,r.owner_ns));
        edit(e);
      }
      assert(journal.append(e,r.expected,r.owner_ns));
    }
    auto saved=journal.finish();
    assert(saved.seal);
    Cut::Anchor pin{binding,window,*saved.seal,32,requests};
    pin.window.through+=duplicate;
    for (auto& answer:independent.answers) answer.window=pin.window;
    return Cut::compare(pin,file,independent.answers);
  };
  assert(check(true,[](auto&){}).status==Cut::Status::Matched);
  assert(check(true,[](auto& e){e.side=Side::Sell;}).first.field=="notice.trade");
  assert(check(true,[](auto& e){e.offset=Offset::Close;}).first.field=="notice.trade");
  assert(check(false,[](auto& e){++e.ticks;}).first.field=="trade.booked");
  const auto unbound=check(false,[](auto& e){e.reference={};});
  assert(unbound.first.field=="notice.trade" && unbound.first.ordinal==8);
  const auto orphan=check(true,[](auto& e){e.execution=Id("000103");});
  assert(orphan.status==Cut::Status::Unknown && orphan.first.field=="notice.pending");
  assert(check(false,[](auto& e){
    e.action=Action::Failure;
    e.state=U(MemoryRouteKindV1::Submit);
  }).status==Cut::Status::Unknown);
}

void withdrawn(const BusinessGroupConfigV1& c,const Path& path) {
  assert(std::filesystem::create_directory(path));
  auto log=std::make_shared<CounterJournalV1>(manifest,8,path/"events");
  CounterRoutesV1::Route route{binding,4,4};
  auto group=CounterRoutesV1::start(c,{scope,20241128,1,90},{2,1ULL<<27,18,8},
      {&funding,1},path/"primary",{&route,1},1,log);
  assert(group);
  auto* g=group->attach<IbkrProtocol>(0);
  RouteFixtureV1<F> f;
  Ticket t;
  assert(g && f.start(*g,binding,7,11,701));
  assert(f.depth(*g,{11,1,103,104},105,105,t)==Step::Reserved);
  assert(g->withdraw_unsent(t,106)==Step::Withdrawn && g->withdraw_unsent(t,107)==Step::Replay);
  auto seal=log->finish().seal.value();
  assert(seal.cut.attempted==3 && group->owner().published(7)==3);
  Cut::Anchor pin{binding,window,seal,8,requests};
  pin.window.published=pin.window.through=3;
  Independent independent;
  auto& answers=independent.answers;
  for (auto& answer:answers) answer.window=pin.window;
  for (U i=0;i<2;++i) {
    answers[i].rows={};
    answers[i].count=0;
  }
  std::get<Position>(independent.data[2].front()).lots=0;
  std::get<Funds>(independent.data[3].front()).available=90000;
  assert(Cut::compare(pin,path/"events",answers).status==Cut::Status::Matched);
  answers[0].rows=independent.data[0];
  answers[0].count=1;
  const auto extra=Cut::compare(pin,path/"events",answers);
  assert(extra.status==Cut::Status::Unknown && extra.first.field=="order.reference");
}

void isolation(const BusinessGroupConfigV1& c,const Path& path) {
  assert(std::filesystem::create_directory(path));
  const auto files=produce(c,path,Run::Isolation);
  Cut::Anchor pin{binding,window,files.journal,32,requests};
  Independent independent;
  pin.window.through=10;
  for (auto& answer:independent.answers) answer.window=pin.window;
  const auto failed=Cut::compare(pin,path/"events",independent.answers);
  assert(failed.status==Cut::Status::Unknown && failed.first.ordinal==10 &&
         failed.first.field=="session.unresolved");
}

void read_only(const BusinessGroupConfigV1& c,const Path& path) {
  assert(std::filesystem::create_directory(path));
  const auto files=produce(c,path,Run::ReadOnly);
  Cut::Anchor pin{binding,window,files.journal,32,requests};
  Independent independent;
  pin.window.through=19;
  for (auto& answer:independent.answers) answer.window=pin.window;
  auto check=[&]{return Cut::compare(pin,path/"events",independent.answers);};
  const auto result=check();
  assert(result.status==Cut::Status::Matched && result.original==10 &&
         result.query_evidence==9 && result.booked==3 && result.independent_rows==5);
  auto& available=std::get<Funds>(independent.data[3][0]).available;
  ++*available;
  assert(check().first.field=="query.observation");
  --*available;
  auto& raw=std::get<Order>(independent.data[0][0]).native_state;
  ++raw;
  const auto altered=check();
  assert(altered.first.field=="query.observation" && altered.first.ordinal==11 &&
         altered.query==Query::Order && altered.row==1);
  --raw;
  // Even consistent external metadata must not rewrite the original
  // connection or the connection that actually supplied the query.
  pin.window.connection=71;
  for (auto& answer:independent.answers) answer.window=pin.window;
  assert(check().first.field=="owner.binding");
  pin.window.connection=11;
  pin.window.query_connection=11;
  for (auto& answer:independent.answers) {
    answer.window=pin.window;
    answer.end.request.connection=11;
  }
  assert(check().first.field=="owner.binding");
}

void correction(const BusinessGroupConfigV1& c,const Path& path) {
  assert(std::filesystem::create_directory(path));
  auto after=window;
  after.published=7;
  after.snapshot=8002;
  after.through=10;
  const auto files=produce(c,path,Run::Correction);
  Cut::Anchor pin{binding,after,files.journal,32,requests};
  Independent independent;
  for (auto& answer:independent.answers) answer.window=after;
  auto check=[&]{return Cut::compare(pin,path/"events",independent.answers);};
  auto diff=check();
  assert(diff.status==Cut::Status::Conflict && diff.first.ordinal==10 &&
         diff.first.field=="trade.price" && diff.row==2);
  std::get<Trade>(independent.data[1][1]).price_ticks=98;
  assert(check().status==Cut::Status::Matched);
}

struct Ledger final:D::Consumer {
  U submits{},queries{};
  std::optional<D::Receipt> durable;
  Path output;
  D::Attempt submit(const D::Receipt& receipt,const D::Receipt* prior) override {
    ++submits;
    assert(!prior && !durable && !output.empty());
    // Only this simulated external consumer sees the submitted receipt.
    // Append so an unintended second submission cannot replace the first.
    std::ofstream sink(output,std::ios::app);
    const auto& k=receipt.key;
    const auto& s=k.scope;
    sink<<k.consumer<<' '<<s.tenant<<' '<<s.partition<<' '<<s.generation<<' '
        <<s.revision<<' '<<k.ordinal<<' '<<receipt.committed.size()<<'\n';
    for (auto word:receipt.committed) sink<<word<<'\n';
    sink.close();
    assert(sink);
    durable=receipt;
    return D::Attempt::Unknown; // committed, return path lost
  }
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    assert((key==D::Key{18,scope,6}));
    ++queries;
    return durable;
  }
};

D::Receipt read_committed(const Path& file) {
  std::ifstream input(file);
  D::Receipt receipt{};
  auto& k=receipt.key;
  auto& s=k.scope;
  U n{};
  assert(input>>k.consumer>>s.tenant>>s.partition>>s.generation>>s.revision>>k.ordinal>>n);
  assert((k==D::Key{18,scope,6}) && n && n<=65536/sizeof(U));
  receipt.committed.resize(n);
  for (auto& word:receipt.committed) assert(input>>word);
  input>>std::ws;
  assert(input.eof() && !input.bad()); // exactly one complete external submission
  return receipt;
}

void restart(const BusinessGroupConfigV1& c,const Files& files,const Path& dir) {
  // Scripted receiver facts use an independently pinned native order map.
  // None of these values are read from Replay, the journal or a ticket.
  using Kind=MemoryRouteKindV1;
  const ems::RoutePlanV1 plan{602,100,1,10,902,1,802,7,99,4,802,Side::Buy,100,31};
  const Fact facts[]{
    {0,Kind::Submit,plan,1,0,602,0,0,4},
    {0,Kind::Accepted,plan,1,2,701},
    {0,Kind::Fill,plan,1,3,702,702,0,1,99},
    {0,Kind::Fill,plan,1,4,703,703,0,3,99}};
  const auto& s=binding.scope;
  const auto& p=c.partitions[0];
  Replay::AccountCut account{funding,{6,4,0,89992,89592,400,0,8,0},4};
  Replay::PositionCut position{10,7,99,4};
  Replay::OrderCut order{10,7,99,902,802,100,{0,4,0,396,0,4,true,true}};
  auto proof=[&](const FencedCounterV1::History& h) {
    return Replay::Reconciliation{files.original,7,20241128,{&account,1},{&position,1},{&order,1},{&h,1}};
  };
  Replay::BudgetPool pool(1ULL<<27);
  auto open=[&]{
    auto reader=Replay::open(c,dir/"copy",files.copy,&pool);
    assert(reader);
    reader->advance(UINT64_MAX);
    assert(reader->complete() && !reader->difference());
    return reader;
  };
  auto latest=[&]{return files.original;};
  // produce() has joined the archiver and copy worker. Neither the
  // settlement worker nor its receiver exists in the recovery process.
  const auto external=dir/"external-receipt";
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    Ledger first;
    first.output=external;
    FencedCounterV1 receiver(s,p.limit,1,8);
    auto ch=receiver.activate(*receiver.cut(),1,0,90);
    assert(ch && receiver.try_command(*ch,1,s,facts[0],{103,104,105,10},106)==CounterDispatchV1::Applied);
    for (const auto& f:std::span(facts).subspan(1))
      assert(receiver.try_report(s,f)==CounterDispatchV1::Applied);
    assert(receiver.revoke(*ch));
    auto h=receiver.history();
    assert(h && h->cut.quote_barrier==104 && h->cut.receiver_ns==106);
    auto live=open();
    FencedCounterV1* endpoints[]{&receiver};
    auto delivery=D::prepare_current(*live,18,dir/"copy",proof(*h),endpoints,latest,pool,65536);
    assert(delivery && delivery->submit_once(first,dir)==D::Status::Unknown &&
           first.submits==1 && first.durable && !first.queries);
    ::_exit(0); // no worker teardown, ACK, checkpoint or retry
  }
  int status{};
  pid_t done;
  do { done=::waitpid(child,&status,0); } while (done<0 && errno==EINTR);
  assert(done==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
  // Cold restart with an inspection-only endpoint and no dispatch grant.
  auto receiver=FencedCounterV1::inspect_archive(s,p.limit,1,104,106,facts);
  assert(receiver);
  auto h=receiver->history();
  assert(h && h->cut.inspection_only && !receiver->activate(h->cut,2,1,120,121));
  FencedCounterV1* endpoints[]{receiver.get()};
  auto reader=open();
  assert(!D::prepare_current(*reader,18,dir/"copy",proof(*h),endpoints,latest,pool,65536));
  auto lookup=[&]{return D::prepare_lookup(*reader,18,dir/"copy",proof(*h),endpoints,pool,65536);};
  --order.balance.external;
  assert(!lookup());
  ++order.balance.external;
  Ledger after;
  auto pending=lookup();
  assert(pending && pending->resolve(after)==D::Status::Unknown);
  const auto committed=read_committed(external);
  after.durable=committed;
  --after.durable->key.ordinal;
  auto stale=lookup();
  assert(stale && stale->resolve(after)==D::Status::Conflict);
  after.durable=committed;
  // Same orders and fills but the opening barrier predates the last
  // accepted quote. A reconstructed receipt must not match this stale cut.
  auto old=FencedCounterV1::inspect_archive(s,p.limit,1,90,106,facts);
  assert(old);
  auto history=old->history();
  FencedCounterV1* prior[]{old.get()};
  auto wrong=D::prepare_lookup(*reader,18,dir/"copy",proof(*history),prior,pool,65536);
  assert(wrong && wrong->resolve(after)==D::Status::Conflict);
  assert(pending->resolve(after)==D::Status::Confirmed && after.queries==4 && !after.submits);
}

} // namespace

int main() {
  char path[]="/tmp/counter-cut-XXXXXX";
  assert(mkdtemp(path));
  BusinessGroupConfigV1 c{scope,{route_partition(binding,0,1)},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=1;
  c.memory_budget_bytes=1ULL<<23;
  const auto files=produce(c,path);
  compare(path,files);
  notices(path,files);
  restart(c,files,path);
  read_only(c,Path(path)/"read-only");
  isolation(c,Path(path)/"isolation");
  withdrawn(c,Path(path)/"withdrawn");
  correction(c,Path(path)/"correction");
  std::filesystem::remove_all(path);
}
