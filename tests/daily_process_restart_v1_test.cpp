#include "daily_restart_fixture_v1.hpp"
#include <cerrno>
#include <csignal>
#include <sys/wait.h>
#include <type_traits>

namespace {
// Test-only pipes between two copies of the same executable. No capability,
// channel, owner pointer or counter object crosses the process boundary.
template<class T> void send_fixture(int fd,const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  auto bytes=std::as_bytes(std::span{&value,1});
  while (!bytes.empty()) {
    const auto n=::write(fd,bytes.data(),bytes.size());
    if (n<0 && errno==EINTR) continue;
    require(n>0,"write fixture");
    bytes=bytes.subspan(n);
  }
}
template<class T> T receive_fixture(int fd) {
  static_assert(std::is_trivially_copyable_v<T>);
  T value{};
  auto bytes=std::as_writable_bytes(std::span{&value,1});
  while (!bytes.empty()) {
    const auto n=::read(fd,bytes.data(),bytes.size());
    if (n<0 && errno==EINTR) continue;
    require(n>0,"read fixture");
    bytes=bytes.subspan(n);
  }
  return value;
}

Config initial_config() {
  auto c=initial();
  c.partitions[0].strategy.threshold_ticks=99;
  c.partitions[0].order_capacity=c.partitions[0].strategy.max_sequence=2;
  return c;
}

[[noreturn]] void trade_until_loss(const Path& root) {
  const auto a=initial_config(),b=S::successor(a,day).value();
  const R::Funding funding{a.group,10,a.partitions[0].reference.currency,
                           opening,first.risk_margin,first.reserve_fee()};
  auto owner=S::start_daily(a,{a.group,day,1,100},limits,funding,first,root/"1/primary");
  require(bool(owner),"child owner");
  auto issue=[&](const Config& c,U now) {
    S::Handle handle{};
    Fact command{};
    {
      runtime::HotPathIoScopeV1 hot;
      strategy_sim::NormalizedTopOfBookV1 quote{c.partitions[0].strategy.source,1,7,99,
          now+1,now+2,{2,1,day},98,99,2,4};
      require(owner->quote(0,quote,now+3,now+3,handle)==B::Reserved &&
              owner->submit(handle,now+4,command)==B::Submitted,"child submit");
    }
    send_fixture(STDOUT_FILENO,memory_route_words_v1(command));
    return handle;
  };
  const auto old=issue(a,100);
  auto plan=S::prepare(b,{b.group,day,2,200},root/"2/primary");
  require(plan && owner->arm(*plan,&updated) && owner->advance(200),"child rate change");
  const auto current=issue(b,200);
  // Sample while both orders are working. Force the cold worker to begin
  // only after the fill, then copy exactly the earlier business cutoff.
  const auto src=owner->source(a.group.generation).value();
  const auto tip=src.progress().published;
  require(!src.copy_through(root/"owner",tip),"owner must not copy");
  auto report=[&](S::Handle handle,const Config& c,U now) {
    const auto trade=memory_route_from_words_v1(receive_fixture<MemoryRouteWordsV1>(STDIN_FILENO));
    runtime::HotPathIoScopeV1 hot;
    require(owner->report(handle,c.partitions[0].scope,trade,now)==B::Reported,"child fill");
  };
  report(current,b,205);
  report(old,a,210);
  std::async(std::launch::async,[&] {
    const auto invalid=root/"bad-cut";
    require(src.progress().published==tip+1 && !src.copy_through(invalid,tip-2) &&
            !src.copy_through(invalid,tip+2) && !src.copy_through(invalid,0) &&
            !std::filesystem::exists(invalid),"invalid cut");
    send_fixture(STDOUT_FILENO,src.copy_through(root/"1/prefix",tip).value());
  }).get();
  for (const auto* config:{&a,&b}) {
    const auto dir=root/(config==&a?"1":"2");
    std::async(std::launch::async,[&,source=owner->source(config->group.generation).value()] {
      send_fixture(STDOUT_FILENO,source.copy(dir/"copy").value());
      send_fixture(STDOUT_FILENO,source.copy(dir/"origin").value());
    }).get();
  }
  require(receive_fixture<char>(STDIN_FILENO)=='X',"parent retained both cuts");
  ::_exit(73); // Deliberately skip owner and writer destructors.
}

runtime::ReplaySealV1 lose_owner(const char* self,const Path& root,Segment& a,Segment& b) {
  runtime::ReplaySealV1 prefix{};
  int orders[2],reports[2];
  require(!::pipe(orders) && !::pipe(reports),"pipes");
  const auto pid=::fork();
  require(pid>=0,"fork");
  if (!pid) {
    if (::dup2(orders[1],STDOUT_FILENO)<0 || ::dup2(reports[0],STDIN_FILENO)<0) ::_exit(126);
    for (int fd:{orders[0],orders[1],reports[0],reports[1]}) if (fd>STDERR_FILENO) ::close(fd);
    ::alarm(30);
    ::execl(self,self,"--owner",root.c_str(),static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(orders[1]);
  ::close(reports[0]);
  try {
    for (auto* s:{&a,&b}) {
      s->command=memory_route_from_words_v1(receive_fixture<MemoryRouteWordsV1>(orders[0]));
      const auto t=s->permit.valid_from_ns;
      require(s->venue.try_command(s->channel,s->permit.term,s->p.scope,s->command,
               {t+1,t+2,t+3,10},t+4)==CounterDispatchV1::Applied,"parent receiver");
    }
    for (auto* s:{&b,&a}) {
      const Fact trade{0,MemoryRouteKindV1::Fill,s->command.plan,1,2,702,501,0,1,99};
      require(s->venue.try_report(s->p.scope,trade)==CounterDispatchV1::Applied,"parent fill");
      send_fixture(reports[1],memory_route_words_v1(trade));
    }
    prefix=receive_fixture<runtime::ReplaySealV1>(orders[0]);
    for (auto* s:{&a,&b}) {
      s->local=receive_fixture<runtime::ReplaySealV1>(orders[0]);
      s->origin=receive_fixture<runtime::ReplaySealV1>(orders[0]);
      require(s->local.file.inode!=s->origin.file.inode &&
              runtime::verified_file_cut_v1(s->dir/"copy")==s->local.file &&
              runtime::verified_file_cut_v1(s->dir/"origin")==s->origin.file,
              "independent sealed files");
      s->attest_fill();
    }
    send_fixture(reports[1],'X');
  } catch (...) {
    ::kill(pid,SIGKILL);
    while (::waitpid(pid,nullptr,0)<0 && errno==EINTR) {}
    ::close(orders[0]);
    ::close(reports[1]);
    throw;
  }
  ::close(orders[0]);
  ::close(reports[1]);
  int status{};
  pid_t child{};
  do { child=::waitpid(pid,&status,0); } while (child<0 && errno==EINTR);
  require(child==pid && WIFEXITED(status) && WEXITSTATUS(status)==73,"child lost after ack");
  return prefix;
}

void exercise(const char* self,const Path& root,bool incremental) {
  require(std::filesystem::create_directory(root),"process scenario");
  Segment a(initial_config(),1,first,root);
  Segment b(S::successor(a.config,day).value(),2,updated,root);
  const auto prefix=lose_owner(self,root,a,b);
  std::array segments{a.archive(),b.archive()};
  for (auto& input:segments) input.fresh=input.local.parent_path()/"restart";
  const S::DailyCash cash{10,{0,2,11,250,0,0,opening-261}};
  const R::PositionCut position{10,7,99,2};
  S::DailyRestart plan{{b.config.group,day,4,400},limits,a.config.group,65536,
                             {},{},0,{&cash,1},{&position,1}};
  const auto approved=[&](auto inputs,const S::DailyRestart& p) {
    return p.grant.scope==b.config.group && p.grant.term==4 && p.grant.day==day &&
           p.grant.valid_from_ns==400 && p.initial_scope==a.config.group && inputs.size()==2 &&
           inputs[0].tariffs.size()==1 && inputs[0].tariffs[0]==first &&
           inputs[1].tariffs.size()==1 && inputs[1].tariffs[0]==updated &&
           inputs[0].proof.origin.file==a.origin.file && inputs[1].proof.origin.file==b.origin.file;
  };
  R::BudgetPool pool(1<<26);
  std::vector<Venue::Channel> channels;
  S::DailyTimings times;
  plan.timings=&times;
  std::unique_ptr<S::DailyCheckpoint> early,exact;
  if (incremental) {
    auto prepare=[&](const R::BudgetPool& credit) {
      return S::prepare_daily_checkpoint(a.config,a.dir/"prefix",prefix,credit);
    };
    R::BudgetPool short_pool(a.config.memory_budget_bytes);
    require(!prepare(short_pool) && short_pool.available()==a.config.memory_budget_bytes,
            "both provisional owner and independent replay require credit");
    auto reject=[&](auto& checkpoint) {
      segments[0].checkpoint=checkpoint.get();
      require(checkpoint && !SupervisorV1::recover_daily(segments,plan,pool,approved,channels) &&
              channels.empty() && !std::filesystem::exists(segments[0].fresh),
              "bad checkpoint stays frozen");
      segments[0].checkpoint=nullptr;
    };
    R::BudgetPool other(1<<26);
    auto wrong_pool=prepare(other);
    reject(wrong_pool);
    require(other.available()==(1<<26),"consumed checkpoint releases memory on failure");
    reject(wrong_pool);
    auto wrong_scope=S::prepare_daily_checkpoint(b.config,b.dir/"copy",b.local,pool);
    reject(wrong_scope);
    auto invalid=prepare(pool);
    ++segments[0].seal.file.crc32;
    reject(invalid);
    --segments[0].seal.file.crc32;
    reject(invalid);
    // Same scope, count and account but a different quote time in the
    // checkpoint. The final file must match every single prefix row.
    auto divergent=S::start_daily(a.config,a.permit,limits,a.account.terms,first,root/"different");
    require(bool(divergent),"private divergent prefix");
    S::Handle h{};
    Fact command{};
    strategy_sim::NormalizedTopOfBookV1 quote{a.p.strategy.source,1,7,99,111,112,
        {2,1,day},98,99,2,4};
    require(divergent->quote(0,quote,113,113,h)==B::Reserved &&
            divergent->submit(h,114,command)==B::Submitted,"other clock");
    const auto alt=std::async(std::launch::async,
        [&,source=divergent->source(a.config.group.generation).value()] {
          return source.copy(root/"different-copy").value();
        }).get();
    divergent.reset();
    auto mismatch=S::prepare_daily_checkpoint(a.config,root/"different-copy",alt,pool);
    reject(mismatch);
    // The final origin lookup may discover a revocation. A current row
    // count alone cannot preserve a grant that has since been withdrawn.
    auto revoked=segments;
    for (auto& item:revoked) item.fresh=item.local.parent_path()/"revoked-writer";
    auto revoked_point=prepare(pool);
    revoked.front().checkpoint=revoked_point.get();
    U approvals=0;
    bool withdrawn=false;
    revoked.front().latest=[&] {
      if (approvals>=2) withdrawn=true;
      return a.origin;
    };
    require(revoked_point && !SupervisorV1::recover_daily(revoked,plan,pool,[&](auto inputs,const auto& p) {
      ++approvals;
      return !withdrawn && approved(inputs,p);
    },channels) && withdrawn && channels.empty() && a.venue.cut() && b.venue.cut(),
            "recheck authority after origin lookup");
    // Replace either path after the last tip check, during final approval.
    for (bool origin:{false,true}) {
      auto substituted=segments;
      for (auto& item:substituted) item.fresh=item.local.parent_path()/(origin?"swapped-origin":"swapped-local");
      auto attempt=prepare(pool);
      substituted.front().checkpoint=attempt.get();
      const auto& file=origin?substituted.front().origin_path:substituted.front().local;
      const auto prior=root/"previous";
      U calls=0;
      require(attempt && !SupervisorV1::recover_daily(substituted,plan,pool,[&](auto inputs,const auto& p) {
        if (++calls==3) {
          std::filesystem::rename(file,prior);
          std::filesystem::copy_file(prior,file);
        }
        return approved(inputs,p);
      },channels) && calls==3 && channels.empty() && a.venue.cut() && b.venue.cut(),
              "replacement between projection and activation");
      std::filesystem::rename(prior,file);
      require(pool.available()==(1<<26),"failed candidate leaked credit");
    }
    early=prepare(pool);
    exact=S::prepare_daily_checkpoint(b.config,b.dir/"copy",b.local,pool);
    require(early && exact && prefix.cut.attempted+1==a.local.cut.attempted,
            "one-row suffix and exact checkpoint");
    segments[0].checkpoint=early.get();
    segments[1].checkpoint=exact.get();
  }
  U required=0;
  if (!incremental) {
    auto tiny=plan;
    tiny.limits.bytes=1;
    auto observed=segments;
    U lookups=0;
    observed[0].latest=[&] { ++lookups; return a.origin; };
    require(!SupervisorV1::recover_daily(observed,tiny,pool,approved,channels) &&
            !lookups && channels.empty() && pool.available()==(1<<26),
            "reject an unfunded live candidate before projection");
    // Two independently verified cuts account for the cursor and receipt
    // credits. Live owners are already covered by the session limit.
    {
      auto first_cut=a.receipt(pool,true),second_cut=b.receipt(pool,true);
      require(first_cut && second_cut,"cold credit reference");
      required=(1<<26)-pool.available();
      require(required>0,"cold reference holds both cuts");
    }
    R::BudgetPool short_pool(required-1);
    require(!SupervisorV1::recover_daily(segments,plan,short_pool,approved,channels) &&
            short_pool.available()==required-1 && channels.empty() &&
            !std::filesystem::exists(segments[0].fresh) && !std::filesystem::exists(segments[1].fresh),
            "second cut needs its own replay and receipt credit");
    auto retry=segments;
    for (auto& input:retry) input.fresh=input.local.parent_path()/"withdrawn";
    U approvals=0;
    bool held=false;
    R::BudgetPool exact_pool(required);
    require(!SupervisorV1::recover_daily(retry,plan,exact_pool,[&](auto inputs,const auto& p) {
      if (++approvals<3) return approved(inputs,p);
      held=!exact_pool.available();
      return false;
    },channels) && approvals==3 && held && channels.empty() && a.venue.cut() && b.venue.cut() &&
        exact_pool.available()==required,"withdrawn cold grant releases all credits");
  }
  R::BudgetPool cold(required);
  auto next=SupervisorV1::recover_daily(segments,plan,incremental?pool:cold,approved,channels);
  require(next && channels.size()==1 && next->exposure(10)==cash.risk &&
          next->position(10,7,99)==2 && a.venue.cut() && !b.venue.cut(),"restart both rates");
  require(times.prefix_rows==(incremental?5U:0U) && times.delta_rows==(incremental?1U:6U),
          "incremental and cold application counts");
  require(incremental || cold.available()==required,"live session must not pin cold replay credit");
  for (auto* s:{&a,&b})
    require(s->venue.try_command(s->channel,4,s->p.scope,s->command,{},401)
        ==CounterDispatchV1::Fenced,"old connection fenced");
  b.submit(*next,channels.front(),4,2,410);
  b.fill(*next,415);
  const auto final=next->exposure(10).value();
  require(final.commission==20 && final.used_margin==400 && final.available==opening-420 &&
          final.filled==3 && !final.held && next->position(10,7,99)==3,"new rate after loss");
  require(b.venue.revoke(channels.front()),"revoke fresh connection");
  const auto end=b.venue.cut().value();
  require(a.venue.cut()->orders==1 && a.venue.cut()->facts==2 && end.orders==2 &&
          end.facts==4 && end.position==2 && !end.reserved,"no duplicate receiver effect");
}
}

int main(int argc,char** argv) try {
  ::signal(SIGPIPE,SIG_IGN);
  if (argc==3 && std::string_view(argv[1])=="--owner") trade_until_loss(argv[2]);
  char tmp[]="/tmp/daily-process-XXXXXX";
  require(::mkdtemp(tmp),"process test directory");
  try {
    exercise(argv[0],Path(tmp)/"cold",false);
    exercise(argv[0],Path(tmp)/"warm",true);
  }
  catch (...) { std::filesystem::remove_all(tmp); throw; }
  std::filesystem::remove_all(tmp);
} catch (const std::exception& error) {
  std::cerr<<error.what()<<'\n';
  return 1;
}
