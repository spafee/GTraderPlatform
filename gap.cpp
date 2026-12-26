#include <time.h>
#include <sched.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <sys/resource.h>
#include <thread>
#include <atomic>
using U=unsigned long long;
U now(clockid_t id=CLOCK_MONOTONIC){timespec t; clock_gettime(id,&t);return t.tv_sec*1000000000ULL+t.tv_nsec;}
void pin(int c){cpu_set_t set{};CPU_SET(c,&set);if(sched_setaffinity(0,sizeof(set),&set))abort();}
int main(){
 pin(3);
 for(int adjacent:{0,1,1,0}){
 std::atomic<bool> quit{};
 std::thread t([&]{pin(adjacent?2:0);std::vector<unsigned> d(131072,1);while(!quit.load()){for(auto& x:d)x=x*5+1;}printf("sum=%u ",d.back());});
 std::vector<U> times(40000),residue(1000),slow(1000);
 auto start=now()+100000000;
 U x=7;
 for(unsigned i=0;i<times.size();++i){
 auto target=start+i*250025ULL;
 while(now()<target)__builtin_ia32_pause();
 auto b=now();
 for(int k=0;k<4600;k++){x=x*13+5;asm volatile("":"+r"(x));}
 auto c=now();
 times[i]=c-b;auto j=b%1000000/1000;
 residue[j]++;slow[j]+=(c-b)>10000;
 }
 quit=true;t.join();
 std::sort(times.begin(),times.end());
 printf("same_core=%d median=%llu p99=%llu x=%llu\n",adjacent,times[20000],times[39600],x);
 for(int i=0;i<8;i++){auto k=std::max_element(slow.begin(),slow.end())-slow.begin();printf("%ldus:%llu/%llu ",k,slow[k],residue[k]);slow[k]=0;}puts("");
 }
}
