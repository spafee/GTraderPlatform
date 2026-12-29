#pragma once
#include "daily_controller_v1.hpp"

namespace {
namespace daily_app {

// The simulator establishes separate funding, settlement books and receivers
// BEFORE the first quote. A loss never partitions an existing risk group.
using Sessions=std::deque<Controller>;
using Request=SupervisorV1::DailyGroup;
using Recovery=SupervisorV1::GroupRecovery;

void open_group(Sessions& groups,const Path& root,Scenario s,U index,const Resources& pool) {
  const auto account=10+index;
  const auto path=root/std::to_string(account);
  require(!::mkdir(path.c_str(),0700),"new account directory required");
  const auto slots=s.capacity();
  s.order_slots=slots/s.accounts+(index<slots%s.accounts);
  s.accounts=1;
  auto& d=groups.emplace_back(path,s,DailyOptions{1,1,0},s.memory(),&pool);
  d.c.group.partition+=index;
  d.limits.consumer+=index;
  d.funds.front().group=d.c.group;
  d.funds.front().account=account;
  for (auto& rate:d.rates) rate.account=account;
  for (auto& p:d.c.partitions) {
    p.reference.book.account_id=p.strategy.account=p.scope.account_id=account;
    p.scope.partition_key+=index;
    p.scope.venue_session_id+=index*s.routes();
  }
  d.w=Window(d.c,d.term,s);
}

struct GroupQuery {
  Controller& d;
  Resources::Lease lease;
  Controller::Query q;
  S::DailyArchive archive;
  S::DailyRestart plan;
  Recovery result;

