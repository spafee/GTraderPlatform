#include <time.h>
#include <sched.h>
#include <cstdio>
#include <array>
#include <algorithm>
#include <sys/resource.h>
using U=unsigned long long;
U now(clockid_t id=CLOCK_MONOTONIC){timespec t; clock_gettime(id,&t);return t.tv_sec*1000000000ULL+t.tv_nsec;}
int main(){
for(int c=0;c<4;++c){
 cpu_set_t set{}; CPU_SET(c,&set);if(sched_setaffinity(0,sizeof(set),&set))return 2;
 std::array<int,1000> h{},cpu{};
 rusage a,b;getrusage(RUSAGE_THREAD,&a);
 auto start=now(),prev=start,cp=now(CLOCK_THREAD_CPUTIME_ID);
 int gaps=0;
 while(prev<start+5000000000ULL){
 auto next=now(),ct=now(CLOCK_THREAD_CPUTIME_ID);
 if(next-prev>5000){int p=prev%1000000/1000;h[p]++;gaps++;cpu[p]+=ct-cp>5000;}
 prev=next;cp=ct;
 }
 getrusage(RUSAGE_THREAD,&b);
 printf("CPU %d gaps %d nivcsw %ld\n",c,gaps,b.ru_nivcsw-a.ru_nivcsw);
 for(int i=0;i<10;i++){auto k=std::max_element(h.begin(),h.end())-h.begin();printf("%ldus:%d/%d ",k,cpu[k],h[k]);h[k]=0;}puts("");
}
}
