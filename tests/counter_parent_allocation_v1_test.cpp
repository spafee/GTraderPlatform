#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>

namespace {
using namespace gtrader;
using namespace execution_projection;
using A=CounterParentAllocationV1;
using Entry=CounterStrategyInstanceV1;
using Trade=CounterTradeV1;
using Status=CounterOrderStatusV1;
using Word=A::Word;
constexpr auto buy=contracts::Side::Buy;
constexpr Entry alpha{11,10,9},beta{17,20,4};
constexpr std::array parents{A::Parent{1,alpha,10},A::Parent{2,beta,6}};
// Parent 1 owns part of slot 0 and all of slot 1, even though beta submits slot 1.
const std::array children{A::Child{0,alpha,{{1,2},{2,2}}},A::Child{1,beta,{{1,4}}},
                          A::Child{3,beta,{{2,4}}}};

A::Evidence proof(const Trade& trade,std::vector<A::Share> shares) {
  return {std::make_shared<const Trade>(trade),std::move(shares)};
}

void preissued_plan() {
  test::MemoryFixture f;
  constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
  constexpr CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86,2,false,true};
  const auto d=CounterStrategyDirectoryV1::make(range,3,7,std::array{alpha,beta},f.slots);
  auto input=children;
  const auto plan=A::make(parents,input);
  assert(d && plan && plan->parent_count()==2 && plan->fits(*d,4) && !plan->fits(*d,2));
  const auto issued=plan->binding();
  input[0].route=beta;
  assert(!issued.empty() && plan->binding()==issued && A::make(parents,input)->binding()!=issued);
  input[2].slot=64;
  assert(!A::make(parents,input)->fits(*d,4));
  input[2].slot=1;
  assert(!A::make(parents,input));
  auto target=parents;
  target[0].target_lots=5;
  assert(!A::make(target,children));
  assert(!A::make(std::array{parents[1],parents[0]},children));
  assert(!A::make(parents,std::array{A::Child{0,alpha,{{1,1},{1,3}}}}));
  assert(!A::make(parents,std::array{A::Child{0,alpha,{{3,4}}}}));
  assert(A::make(parents,std::array{A::Child{62,alpha,{{1,4}},2}})->fits(*d,4));
  assert(!A::make(parents,std::array{A::Child{63,alpha,{{1,4}},2}})->fits(*d,4));
  runtime::HotPathIoScopeV1 hot;
  assert(!plan->fits(*d,4) && !plan->project({},{}) && plan->binding().empty());
  assert(!A::make(parents,children) && plan->allows(0,alpha,4) && !plan->allows(0,beta,4));
  assert(!plan->child(2) && !plan->allows(1,beta,3) && *plan->child(1)==children[1]);
}

