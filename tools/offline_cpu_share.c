// Linux offline control for taskset. Compare CFS siblings with one SCHED_IDLE.
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double stamp(clockid_t clock) {
  struct timespec t;
  if (clock_gettime(clock,&t)) exit(2);
  return t.tv_sec+1e-9*t.tv_nsec;
}
static void compare(int idle) {
  const double start=stamp(CLOCK_MONOTONIC)+0.05;
  const pid_t pid=fork();
  if (pid<0) exit(2);
  if (!pid && idle) {
    struct sched_param p={0};
    if (sched_setscheduler(0,SCHED_IDLE,&p) || sched_getscheduler(0)!=SCHED_IDLE) exit(2);
  }
  while (stamp(CLOCK_MONOTONIC)<start) usleep(100);
  const double before=stamp(CLOCK_PROCESS_CPUTIME_ID);
  while (stamp(CLOCK_MONOTONIC)<start+1.0) {}
  const double used=stamp(CLOCK_PROCESS_CPUTIME_ID)-before;
  printf("idle=%d role=%s cpu=%d used_s=%.6f\n",idle,pid?"normal":"sink",sched_getcpu(),used);
  fflush(stdout);
  if (!pid) _exit(0);
  int status;
  if (waitpid(pid,&status,0)!=pid || status) exit(2);
}
int main(void) {
  cpu_set_t mask;
  alarm(8);
  if (sched_getaffinity(0,sizeof mask,&mask) || CPU_COUNT(&mask)!=1 ||
      sched_getscheduler(0)!=SCHED_OTHER) return 2;
  compare(0);
  compare(1);
}
