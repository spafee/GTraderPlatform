// Linux offline timer control, not a trading benchmark. Pin the timer and a
// bounded CPU competitor independently. No changes to host scheduling policy.
#define _GNU_SOURCE
#include <sched.h>
#include <sys/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long long Word;
enum { N=12000 };
static Word delay[N];
static Word now(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC,&t)) exit(2);
  return (Word)t.tv_sec*1000000000+t.tv_nsec;
}
static void pin(unsigned cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu,&set);
  if (sched_setaffinity(0,sizeof set,&set)) exit(2);
}
static Word wait_ns(FILE *file) {
  Word busy,wait,turns;
  rewind(file);
  if (fscanf(file,"%llu%llu%llu",&busy,&wait,&turns)!=3) exit(2);
  return wait;
}
static int compare(const void *a,const void *b) {
  const Word x=*(const Word*)a,y=*(const Word*)b;
  return (x>y)-(x<y);
}
int main(int argc,char **argv) {
  if (argc!=5) return 2;
  unsigned cpu=atoi(argv[1]),other=atoi(argv[2]),mode=atoi(argv[3]);
  if (cpu>=CPU_SETSIZE || other>=CPU_SETSIZE || mode>3) return 2;
  alarm(10);
  pin(cpu);
  FILE *stat=fopen("/proc/self/schedstat","r");
  if (!stat) return 2;
  wait_ns(stat);
  const Word start=now()+100000000;
  pid_t child=mode ? fork() : 0;
  if (child<0) return 2;
  if (mode && !child) {
    alarm(6);
    pin(other);
    struct sched_param p={0};
    if (mode==2 && sched_setscheduler(0,SCHED_IDLE,&p)) _exit(3);
    while (now()<start+N*250000ULL) {}
    _exit(0);
  }
  // Positive control: deliberately demote only the timer process.
  struct sched_param p={0};
  if (mode==3 && sched_setscheduler(0,SCHED_IDLE,&p)) return 2;
  if (atoi(argv[4]) && prctl(PR_SET_TIMERSLACK,1UL,0UL,0UL,0UL)) return 2;
  int slack=prctl(PR_GET_TIMERSLACK,0UL,0UL,0UL,0UL);
  if (slack<0) return 2;
  struct rusage before,after;
  if (getrusage(RUSAGE_SELF,&before)) return 2;
  Word over=0,queued=0,backlog=0,wait_total=0;
  for (unsigned i=0;i<N;i++) {
    Word due=start+i*250000ULL;
    struct timespec deadline={due/1000000000,due%1000000000};
    Word w=wait_ns(stat);
    int slept=now()<due;
    if (slept && clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&deadline,NULL)) return 2;
    Word t=now(),delta=wait_ns(stat)-w;
    if (t<due) return 2;
    delay[i]=t-due;
    wait_total+=delta;
    if (delay[i]>=1000000) {
      ++over;
      if (!slept) ++backlog;
      else if (delta>=delay[i]/2) ++queued;
    }
  }
  if (getrusage(RUSAGE_SELF,&after)) return 2;
  int status;
  if (child && (waitpid(child,&status,0)!=child || status)) return 2;
  qsort(delay,N,sizeof *delay,compare);
  printf("cpu=%u other=%u mode=%u slack=%d p99_ns=%llu max_ns=%llu slow=%llu backlog=%llu "
         "queued=%llu wait_ns=%llu minor=%ld major=%ld\n",cpu,other,mode,slack,
         delay[N*99/100],delay[N-1],over,backlog,queued,wait_total,
         after.ru_minflt-before.ru_minflt,after.ru_majflt-before.ru_majflt);
  return 0;
}