void exact_and_indivisible_fills() {
  const auto plan=A::make(parents,children);
  std::array orders{A::Order{0,alpha,4,3,1,Status::Working,"1","A"},
                    A::Order{1,beta,4,2,0,Status::Cancelled,"2","B"},
                    A::Order{3,beta,4,0,0,Status::Rejected,"3",""}};
  const Trade first{"A","1","T1",buy,1,99,true},second{"A","1","T2",buy,2,99,true};
  std::array trades{first,second,Trade{"B","2","T3",buy,2,99,true},first};
  const auto odd=proof(first,{{2,1}});
  assert(plan && !plan->project(orders,trades));
  const auto result=plan->project(orders,trades,std::array{odd});
  assert(result && result->trades.size()==3 && result->trades.at("T1")==odd.shares);
  assert((result->trades.at("T2")==std::vector<A::Share>{{1,1},{2,1}}));
  assert((result->parents.at(1)==A::State{parents[0],3,1,6}));
  assert((result->parents.at(2)==A::State{parents[1],2,0,4}));
  assert(plan->project({},{})->parents.at(2).remaining==6);
  std::swap(orders[0],orders[1]);
  std::swap(trades[0],trades[2]);
  assert(plan->project(orders,trades,std::array{odd})==result);
  auto wrong=first;
  ++wrong.price_ticks;
  assert(!plan->project(orders,trades,std::array{proof(wrong,{{2,1}})}));
  assert(!plan->project(orders,trades,std::array{proof(first,{{2,2}})}));
  assert(!plan->project(orders,trades,std::array{proof(first,{{3,1}})}));
  assert(!plan->project(orders,trades,std::array{odd,odd}));
  assert(!plan->project(orders,trades,std::array{odd,proof(second,{{1,2}})}));
  wrong.trade_id="extra";
  assert(!plan->project(orders,trades,std::array{odd,proof(wrong,{{2,1}})}));
  trades.back().price_ticks=101;
  assert(!plan->project(orders,trades,std::array{odd}));
  trades.back()=first;
  const auto refused=[&](A::Order row) {
    auto input=orders;
    input[1]=row;
    assert(!plan->project(input,trades,std::array{odd}));
  };
  refused({0,beta,4,3,1,Status::Working,"1","A"});
  refused({0,alpha,4,3,0,Status::Filled,"1","A"});
  refused({0,alpha,4,3,1,Status::Cancelled,"1","A"});
  refused({0,alpha,4,3,0,Status::Rejected,"1","A"});
  refused({0,alpha,4,3,0,Status::Working,"1","A"});
  refused({0,alpha,4,2,2,Status::Working,"1","A"});
}

void repeated_children() {
  const A::Child run{7,beta,{{1,2},{2,2}},2};
  const auto plan=A::make(parents,std::array{run});
  assert(plan && plan->child(7)==plan->child(8) && plan->allows(8,beta,4));
  assert(!plan->child(6) && !plan->child(9));
  assert(!A::make(parents,std::array{run,A::Child{8,beta,{{1,1}}}}));
  assert(A::make(parents,std::array{run,A::Child{9,beta,{{1,1}}}}));
  const auto repeat=[&](Word n) {
    return A::make(parents,std::array{A::Child{7,beta,run.shares,n}});
  };
  assert(!repeat(0) && !repeat(4)); // Parent 2 has only six lots.
  assert(repeat(1)->binding()!=plan->binding());
  const A::Order first{7,beta,4,4,0,Status::Filled,"7","A"};
  const A::Order second{8,beta,4,2,2,Status::Working,"8","B"};
  const Trade a{"A","7","T7",buy,4,99,true},b{"B","8","T8",buy,2,99,true};
  const auto r=plan->project(std::array{second,first},std::array{a,b});
  assert(r && (r->parents.at(1)==A::State{parents[0],3,1,6}));
  assert((r->parents.at(2)==A::State{parents[1],3,1,2}));
  assert(!plan->project(std::array{first,first},std::array{a}));
  // One child cannot spend the other child's allowance.
  const Trade small{"A","7","S",buy,1,99,true},large{"A","7","L",buy,3,99,true};
  assert(!plan->project(std::array{first},std::array{small,large},
      std::array{proof(small,{{1,1}}),proof(large,{{1,2},{2,1}})}));
  // A proof on slot 7 cannot remove the ambiguity on slot 8, even though
  // both children have the very same rule. The query interleaves the two.
  const Trade other{"B","8","D",buy,1,99,true},last{"B","8","E",buy,1,99,true};
  const std::array rows{large,other,small,last,large};
  const auto pin=proof(small,{{1,1}});
  assert(!plan->project(std::array{first,second},rows,std::array{pin,proof(last,{{2,1}})}));
  const auto mixed=plan->project(std::array{second,first},rows,
      std::array{proof(other,{{2,1}}),pin,proof(last,{{2,1}})});
  assert((mixed && mixed->trades.at("L")==std::vector<A::Share>{{1,1},{2,2}}));
  assert((mixed->parents.at(1)==A::State{parents[0],2,2,6}));
  assert((mixed->parents.at(2)==A::State{parents[1],4,0,2}));
}

