#include <sys/inotify.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <cassert>
#include <cerrno>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using Clock=std::chrono::steady_clock;
using Ns=std::chrono::nanoseconds;
int main() {
  char name[]="queue-trial-XXXXXX";
  int file=::mkstemp(name);
  assert(file>=0);
  std::string path="/proc/self/fd/"+std::to_string(file);
  std::puts("trial,mode,observations,median_us,p99_us,max_us,mean_us");
  for(int trial=1; trial<=6; ++trial) {
    for(int j=0;j<2;++j) {
      bool fresh=(trial+j)%2;
      int fd=-1;
      std::vector<long> samples;
      long total=0;
      for(int i=0;i<201;i++) {
        auto t=Clock::now();
        if(fd<0) fd=::inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
        assert(fd>=0);
        int tag=::inotify_add_watch(fd,path.c_str(),IN_MODIFY|IN_ATTRIB|IN_MOVE_SELF|IN_DELETE_SELF);
        assert(tag>=0);
        pollfd check{fd,POLLIN,0};
        assert(::poll(&check,1,0)==0);
        if(fresh || i==200) { assert(::close(fd)==0);fd=-1; }
        else {
          assert(::inotify_rm_watch(fd,tag)==0);
          struct inotify_event msg{};
          assert(::read(fd,&msg,sizeof(msg))==sizeof(msg));
          assert(msg.wd==tag && msg.mask==IN_IGNORED && ::poll(&check,1,0)==0);
        }
        long ns=std::chrono::duration_cast<Ns>(Clock::now()-t).count();
        if(i!=0){samples.push_back(ns);total+=ns;}
      }
      std::sort(samples.begin(),samples.end());
      std::printf("%d,%s,200,%.3f,%.3f,%.3f,%.3f\n",trial,fresh?"fresh":"reuse",
         samples[99]/1e3,samples[197]/1e3,samples.back()/1e3,total/2e5);
    }
  }
  assert(::close(file)==0 && ::unlink(name)==0);
}
