#include <gtrader/runtime/simulated_etcd_gateway_txn_v1.hpp>
#include <gtrader/runtime/simulated_quorum_identity_file_v1.hpp>

#include <cassert>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

using namespace gtrader::runtime;

int main(int argc,char** argv) {
  if (argc!=5 && argc!=6) return 2;
  const auto cluster_id=std::strtoull(argv[1],nullptr,10);
  if (!cluster_id) return 2;
  EtcdGatewayConfigV1 c1,c2,c3;
  c1.endpoint=argv[2]; c2.endpoint=argv[3]; c3.endpoint=argv[4];
  c1.allow_insecure_loopback=true;
  c2.allow_insecure_loopback=true;
  c3.allow_insecure_loopback=true;
  EtcdGatewayTxnTransportV1 t1(c1),t2(c2),t3(c3);
  char directory_template[]="/tmp/gtrader-etcd-actor-XXXXXX";
  const auto temporary=::mkdtemp(directory_template);
  assert(temporary);
  const auto directory=std::filesystem::canonical(temporary);
  const auto first_path=directory/"receiver-a.wal";
  const auto child_path=directory/"receiver-b.wal";
  const auto third_path=directory/"writer-b.wal";
  const auto persist=[](const std::filesystem::path& path) {
    return [path](const SimulatedQuorumIdentityV1& value) {
      return SimulatedQuorumIdentityFileV1::append(path,value);
    };
  };
  const SimulatedFenceScopeV1 scope{91,92,93};
  const auto namespace_id="local-quorum-"+std::to_string(::getpid());
  SimulatedQuorumFenceV1 first(t1,scope,namespace_id,cluster_id,991,
                               persist(first_path));
  assert(first.initialize());
  const auto receiver=first.grant_receiver(0,101,1001);
  const auto writer=first.grant_writer(0,201,2001);
  assert(receiver && writer);
  assert(first.effect_snapshot(1));
  assert(first.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Applied);
  const bool partition=argc==6 && std::string(argv[5])=="--leader-partition";
  if (partition || (argc==6 && std::string(argv[5])=="--leader-loss")) {
    // Endpoint one is the original leader. In partition mode its client
    // remains reachable after both peer links have been cut.
    const auto phase=[](const char* name) {
      std::cout<<name<<std::endl;
      std::string ack;
      assert(std::getline(std::cin,ack) && ack=="NEXT");
    };
    const auto saved=SimulatedQuorumIdentityFileV1::read(first_path);
    assert(saved && SimulatedQuorumIdentityFileV1::append(child_path,*saved));
    phase("READY");
    SimulatedQuorumFenceV1 second(t2,*saved,persist(child_path));
    assert(second.recover());
    assert(second.grant_receiver(1,102,1002));
    // Discard the successful reply. A fresh client must recover the same
    // grant via the other surviving member, without advancing the term.
    const auto durable=SimulatedQuorumIdentityFileV1::read(child_path);
    assert(durable && SimulatedQuorumIdentityFileV1::append(third_path,*durable));
    SimulatedQuorumFenceV1 other(t3,*durable,persist(third_path));
    assert(other.recover());
    const auto promoted=other.grant_receiver(1,102,1002);
    assert(promoted && promoted->term==2 && promoted->owner_id==102);
    assert(!other.grant_receiver(1,103,1002) && !other.grant_receiver(1,103,1003));
    assert(other.effect_snapshot(1));
    using Result=SimulatedFenceSubmitV1;
    assert(other.submit(*receiver,*writer,11,"old")==Result::Fenced);
    assert(other.submit(*promoted,*writer,10,"two")==Result::Applied);
    assert(second.effect_snapshot(1));
    phase("MAJORITY");
    if (partition) {
      assert(first.submit(*receiver,*writer,11,"isolated")==Result::Unavailable);
      assert(!first.grant_receiver(1,103,1003));
      assert(!first.identity());
      // A process starting from the pre-partition file still needs a
      // linearizable authority read. Neither local token is a fresh grant.
      const auto old=SimulatedQuorumIdentityFileV1::read(first_path);
      assert(old);
      SimulatedQuorumFenceV1 isolated(t1,*old,persist(first_path));
      assert(!isolated.recover());
      assert(!isolated.grant_receiver(1,103,1003));
      assert(!isolated.grant_writer(1,202,2002));
      assert(isolated.submit(*receiver,*writer,11,"restart")==Result::Unavailable);
      // The majority can independently reopen and replay the confirmed
      // operation before any links have been restored.
      const auto latest=SimulatedQuorumIdentityFileV1::read(child_path);
      assert(latest);
      SimulatedQuorumFenceV1 live(t2,*latest,persist(child_path));
      assert(live.recover());
      const auto replay=live.grant_receiver(1,102,1002);
      assert(replay && replay->term==2 && replay->owner_id==102);
      const auto effects=live.effect_snapshot(1);
      assert(effects && effects->size()==2);
      assert(live.submit(*replay,*writer,10,"two")==Result::Replay);
      assert(live.submit(*receiver,*writer,11,"old")==Result::Fenced);
    } else {
      assert(second.submit(*promoted,*writer,11,"unconfirmed")==Result::Unavailable);
      assert(!second.grant_receiver(2,103,1003));
    }
    phase("MINORITY");
    const auto restart=SimulatedQuorumIdentityFileV1::read(child_path);
    assert(restart);
    SimulatedQuorumFenceV1 recovered(t2,*restart,persist(child_path));
    assert(recovered.recover());
    if (partition) {
      // A failed authority read latches the old instance unavailable.
      // Reopening its persisted identity must still fence the old token.
      assert(!first.recover());
      assert(first.submit(*receiver,*writer,11,"old")==Result::Unavailable);
      const auto local=SimulatedQuorumIdentityFileV1::read(first_path);
      assert(local);
      SimulatedQuorumFenceV1 rejoined(t1,*local,persist(first_path));
      assert(rejoined.recover());
      assert(rejoined.submit(*receiver,*writer,11,"old")==Result::Fenced);
    } else {
      assert(first.submit(*receiver,*writer,11,"old")==Result::Fenced);
    }
    const auto snapshot=recovered.effect_snapshot(1);
    assert(snapshot && snapshot->size()==2);
    assert(recovered.submit(*promoted,*writer,10,"two")==Result::Replay);
    const auto next=recovered.grant_receiver(2,103,1003);
    assert(next && next->term==3 && next->owner_id==103);
    assert(!other.grant_receiver(1,102,1002));
    assert(other.submit(*promoted,*writer,11,"stale")==Result::Fenced);
    assert(recovered.effect_snapshot(1));
    const auto successor=recovered.grant_writer(1,202,2002);
    assert(successor && successor->term==2 && successor->writer_id==202);
    assert(recovered.submit(*next,*writer,11,"stale-writer")==Result::Fenced);
    assert(recovered.submit(*next,*successor,11,"three")==Result::Applied);
    assert(recovered.submit(*next,*successor,11,"three")==Result::Replay);
    const auto final=recovered.effect_snapshot(1);
    assert(final && final->size()==3 && final->back().value=="three");
    std::filesystem::remove_all(directory);
    std::cout<<"RESTORED"<<std::endl;
    return 0;
  }
  if (argc==6) {
    if (std::string(argv[5])!="--quorum-probe") return 2;
    std::string line;
    std::cout<<"READY"<<std::endl;
    if (!std::getline(std::cin,line)) return 3;
    if (first.submit(*receiver,*writer,99,"after-loss")!=
        SimulatedFenceSubmitV1::Unavailable) return 4;
    std::cout<<"OUTAGE"<<std::endl;
    if (!std::getline(std::cin,line)) return 5;
    const auto restored=first.submit(*receiver,*writer,99,"after-loss");
    if (restored!=SimulatedFenceSubmitV1::Applied &&
        restored!=SimulatedFenceSubmitV1::Replay) return 6;
    std::cout<<"RESTORED"<<std::endl;
    assert(std::filesystem::remove(first_path));
    assert(std::filesystem::remove(directory));
    return 0;
  }
  const auto identity=first.identity();
  assert(identity);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    EtcdGatewayTxnTransportV1 child_transport(c2);
    if (!SimulatedQuorumIdentityFileV1::append(child_path,*identity))
      ::_exit(4);
    const auto loaded=SimulatedQuorumIdentityFileV1::read(child_path);
    if (!loaded) ::_exit(5);
    SimulatedQuorumFenceV1 child_receiver(child_transport,*loaded,
                                         persist(child_path));
    if (!child_receiver.recover()) ::_exit(1);
    const auto promoted=child_receiver.grant_receiver(1,102,1002);
    if (!child_receiver.effect_snapshot(1)) ::_exit(3);
    if (!promoted ||
        child_receiver.submit(*promoted,*writer,10,"two")!=
            SimulatedFenceSubmitV1::Applied) ::_exit(2);
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
  assert(first.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Fenced);
  const SimulatedFenceTokenV1 next_receiver{scope,2,102};
  const auto child_identity=SimulatedQuorumIdentityFileV1::read(child_path);
  assert(child_identity);
  SimulatedQuorumFenceV1 second(t2,*child_identity,persist(child_path));
  assert(second.recover());
  assert(second.effect_snapshot(1));
  assert(second.submit(next_receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Replay);
  assert(second.submit(next_receiver,*writer,10,"two")==
         SimulatedFenceSubmitV1::Replay);
  const auto second_identity=second.identity();
  assert(second_identity);
  assert(SimulatedQuorumIdentityFileV1::append(third_path,*second_identity));
  const auto loaded_third=SimulatedQuorumIdentityFileV1::read(third_path);
  assert(loaded_third);
  SimulatedQuorumFenceV1 third(t3,*loaded_third,persist(third_path));
  assert(third.recover());
  assert(third.effect_snapshot(1));
  const auto next_writer=third.grant_writer(1,202,2002);
  assert(next_writer);
  assert(first.submit(*receiver,*writer,9,"one")==
         SimulatedFenceSubmitV1::Fenced);
  assert(third.submit(next_receiver,*next_writer,9,"one")==
         SimulatedFenceSubmitV1::Replay);
  assert(third.submit(next_receiver,*next_writer,10,"two")==
         SimulatedFenceSubmitV1::Replay);
  const auto snapshot=third.effect_snapshot(1);
  assert(snapshot && snapshot->size()==2);
  assert((*snapshot)[0].value=="one" && (*snapshot)[1].value=="two");

  const auto race=[&](bool is_receiver,std::uint64_t expected,
                      std::uint64_t first_id,std::uint64_t second_id,
                      std::uint64_t first_request,
                      std::uint64_t second_request) {
    const auto base=third.identity();
    assert(base);
    const std::array<std::filesystem::path,2> paths{
        directory/(is_receiver ? "receiver-race-a.wal" : "writer-race-a.wal"),
        directory/(is_receiver ? "receiver-race-b.wal" : "writer-race-b.wal")};
    for (const auto& path:paths)
      assert(SimulatedQuorumIdentityFileV1::append(path,*base));
    int gate[2]{};
    assert(::pipe(gate)==0);
    std::array<pid_t,2> children{};
    for (std::size_t i=0;i<2;++i) {
      children[i]=::fork();
      assert(children[i]>=0);
      if (children[i]==0) {
        ::close(gate[1]);
        EtcdGatewayTxnTransportV1 transport(i==0 ? c2 : c3);
        const auto loaded=SimulatedQuorumIdentityFileV1::read(paths[i]);
        if (!loaded) ::_exit(10);
        SimulatedQuorumFenceV1 actor(transport,*loaded,persist(paths[i]));
        if (!actor.recover()) ::_exit(11);
        char signal{};
        if (::read(gate[0],&signal,1)!=1) ::_exit(12);
        const auto id=i==0 ? first_id : second_id;
        const auto request=i==0 ? first_request : second_request;
        const bool won=is_receiver ?
            actor.grant_receiver(expected,id,request).has_value() :
            actor.grant_writer(expected,id,request).has_value();
        ::_exit(won ? 0 : 1);
      }
    }
    ::close(gate[0]);
    const char signals[2]{'x','x'};
    assert(::write(gate[1],signals,2)==2);
    assert(::close(gate[1])==0);
    std::array<int,2> statuses{};
    for (std::size_t i=0;i<2;++i) {
      assert(::waitpid(children[i],&statuses[i],0)==children[i]);
      assert(WIFEXITED(statuses[i]));
      assert(WEXITSTATUS(statuses[i])<=1);
    }
    assert((WEXITSTATUS(statuses[0])==0) !=
           (WEXITSTATUS(statuses[1])==0));
    for (const auto& path:paths) assert(std::filesystem::remove(path));
    return WEXITSTATUS(statuses[0])==0 ? first_id : second_id;
  };
  const auto writer_winner=race(false,2,301,302,3001,3002);
  const SimulatedWriterFenceTokenV1 raced_writer{scope,3,writer_winner};
  assert(third.submit(next_receiver,*next_writer,11,"three")==
         SimulatedFenceSubmitV1::Fenced);
  const auto receiver_winner=race(true,2,401,402,4001,4002);
  const SimulatedFenceTokenV1 raced_receiver{scope,3,receiver_winner};
  assert(third.effect_snapshot(1));
  assert(third.submit(raced_receiver,raced_writer,11,"three")==
         SimulatedFenceSubmitV1::Applied);
  const auto final_snapshot=third.effect_snapshot(1);
  assert(final_snapshot && final_snapshot->size()==3);
  assert((*final_snapshot)[2].value=="three");
  assert(std::filesystem::remove(first_path));
  assert(std::filesystem::remove(child_path));
  assert(std::filesystem::remove(third_path));
  assert(std::filesystem::remove(directory));
}