void unique_residuals() {
  constexpr std::array targets{A::Parent{1,alpha,3},A::Parent{2,beta,1},A::Parent{3,beta,2}};
  const auto plan=A::make(targets,std::array{A::Child{0,alpha,{{1,3},{2,1},{3,2}}}});
  A::Order order{0,alpha,6,5,1,Status::Working,"1","A"};
  const Trade x{"A","1","X",buy,1,99,true},y{"A","1","Y",buy,1,99,true};
  const Trade z{"A","1","Z",buy,3,99,true};
  const std::array rows{x,y,z,x};
  const auto pin=proof(z,{{2,1},{3,2}});
  const auto r=plan->project(std::array{order},rows,std::array{pin});
  assert((r && r->trades.size()==3 && r->trades.at("X")==std::vector<A::Share>{{1,1}}));
  assert(r->trades.at("Y")==r->trades.at("X") && r->trades.at("Z")==pin.shares);
  assert((r->parents.at(1)==A::State{targets[0],2,1,0}));
  assert(!plan->project(std::array{order},rows,std::array{pin,proof(x,{{2,1}})}));
  assert(!plan->project(std::array{order},rows,std::array{pin,pin}));
  assert(!plan->project(std::array{order},rows,std::array{pin,proof(x,{})}));
  order.status=Status::Cancelled;
  order.working=0;
  const auto cancelled=plan->project(std::array{order},rows,std::array{pin});
  assert((cancelled && cancelled->parents.at(1)==A::State{targets[0],2,0,1}));
  // The two parents with the same owner still have distinct remaining caps.
  const auto other=proof(z,{{1,3}});
  assert(!plan->project(std::array{order},rows,std::array{other}));
  const Trade pair{"A","1","P",buy,2,99,true};
  assert(!plan->project(std::array{order},std::array{z,pair},std::array{other}));
  order.status=Status::Filled;
  order.filled=6;
  assert(!plan->project(std::array{order},std::array{z,pair,x},std::array{other}));
  const auto full=plan->project(std::array{order},std::array{z,pair,x},
                                std::array{proof(x,{{3,1}}),other});
  assert((full && full->trades.at("P")==std::vector<A::Share>{{2,1},{3,1}}));
  // The first share divides evenly, but the other two do not. Never
  // preserve an integral prefix of an indivisible allocation.
  const auto partial=A::make(targets,std::array{A::Child{0,alpha,{{1,2},{2,1},{3,1}}}});
  const Trade q{"A","1","Q",buy,2,99,true};
  const auto resolved=partial->project(std::array{A::Order{0,alpha,4,4,0,Status::Filled,"1","A"}},
      std::array{pair,q},std::array{proof(q,{{2,1},{3,1}})});
  assert((resolved && resolved->trades.at("P")==std::vector<A::Share>{{1,2}}));
}

// Independent oracle: enumerate every integer split of each fill. Count
// feasible assignments by trade identity, not by aggregate parent totals.
void exhaust_small_splits() {
  const auto shares=[](Word x,Word y) {
    std::vector<A::Share> v;
    if (x) v.push_back({1,x});
    if (y) v.push_back({2,y});
    return v;
  };
  for (Word a=1;a<=3;++a) for (Word b=1;b<=3;++b) {
    const Word total=a+b;
    const auto plan=A::make(parents,std::array{A::Child{0,alpha,shares(a,b)}});
    const auto check=[&](Word p,Word q,Word s,Word pin) {
      const Word filled=p+q+s,left=total-filled;
      const auto status=left ? Status::Working : Status::Filled;
      const std::array orders{A::Order{0,alpha,total,filled,left,status,"1","A"}};
      std::vector<Trade> rows{{"A","1","X",buy,p,99,true},{"A","1","Y",buy,q,99,true}};
      if (s) rows.push_back({"A","1","Z",buy,s,99,true});
      std::vector<A::Evidence> known;
      if (pin<=p) known.push_back(proof(rows.front(),shares(pin,p-pin)));
      Word solutions=0;
      A::Projection expected;
      const auto feasible=[&](Word n,Word x) {
        return n*a%total!=0 || x==n*a/total;
      };
      for (Word x=0;x<=p;++x) for (Word y=0;y<=q;++y) for (Word z=0;z<=s;++z) {
        const Word one=x+y+z,two=filled-one;
        if (one>a || two>b || (pin<=p && x!=pin) || !feasible(p,x) ||
            !feasible(q,y) || !feasible(s,z)) continue;
        ++solutions;
        expected.trades["X"]=shares(x,p-x);
        expected.trades["Y"]=shares(y,q-y);
        if (s) expected.trades["Z"]=shares(z,s-z);
        expected.parents[1]={parents[0],one,a-one,parents[0].target_lots-a};
        expected.parents[2]={parents[1],two,b-two,parents[1].target_lots-b};
      }
      const auto result=plan->project(orders,rows,known);
      assert(bool(result)==(solutions==1));
      if (result) assert(*result==expected);
      std::reverse(rows.begin(),rows.end());
      assert(plan->project(orders,rows,known)==result);
    };
    for (Word p=1;p<total;++p) for (Word q=1;q<=total-p;++q)
      for (Word s=0;s<=total-p-q;++s) for (Word pin=0;pin<=p+1;++pin) check(p,q,s,pin);
  }
}

