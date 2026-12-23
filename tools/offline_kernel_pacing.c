// Linux offline negative control. Socket readback alone proves no rate bound.
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double seconds(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC,&t)) exit(2);
  return t.tv_sec+1e-9*t.tv_nsec;
}
static double transfer(unsigned rate) {
  const size_t total=4*1024*1024;
  char buf[16384]={0};
  int listener=socket(AF_INET,SOCK_STREAM,0);
  struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
  socklen_t n=sizeof addr;
  if (listener<0 || bind(listener,(struct sockaddr*)&addr,n) ||
      getsockname(listener,(struct sockaddr*)&addr,&n) || listen(listener,1)) exit(2);
  pid_t child=fork();
  if (child<0) exit(2);
  if (!child) {
    alarm(12);
    close(listener);
    int fd=socket(AF_INET,SOCK_STREAM,0);
    unsigned applied=0;
    n=sizeof applied;
    if (fd<0 || (rate && setsockopt(fd,SOL_SOCKET,SO_MAX_PACING_RATE,&rate,sizeof rate)) ||
        connect(fd,(struct sockaddr*)&addr,sizeof addr) ||
        (rate && (getsockopt(fd,SOL_SOCKET,SO_MAX_PACING_RATE,&applied,&n) ||
                  applied!=rate))) _exit(3);
    for (size_t left=total;left;) {
      ssize_t sent=write(fd,buf,left<sizeof buf?left:sizeof buf);
      if (sent<=0) _exit(4);
      left-=sent;
    }
    close(fd);
    _exit(0);
  }
  int fd=accept(listener,NULL,NULL),status;
  if (fd<0) exit(2);
  double start=seconds();
  ssize_t got;
  size_t bytes=0;
  while ((got=read(fd,buf,sizeof buf))>0) bytes+=got;
  double elapsed=seconds()-start;
  close(fd);
  close(listener);
  if (waitpid(child,&status,0)!=child || status || got || bytes!=total || elapsed<=0) exit(2);
  printf("requested_Bps=%u bytes=%zu seconds=%.6f received_Bps=%.0f\n",
         rate,bytes,elapsed,bytes/elapsed);
  return bytes/elapsed;
}
int main(void) {
  alarm(25);
  const unsigned cap=786432;
  const double baseline=transfer(0);
  const double paced=transfer(cap);
  if (baseline<2*cap) return 2;
  return paced>1.1*cap;
}