  // Each attempt takes a new receiver snapshot. No recovered balance, active
  // channel or operator-supplied account is an input to the next attempt.
  explicit GroupQuery(Controller& session,bool retry=false)
      :d(session),lease(d.resources.admit({1,d.s.budget(),d.s.count()*3,d.s.count()*2048,128,
          {d.s.count()*3,1<<20,d.s.count()}},d.dir,{d.memory_limit,64ULL<<20},d.sample)),
       q(d.query()),
       archive{d.c,{d.c.group,d.s.day,d.term,d.barrier},d.rates,d.dir/"copy",
         d.dir/(retry ? "new-requery" : "new"),d.local,
         {d.origin,d.c.group.generation,d.s.day,q.accounts,q.positions,q.orders,{}},
         q.ends,d.w.channels,d.dir/"origin",[this]() -> std::optional<Seal> {
           if (runtime::verified_file_cut_v1(d.dir/"origin")!=d.origin.file) return {};
           return d.origin;
         }},
       plan{{d.c.group,d.s.day,d.term+1,d.clock_at(d.count)},d.limits,d.c.group,
            d.s.budget()/8,{},{},0,q.cash,q.positions} {
    plan.working=q.working;
  }
  Request request() const {
    return {{&archive,1},plan,[this](auto items,const auto& approval) {
      return lease && items.size()==1 && items.data()==&archive && &approval==&plan &&
             approval.grant.scope==d.c.group && approval.grant.day==d.s.day &&
             approval.grant.term==d.term+1 && approval.grant.valid_from_ns==d.clock_at(d.count) &&
             approval.working.size()==d.pending.size() && d.current();
    }};
  }
  ~GroupQuery() {
    // If any owner fails mid-continuation, revoke even the grants still
    // waiting behind it. A channel may already have moved into the window.
    if (!result.owner) return;
    d.fence();
    for (U k=0;k<result.channels.size();++k) (void)q.ends[k]->revoke(result.channels[k]);
  }
  void finish() {
    if (!result.owner) {
      require(result.channels.empty(),"frozen group received a channel");
      return;
    }
    auto& owner=*result.owner;
    d.w.channels.swap(result.channels);
    Controller::FenceOnError revoke{d};
    require(d.w.channels.size()==d.s.routes(),"partial group grant");
    for (const auto& row:q.cash)
      require(owner.exposure(row.account)==row.risk,"group cash mismatch");
    for (const auto& row:q.positions)
      require(owner.position(row.account,row.venue,row.instrument)==row.lots,"group position mismatch");
    for (U k=0;k<q.ends.size();++k)
      require(!q.ends[k]->active_reserved(result.channels[k]) &&
              q.ends[k]->active_reserved(d.w.channels[k]).has_value(),"stale group grant");
    d.next_term();
    // Other groups can take time to finish. Verify the whole pinned cut
    // again before applying any delayed fill, including same-size changes.
    auto pins=d.retained();
    for (const auto& [path,file]:pins) {
      if (runtime::verified_file_cut_v1(path,{{},{{file.device,file.inode,file.file_size}}})!=file) {
        d.w.close();
        return;
      }
    }
    Guard guard(owner,d.dir,d.options,std::move(pins));
    Controller::FenceOnError revoke_before_join{d};
    guard.check(true);
    for (const auto& item:d.pending) {
      guard.check();
      const auto trade=d.fill(item.lane,item.order,item.remaining);
      d.apply(owner,item.lane,{d.c.group.generation,item.order.plan.order_id},trade,d.barrier+2,true);
    }
    d.pending.clear();
    d.trade(owner,d.begin,d.s.count(),&guard);
    d.verify(owner,1);
    d.seal(owner,d.root/"continuation",false,&guard);
  }
};

bool resume_groups(Sessions& groups,const Resources& pool,const std::string& command) {
  // Stable addresses for all borrowed spans and approval callbacks.
  std::deque<GroupQuery> evidence;
  std::vector<Request> requests;
  for (auto& d:groups) requests.push_back(evidence.emplace_back(d).request());
  if (command=="--resume-incomplete" && groups.size()>=3) {
    evidence[0].archive.proof.orders={};
    --evidence[1].q.cash.front().risk.available;
  } else if (command=="--resume-shared" && groups.size()>=2) {
    // Two restart plans claim the same funding account.
    evidence[1].q.cash.front().account=evidence[0].q.cash.front().account;
  } else require(command=="--resume-groups","invalid group resume request");
  auto results=SupervisorV1::recover_independent(requests,pool.readers(),[&](auto items) {
    if (items.size()!=groups.size() || items.data()!=requests.data()) return false;
    for (U i=0;i<groups.size();++i) {
      const auto& d=groups[i];
      if (d.funds.size()!=1 || d.funds.front().account!=10+i ||
          d.funds.front().group!=d.c.group || items[i].plan.grant.scope!=d.c.group ||
          items[i].plan.limits.consumer!=18+i) return false;
    }
    return true;
  });
  if (results.empty()) return false;
  for (U i=0;i<groups.size();++i) evidence[i].result=std::move(results[i]);
  for (auto& item:evidence) item.finish();
  return true;
}

U group_progress(const Sessions& groups,const char* tag) {
  U frozen=0,working=0,held=0,orders=0,added=0,slots=0;
  for (const auto& d:groups) {
    const bool pending=!d.pending.empty();
    frozen+=pending;
    working+=d.pending.size();
    slots+=d.s.capacity();
    U n=0,reserved=0;
    for (const auto& item:d.pending) reserved+=item.remaining;
    for (const auto& end:d.w.venues) {
      const auto cut=end->cut().value();
      require(cut.term==d.term && cut.reserved<=reserved,"group receiver changed");
      reserved-=cut.reserved;
      held+=cut.reserved;
      n+=cut.orders;
    }
    require(!reserved && n==d.count,"group cutoff mismatch");
    orders+=n;
    if (!pending) added+=n-d.begin;
  }
  std::cout<<tag<<" groups="<<groups.size()<<" frozen="<<frozen<<" working="<<working
           <<" held="<<held<<" orders="<<orders<<" new="<<added<<" slots="<<slots<<std::endl;
  return frozen;
}

int run_groups(const Path& root,Scenario s) {
  require(s.segments==1 && !s.overlap && s.rounds>s.depth,"single segment with continuation required");
  require(!::mkdir(root.c_str(),0700),"new private directory required");
  std::signal(SIGPIPE,SIG_IGN);
  Resources pool(s.memory(),s.memory());
  Sessions groups;
  for (U i=0;i<s.accounts;++i) open_group(groups,root,s,i,pool);
  // All forked owners exit before this controller starts any new writer.
  const auto cutoff=std::max(s.depth,(s.rounds+1)/2);
  for (auto& d:groups) {
    std::unique_ptr<S::DailyCheckpoint> unused;
    d.lose(cutoff*d.s.routes(),false,unused);
  }
  group_progress(groups,"daily_groups_ready");
  std::string command;
  require(bool(std::getline(std::cin,command)),"explicit group resume required");
  const bool independent=resume_groups(groups,pool,command);
  if (group_progress(groups,"daily_groups_progress") && independent &&
      std::getline(std::cin,command) && command=="--requery-groups") {
    // A revoked post-activation term needs its own new cut. Never reuse
    // the previous grant or rewrite a writer left by a failed first try.
    for (auto& d:groups) if (!d.pending.empty() && d.term==d.w.term) {
      GroupQuery evidence(d,true);
      const auto request=evidence.request();
      evidence.result.owner=SupervisorV1::recover_daily(request.archives,request.plan,pool.readers(),
                                                       request.trusted,evidence.result.channels);
      evidence.finish();
    }
  }
  return group_progress(groups,"daily_groups_complete") ? 2 : 0;
}
}
}