void integer_boundaries() {
  constexpr Word top=UINT64_MAX;
  constexpr std::array targets{A::Parent{1,alpha,top},A::Parent{2,beta,top}};
  const auto issue=[&](Word a,Word b) {
    return A::make(targets,std::array{A::Child{0,alpha,{{1,a},{2,b}}}});
  };
  assert(!issue(top,1));
  assert(!A::make(targets,std::array{A::Child{top,alpha,{{1,1}},2}}));
  assert(!A::make(targets,std::array{A::Child{0,alpha,{{1,2}},top/2+1}}));
  const auto many=A::make(targets,std::array{A::Child{0,alpha,{{1,1}},top}});
  assert(many && many->child(top-1)==many->child(0) && !many->child(top));
  assert(many->binding().size()==A::make(targets,std::array{A::Child{0,alpha,{{1,1}}}})->binding().size());
  const auto project=[](const A& plan,Word total,Word fill) {
    const auto status=fill==total ? Status::Filled : Status::Working;
    return plan.project(std::array{A::Order{0,alpha,total,fill,total-fill,status,"X","Y"}},
                        std::array{Trade{"Y","X","T",buy,fill,99,true}});
  };
  // Raw multiplication overflows here even though the exact split fits.
  constexpr Word fill=top-3;
  const auto huge=project(*issue(top/3,2*(top/3)),top,fill);
  assert(huge && huge->parents.at(1).filled==fill/3 && huge->parents.at(2).filled==2*(fill/3));
  const std::array orders{A::Order{0,alpha,top,top,0,Status::Filled,"X","Y"}};
  const Trade unit{"Y","X","U",buy,1,99,true},rest{"Y","X","R",buy,top-1,99,true};
  const auto large=issue(top/3,2*(top/3));
  const std::array known{proof(unit,{{1,1}})};
  const auto full=large->project(orders,std::array{rest,unit},known);
  assert((full && full->trades.at("R")==std::vector<A::Share>{{1,top/3-1},{2,2*(top/3)}}));
  assert(!large->project(orders,std::array{rest,unit,Trade{"Y","X","V",buy,1,99,true}},known));
  for (Word a=1;a<=32;++a) for (Word b=1;b<=32;++b) {
    const auto plan=issue(a,b);
    for (Word n=1;n<=a+b;++n) {
      const auto r=project(*plan,a+b,n);
      assert(bool(r)==(n*a%(a+b)==0));
      if (r) assert(r->parents.at(1).filled==n*a/(a+b) && r->parents.at(2).filled==n*b/(a+b));
    }
  }
}
} // namespace

int main() {
  preissued_plan();
  exact_and_indivisible_fills();
  repeated_children();
  unique_residuals();
  exhaust_small_splits();
  integer_boundaries();
}
