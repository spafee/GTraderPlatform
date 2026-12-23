// Linux only. Relay synthetic mirror bytes over loopback to a stopped reader.
// The relay has no access to the trading queue and never writes a trading ACK.
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Linux socket ABI. Old userspace headers may predate the option.
#ifndef SO_MAX_PACING_RATE
#define SO_MAX_PACING_RATE 47
#endif
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int bound(int fd,int option) {
  int bytes=32768;
  socklen_t n=sizeof bytes;
  if (setsockopt(fd,SOL_SOCKET,option,&bytes,n) ||
      getsockopt(fd,SOL_SOCKET,option,&bytes,&n) || bytes<=0 || bytes>65536)
    exit(2);
  return bytes;
}

int main(int argc,char **argv) {
  if ((argc!=3 && argc!=4) || (argv[2][0]!='0' && argv[2][0]!='2') || argv[2][1]) return 2;
  const int mixed=argc==4 && !strcmp(argv[3],"mixed");
  alarm(35);
  int listener=socket(AF_INET,SOCK_STREAM,0);
  int rcv=bound(listener,SO_RCVBUF);
  struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
  socklen_t size=sizeof addr;
  if (bind(listener,(struct sockaddr*)&addr,size) ||
      getsockname(listener,(struct sockaddr*)&addr,&size) || listen(listener,1)) return 2;
  // A single preconnected pair. No third-party input goes to the sink.
  int fd=socket(AF_INET,SOCK_STREAM,0);
  int snd=bound(fd,SO_SNDBUF);
  unsigned rate=0;
  if (getenv("GTRADER_PROBE_PACING")) {
    const unsigned target=512*1024;
    socklen_t len=sizeof rate;
    if (setsockopt(fd,SOL_SOCKET,SO_MAX_PACING_RATE,&target,sizeof target) ||
        getsockopt(fd,SOL_SOCKET,SO_MAX_PACING_RATE,&rate,&len) ||
        len!=sizeof rate || rate!=target) {
      fprintf(stderr,"pacing_unavailable errno=%d\n",errno);
      return 3;
    }
  }
  if (connect(fd,(struct sockaddr*)&addr,size)) return 2;
  struct sockaddr_in peer,local;
  int rx=accept(listener,(struct sockaddr*)&peer,&size);
  if (rx<0 || getsockname(fd,(struct sockaddr*)&local,&size) ||
      peer.sin_port!=local.sin_port || peer.sin_addr.s_addr!=local.sin_addr.s_addr) return 2;
  close(listener);
  int gate[2];
  if (pipe(gate)) return 2;
  pid_t child=fork();
  if (child<0) return 2;
  if (!child) {
    alarm(30);
    close(fd);
    close(gate[1]);
    char start;
    if (read(gate[0],&start,1)!=1 || dup2(rx,STDIN_FILENO)<0) _exit(2);
    close(rx);
    close(gate[0]);
    if (argv[2][0]=='2') sleep(2);
    const rlim_t limit=(mixed ? 32 : 16)*1024*1024;
    struct rlimit file={limit,limit};
    if (setrlimit(RLIMIT_FSIZE,&file)) _exit(2);
    execl(argv[1],argv[1],"40000",argc==4 ? argv[3] : "normal",(char*)NULL);
    _exit(2);
  }
  close(rx);
  close(gate[0]);
  char buf[16384];
  ssize_t n;
  size_t total=0,first=0;
  struct timespec begin,end;
  while ((n=read(STDIN_FILENO,buf,sizeof buf))>0) {
    if (!total && clock_gettime(CLOCK_MONOTONIC,&begin)) return 2;
    ssize_t off=0;
    while (off<n) {
      ssize_t sent=send(fd,buf+off,n-off,MSG_DONTWAIT|MSG_NOSIGNAL);
      if (sent>0) {off+=sent; total+=sent; continue;}
      if (sent==0 || (errno!=EAGAIN && errno!=EWOULDBLOCK)) return 2;
      if (!first) {
        first=total;
        if (write(gate[1],"x",1)!=1) return 2;
        close(gate[1]);
      }
      struct pollfd p={fd,POLLOUT,0};
      if (poll(&p,1,6000)!=1 || !(p.revents&POLLOUT)) return 2;
    }
  }
  close(fd);
  if (n || !first || total!=(mixed ? 25760000 : 14720000)) return 2;
  int status;
  if (waitpid(child,&status,0)!=child || status) return 2;
  if (rate) {
    if (clock_gettime(CLOCK_MONOTONIC,&end)) return 2;
    double seconds=(double)(end.tv_sec-begin.tv_sec)+(end.tv_nsec-begin.tv_nsec)*1e-9;
    fprintf(stderr,"pacing_readback=%u elapsed=%.6f bytes_per_sec=%.0f\n",
            rate,seconds,total/seconds);
    // Allow a burst equal to both socket buffers. An overshoot proves
    // that a successful setsockopt alone does not enforce the budget.
    if (total>seconds*rate+snd+rcv) return 4;
  }
  fprintf(stderr,"rcvbuf=%d sndbuf=%d first_eagain=%zu total=%zu\n",rcv,snd,first,total);
  return 0;
}
