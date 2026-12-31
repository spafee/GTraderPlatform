#include "../applications/continuous_sim/recovery_v2.hpp"
#include <sys/wait.h>
#include <iterator>

namespace {
namespace fs=std::filesystem;
using Recovery=RecoveryV2;

void run_process(const char* binary,const Path& dir,const Path& config,bool inspect,int expected) {
  const auto controller=Recovery::control(dir);
  const auto pid=::fork();
  require(pid>=0,"spawn offline run");
  if (!pid) {
    if (inspect)
      ::execl(binary,binary,"--inspect",dir.c_str(),controller.c_str(),config.c_str(),nullptr);
    else ::execl(binary,binary,"--run",dir.c_str(),config.c_str(),nullptr);
    ::_exit(127);
  }
  int status{};
  require(::waitpid(pid,&status,0)==pid && WIFEXITED(status) &&
          WEXITSTATUS(status)==expected,"offline process status");
}

auto inventory(const Path& root) {
  std::map<Path,std::pair<runtime::VerifiedFileCutV1,fs::file_time_type>> files;
  for (const auto& entry:fs::recursive_directory_iterator(root)) if (entry.is_regular_file()) {
    const auto& file=entry.path();
    files.emplace(file,std::pair{runtime::verified_file_cut_v1(file).value(),fs::last_write_time(file)});
  }
  return files;
}

void flip(const Path& file) {
  std::fstream data(file,std::ios::binary|std::ios::in|std::ios::out);
  char byte{};
  data.seekg(-1,std::ios::end);
  require(bool(data.get(byte)),"read corruption sample");
  data.seekp(-1,std::ios::end);
  require(bool(data.put(char(byte^1))),"write corruption sample");
}

void expect_frozen(auto inspect) {
  bool stopped=false;
  try {
    auto report=inspect();
    stopped=report.frozen && !report.submits;
  } catch (const std::exception&) { stopped=true; }
  require(stopped,"uncertain evidence accepted");
}

void detached(const Scenario& s,const Path& controller,const Path& segment) {
  const auto config=layout(s);
  control_v2::Evidence evidence(config,s,1,{control_v2::read(controller/"1.proof",s.budget())});
  auto& end=*evidence.endpoints.at(0);
  const auto& first=evidence.history.at(0);
  const auto& cut=first.cut;
  require(cut==end.cut() && cut.inspection_only && cut.term==1 && cut.position>0 && !cut.reserved &&
          !end.activate(cut,cut.term+1,cut.last_quote,cut.quote_barrier+1,cut.receiver_ns+1) &&
          end.try_report(cut.scope,first.facts().back())==CounterDispatchV1::Rejected &&
          end.cut()==cut,"history revived");
  std::vector<Fact> duplicate(first.facts().begin(),first.facts().end());
  duplicate.push_back(duplicate.back());
  require(!End::inspect_archive(cut.scope,config.partitions.front().limit,cut.term,
            cut.quote_barrier,cut.receiver_ns,duplicate),"duplicate counter prefix");

  const auto local=segment/"local";
  auto seal=evidence.owner;
  seal.file=runtime::verified_file_cut_v1(local).value();
  R::BudgetPool pool(s.memory());
  auto replay=R::open(config,local,seal,&pool);
  require(bool(replay),"detached replay");
  replay->advance(UINT64_MAX);
  const auto latest=[&]{return evidence.owner;};
  R::Reconciliation proof{evidence.owner,config.group.generation,s.day,evidence.accounts,
                           evidence.positions,evidence.orders,evidence.history};
  const auto limit=s.budget()/8;
  const auto& endpoints=evidence.endpoints;
  require(!D::prepare(*replay,18,1,local,proof,endpoints,limit,latest) &&
          !D::prepare_current(*replay,18,local,proof,endpoints,latest,pool,limit),
          "history granted settlement permission");
  auto receipt=D::prepare_lookup(*replay,18,local,proof,endpoints,pool,limit);
  auto legacy=D::prepare_legacy_lookup(*replay,18,1,local,proof,endpoints,limit);
  const auto unused=controller.parent_path()/(controller.filename().string()+"-unused");
  require(fs::create_directory(unused),"unused directory");
  OfflineReceiptImageV1 image;
  require(receipt && legacy && !image.stage(*receipt,unused,limit) &&
          !image.stage(*legacy,unused,limit) && fs::is_empty(unused),"staged inspection snapshot");
  Sink sink(unused);
  require(receipt && legacy && receipt->submit_once(sink,unused)==D::Status::Unknown &&
          legacy->submit_once(sink,unused)==D::Status::Unknown && fs::is_empty(unused),
          "historical lookup created a submission");
  const S::Restart restart{{config.group,s.day,2,s.start(2)},
      {s.slots,s.memory(),18,s.accounts*s.contracts},config.group,unused/"new",limit};
  std::vector<End::Channel> channels;
  require(!S::resume(config,local,seal,proof,endpoints,latest,pool,restart,channels) &&
          channels.empty() && fs::is_empty(unused),"history renewed trading permission");
}

void timed_publication(const Path& base) {
  const auto plain=base/"untimed.proof",timed=base/"timed.proof";
  const control_v2::Words words{1,2,3,UINT64_MAX};
  control_v2::write(plain,words);
  control_v2::WriteTimes times;
  const auto start=elapsed_ns();
  control_v2::write(timed,words,&times);
  require(start<=times.opened && times.opened<=times.written && times.written<=times.synced &&
          times.synced<=times.closed && times.closed<=elapsed_ns(),"proof publication boundaries");
  const auto bytes=[](const Path& path) {
    std::ifstream input(path,std::ios::binary);
    require(bool(input),"open published proof");
    return std::string(std::istreambuf_iterator<char>(input),{});
  };
  require(bytes(plain)==bytes(timed) && control_v2::read(timed,4096)==words,"timed proof bytes");
  bool rejected=false;
  try { control_v2::write(timed,{9},&times); }
  catch (const std::runtime_error& e) {
    rejected=std::string_view(e.what())=="exclusive control evidence";
  }
  require(rejected && bytes(plain)==bytes(timed),"immutable timed proof");
}

void test(const Path& base,const char* binary) {
  const auto config=base/"scenario",dir=base/"run",controller=Recovery::control(dir);
  std::ofstream(config)<<"accounts=2\nstrategies=2\ncontracts=2\nrounds=6\nsegments=5\n"
                         "slots=4\ninterval_us=0\nday=20241128\nnext_day=20241129\n"
                         "depth=3\nmixed=1\noverlap=1\n";
  const auto s=Scenario::parse(config);
  run_process(binary,dir,config,false,0);
  run_process(binary,dir,config,true,0);
  auto inspect=[&]{return Recovery::inspect(dir,controller,s);};
  U seen{};
  auto readout=[&](D::Status last_status=D::Status::Confirmed) {
    seen=0;
    U orders=0,fills=0;
    const auto report=Recovery::inspect(dir,controller,s,
        [&](U term,const R::Projection& p,D::Status status) {
      require(term==++seen && p.cut->trading_day==s.trading_day(term) &&
              status==(term==s.segments ? last_status : D::Status::Confirmed) &&
              !p.ingress.empty() && p.amounts.size()==p.cut->orders.size(),"inspection cut");
      for (const auto& source:p.ingress)
        require(source.cut.inspection_only && source.cut.term==term,"inspection source");
      orders+=p.cut->orders.size();
      fills+=p.cut->lines.size();
    });
    require(seen==report.segments && orders==report.orders && fills==report.fills,
            "inspection detail differs from reconciliation");
    return report;
  };
  const auto ok=readout();
  require(!ok.frozen && ok.segments==5 && ok.warm==2 && ok.cold==3 && ok.orders==240 &&
          ok.fills>ok.orders && ok.interleaved==2 && ok.accounts==2 && ok.positions==4 &&
          ok.confirmed==5 && ok.lookups==5 && !ok.submits && !ok.frozen_lots &&
          ok.replayed_rows>ok.fills,"cross-day account recovery");
  detached(s,controller,dir/"cold/1");
  {
    runtime::HotPathIoScopeV1 hot;
    expect_frozen(readout);
    require(!seen,"hot inspection callback");
  }
  const auto first=dir/"cold/1",last=dir/"warm/5";
  const auto committed=last/"committed",pending=last/"pending";
  const auto saved=base/"saved";
  fs::rename(committed,saved);
  // A durable attempt without a visible ACK must remain query-only, even
  // over repeated process restarts. A subsequent independent ACK can resolve it.
  const auto before=inventory(base);
  run_process(binary,dir,config,true,2);
  const auto missing=readout(D::Status::Unknown);
  require(missing.frozen && missing.unknown==1 && missing.confirmed==4 &&
          missing.lookups==5 && missing.submits==0 && missing.unsettled_lots==s.count()*2 &&
          !missing.frozen_lots &&
          inventory(base)==before && !fs::exists(committed),"missing acknowledgement retried");
  fs::rename(saved,committed);
  require(!inspect().frozen,"late independent receipt");
  flip(committed);
  const auto conflict=readout(D::Status::Conflict);
  require(conflict.frozen && conflict.conflicts==1 && conflict.lookups==5 &&
          !conflict.submits && fs::equivalent(committed,pending),"receipt conflict");
  flip(committed);

  // Simulate stopping after the last delivery attempt but before retirement.
  fs::rename(controller/"closed",base/"closing");
  fs::rename(last,dir/"5");
  fs::rename(dir/"5/committed",saved);
  const auto interrupted_run=inspect();
  require(interrupted_run.frozen && interrupted_run.lookups==5 &&
          interrupted_run.unknown==1 && !interrupted_run.submits,"interrupted lookup");
  fs::rename(saved,dir/"5/committed");
  require(inspect().frozen,"lost terminal cutoff");
  fs::rename(dir/"5",last);
  fs::rename(base/"closing",controller/"closed");

  for (const auto& path:{controller/"start",controller/"1.proof",controller/"2.owner",
                         controller/"closed",first/"local",last/"origin",last/"primary"}) {
    flip(path);
    expect_frozen(inspect);
    if (path==controller/"2.owner") {
      expect_frozen(readout);
      require(!seen,"incomplete overlapping batch observed");
    }
    flip(path);
  }
  fs::rename(first/"primary",first/"standby");
  require(!inspect().frozen,"exact alternate archive");
  flip(first/"standby");
  expect_frozen(inspect);
  flip(first/"standby");
  fs::rename(first/"standby",first/"primary");
  fs::rename(controller/"1.owner",saved);
  fs::create_hard_link(first/"local",controller/"1.owner");
  expect_frozen(inspect);
  fs::remove(controller/"1.owner");
  fs::rename(saved,controller/"1.owner");
  fs::rename(controller/"1.proof",saved);
  expect_frozen(inspect);
  // Recompute the local checksum after changing one account's available
  // balance. Full economic reconciliation must independently reject it.
  auto altered=control_v2::read(saved,s.budget());
  altered.at(25+8)^=1;
  control_v2::write(controller/"1.proof",std::move(altered));
  expect_frozen(inspect);
  fs::remove(controller/"1.proof");
  fs::rename(saved,controller/"1.proof");
  fs::rename(controller/"closed",saved);
  auto closing=control_v2::read(saved,s.budget());
  closing.at(3+10)^=1; // First account's cumulative available balance.
  control_v2::write(controller/"closed",std::move(closing));
  bool rejected=false;
  try { readout(); } catch (const std::runtime_error& e) {
    rejected=std::string_view(e.what())=="control closing cut";
  }
  require(rejected && seen==ok.segments,"invalid closing cut accepted");
  fs::remove(controller/"closed");
  fs::rename(saved,controller/"closed");
  Path intent;
  for (const auto& file:fs::directory_iterator(first))
    if (file.path().filename().string().starts_with("settlement-v1-")) intent=file.path();
  fs::rename(intent,saved);
  expect_frozen(inspect);
  require(!fs::exists(intent),"intent recreated by inspection");
  fs::rename(saved,intent);
  fs::rename(last,dir/"cold/5");
  expect_frozen(inspect);
  fs::rename(dir/"cold/5",last);
  auto changed=s;
  ++changed.rounds;
  expect_frozen([&]{return Recovery::inspect(dir,controller,changed);});
  expect_frozen([&]{return Recovery::inspect(dir,dir,s);});
  require(!inspect().frozen,"archive should remain inspectable");

  const auto plain=base/"plain",simple=base/"simple";
  std::ofstream(simple)<<"accounts=1\nstrategies=1\ncontracts=1\nrounds=4\nsegments=2\n"
                         "slots=2\ninterval_us=0\nday=20241128\n";
  run_process(binary,plain,simple,false,0);
  const auto basic=Recovery::inspect(plain,Recovery::control(plain),Scenario::parse(simple));
  detached(Scenario::parse(simple),Recovery::control(plain),plain/"warm/1");
  require(!basic.frozen && !basic.cold && !basic.interleaved && basic.orders==8 &&
          basic.fills==8 && basic.confirmed==2 && !basic.submits,"plain recovery");
  expect_frozen([&]{return Recovery::inspect(dir,Recovery::control(plain),s);});
}
}

int main(int argc,char** argv) try {
  require(argc==2,"continuous simulator executable");
  char temp[]="/tmp/continuous-inspect-XXXXXX";
  require(mkdtemp(temp)!=nullptr,"temporary recovery fixture");
  timed_publication(temp);
  test(temp,argv[1]);
  fs::remove_all(temp);
  return 0;
} catch (const std::exception& e) {
  std::cerr<<"restart test failed: "<<e.what()<<'\n';
  return 1;
}
