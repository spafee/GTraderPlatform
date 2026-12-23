// Offline companion to gtrader_memory_order_carry_v1_test --peer.
// stdin/stdout must be connected to the trusted test fixture only.
#include <gtrader/execution_projection/window_guard_v1.hpp>
#include <iostream>
#include <thread>
#include <sys/wait.h>
using Guard=gtrader::execution_projection::WindowGuardV1;
// In takeover mode keep a live, locally authorized old connection across
// the receiver's revocation. No successor identity comes from this peer.
static int old_sender() {
  const Guard::Binding window={{1,10,7,99,31,90,7,42,20241128,300,20,3,7,0,2}};
  Guard g(window,701,1000000000);
  std::cout<<701<<' '<<g.poll()<<std::endl;
  Guard::Observation o{window,0,0,0,0,0,0,false};
  for (auto& x:o.binding) if (!(std::cin>>x)) return 2;
  if (!(std::cin>>o.incarnation>>o.challenge>>o.term>>o.revision>>o.cut>>o.recovery
        >>o.allowed) || !g.apply(o) || !g.permits()) return 3;
  std::cout<<"submit 902 42"<<std::endl;
  std::string signal;
  if (!(std::cin>>signal) || signal!="deliver" || !g.permits()) return 4;
  std::cout<<"submit 903 42\ncancel 902 43"<<std::endl;
  unsigned term,orders,facts;
  if (!(std::cin>>signal>>term>>orders>>facts) || signal!="unique" ||
      term!=43 || orders!=2 || facts!=4) return 5;
  return 0;
}

int main(int argc,char** argv) {
  if (argc==2 && std::string(argv[1])=="--takeover") return old_sender();
  if (argc!=1) return 1;
  const Guard::Binding window={{1,10,7,99,32,90,7,44,20241129,300,20,3,8,0,4}};
  Guard g(window,701,1000000000);
  Guard::Observation first{window,0,0,0,0,0,0,false};
  for (int i=0;i<4;++i) {
    if (i==1) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1050));
      if (g.permits()) return 2;
    }
    const auto challenge=g.poll();
    if (!challenge) return 3;
    std::cout<<701<<' '<<challenge<<std::endl;
    Guard::Observation o{window,0,0,0,0,0,0,false};
    for (auto& x:o.binding) if (!(std::cin>>x)) return 4;
    if (!(std::cin>>o.incarnation>>o.challenge>>o.term>>o.revision
          >>o.cut>>o.recovery>>o.allowed)) return 5;
    if (o.allowed!=(i!=2) || g.apply(o)!=(i==0 || i==3) ||
        g.permits()!=(i==0 || i==3)) return 6+i;
    if (i==0) {
      first=o;
      const pid_t child=fork();
      if (!child) _exit(g.permits()?1:0);
      int status=0;
      if (child<0 || waitpid(child,&status,0)!=child || status!=0) return 10;
    }
  }
  if (!g.poll() || g.apply(first) || g.permits()) return 11;
  std::cerr<<"open expiry heartbeat-denied deficit recovered replay-denied fork-denied OK\n";
}
