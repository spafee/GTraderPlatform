#include <gtrader/trading_sim/grc2_transition_anchor_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>

#include "observed_pread.hpp"

using namespace gtrader;
using namespace gtrader::trading_sim;
namespace {
Grc2JournalBindingV1 binding() {
  return {{7,11,13},{{8,9},1,188,0x12345678},
          {{1,90,70,42},{10,11},0,0,0},
          {1,12,13,0x9abcdef0,14,15,256,0xabcdef01,16,17}};
}
Grc2RecordV1 record(std::uint64_t sequence) {
  const auto bound=binding();
  Grc2RecordV1 value{};
  value.identity=bound.identity;
  value.sequence=sequence;
  value.predecessor=bound.predecessor;
  value.ingress=bound.ingress_genesis;
  value.source_authority=bound.source_authority;
  value.command.risk_command_id=100+sequence;
  value.command.oms_command_id=200+sequence;
  value.command.intent={300+sequence,1,10,20,30,40,
                        contracts::Side::Buy,100,2,0};
  value.command.order_id=400+sequence;
  value.command.order_revision=1;
  value.command.reservation_id=500+sequence;
  value.prepared_status=RiskOmsStatusV1::Ready;
  value.prospective_token=600+sequence;
  return value;
}
std::filesystem::path temp_dir() {
  char name[]="/tmp/gtrader-grc2-anchor-XXXXXX";
  assert(::mkdtemp(name));
  return name;
}

void check_historical_prefix(const std::filesystem::path& dir) {
  const auto path=dir/"history.grc2";
  const auto witness=dir/"history.gra2";
  // The 173rd frame straddles byte 65536. Verify a historical ACK whose
  // preceding prefix contains this frame and whose target is read separately.
  constexpr std::size_t count=175;
  {
    Grc2CausalJournalV1 journal(path,binding(),count);
    Grc2TransitionAnchorV1 anchor(witness,path,binding(),
        Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
    for (std::size_t i=1;i<=count;++i) {
      const auto ack=journal.append(record(i));
      assert(ack && anchor.witness_write(*ack));
    }
  }
  Grc2TransitionAnchorV1 anchor(witness,path,binding(),
      Grc2AnchorOpenModeV1::RecoverExisting);
  Grc2CausalJournalV1 journal(path,binding(),count,
      Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
  assert(journal.healthy() && journal.recovered().size()==count);
  const auto& ack=journal.recovered()[count-2];
  const int fd=::open(path.c_str(),O_RDWR);
  struct stat log{},proof{};
  assert(fd>=0 && ::fstat(fd,&log)==0 && ::stat(witness.c_str(),&proof)==0);
  // Without a journal image the recovery scan must check even the later frame.
  ObservedRead incomplete{log.st_dev,log.st_ino,-1,log.st_size-1};
  observed_read=&incomplete;
  assert(!anchor.verifies_witnessed_ack(ack));
  observed_read=nullptr;
  assert(incomplete.fired && anchor.verifies_witnessed_ack(ack));
  assert(anchor.catch_up(journal.recovered()));
  const auto end=static_cast<off_t>(ack.byte_cut);
  const auto target=end-static_cast<off_t>(Grc2FrameV1{}.size());
  for (const auto offset:{off_t{65535},off_t{65536},target-1,target,end-1}) {
    ObservedRead fault{log.st_dev,log.st_ino,-1,offset};
    observed_read=&fault;
    assert(!anchor.verifies_witnessed_ack(ack));
    observed_read=nullptr;
    assert(fault.fired && fault.bytes==static_cast<std::size_t>(offset));
  }
  // The full witness image and the independent 52-byte target read must
  // both succeed, including the final byte of the later witness.
  constexpr off_t witness_size=52;
  for (const bool second_read:{false,true}) {
    const auto last=proof.st_size-1-(second_read ? witness_size : 0);
    ObservedRead fault{proof.st_dev,proof.st_ino,-1,last};
    fault.skip_hits=second_read ? 1 : 0;
    observed_read=&fault;
    assert(!anchor.verifies_witnessed_ack(ack));
    observed_read=nullptr;
    assert(fault.fired);
  }
  for (const auto sequence:{count-2,count-1}) {
    auto altered=record(sequence);
    ++altered.command.order_id;
    const auto other=encode_grc2(altered),original=encode_grc2(record(sequence));
    assert(other && original && *other!=*original);
    const auto at=static_cast<off_t>((sequence-1)*other->size());
    assert(::pwrite(fd,other->data(),other->size(),at)==static_cast<ssize_t>(other->size()));
    assert(!anchor.verifies_witnessed_ack(ack));
    assert(::pwrite(fd,original->data(),original->size(),at)==static_cast<ssize_t>(original->size()));
    assert(anchor.verifies_witnessed_ack(ack));
  }
  assert(::close(fd)==0);
  // Two chunks of the prefix followed by a separate target frame read.
  ObservedRead read{log.st_dev,log.st_ino};
  observed_read=&read;
  assert(anchor.verifies_witnessed_ack(ack));
  observed_read=nullptr;
  assert(read.bytes==ack.byte_cut && read.calls==3);
}
}
int main() {
  const auto dir=temp_dir();
  check_historical_prefix(dir);
  const auto log_path=dir/"commands.grc2";
  const auto anchor_path=dir/"transition.gra2";
  Grc2JournalAckV1 second{};
  {
    // A freshly verified prefix can accelerate only the exact matching
    // bytes. Exercise latest, historical and just-appended ACKs after reopen.
    const auto path=dir/"prefix.grc2";
    const auto anchor_file=dir/"prefix.gra2";
    std::array<Grc2JournalAckV1,4> acks{};
    {
      Grc2CausalJournalV1 journal(path,binding(),4);
      Grc2TransitionAnchorV1 anchor(anchor_file,path,binding(),
          Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
      for (std::size_t i=0;i<3;++i) {
        acks[i]=*journal.append(record(i+1));
        assert(anchor.witness_write(acks[i]));
      }
    }
    Grc2TransitionAnchorV1 anchor(anchor_file,path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    Grc2CausalJournalV1 journal(path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(anchor.catch_up(journal.recovered()));
    acks[3]=*journal.append(record(4));
    assert(anchor.witness_write(acks[3]));
    for (auto ack:acks) {
      assert(anchor.verifies_witnessed_ack(ack));
      ack.prefix_crc^=1;
      assert(!anchor.verifies_witnessed_ack(ack));
    }
    const int fd=::open(path.c_str(),O_RDWR);
    auto altered=record(2);
    ++altered.command.order_id;
    const auto substitute=encode_grc2(altered);
    assert(fd>=0 && substitute &&
           ::pwrite(fd,substitute->data(),substitute->size(),substitute->size())==
               static_cast<ssize_t>(substitute->size()) &&
           ::fsync(fd)==0 && ::close(fd)==0);
    assert(!anchor.verifies_witnessed_ack(acks[3]));
  }
  {
    Grc2CausalJournalV1 journal(log_path,binding(),4);
    assert(journal.healthy());
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
    assert(anchor.healthy() && anchor.witnessed_cut().sequence==0);
    Grc2TransitionAnchorV1 duplicate(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
    assert(duplicate.status()==Grc2AnchorStatusV1::AlreadyExists);
    const auto first=journal.append(record(1));
    assert(first);
    auto bad=*first;
    bad.frame_crc^=1;
    assert(!anchor.witness_write(bad) && anchor.healthy());
    bad=*first;
    bad.prefix_crc^=1;
    assert(!anchor.witness_write(bad) && anchor.healthy());
    bad=*first;
    ++bad.record.command.risk_command_id;
    assert(!anchor.witness_write(bad) && anchor.healthy());
    assert(first && anchor.witness_write(*first) &&
           anchor.witnessed_cut().sequence==1 &&
           anchor.witnessed_cut().prefix_crc==first->prefix_crc);
    assert(anchor.verifies_witnessed_ack(*first));
    assert(!anchor.verifies_witnessed_ack(bad));
    second=*journal.append(record(2));
    assert(!anchor.verifies_witnessed_ack(second));
    // Even a correctly framed older witness must still match the exact
    // witness that became durable for this journal.
    const auto other_path=dir/"other.gra2";
    Grc2CausalJournalV1 other_journal(dir/"other.grc2",binding(),4);
    Grc2TransitionAnchorV1 other(other_path,dir/"other.grc2",binding(),
        Grc2AnchorOpenModeV1::PublishNew,*other_journal.file_identity());
    auto alternative=record(1);
    ++alternative.command.order_id;
    const auto changed=other_journal.append(alternative);
    assert(changed && other.witness_write(*changed));
    const auto tail=other_journal.append(record(2));
    assert(tail && other.witness_write(*tail) && other.verifies_witnessed_ack(*tail));
    const int original=::open(anchor_path.c_str(),O_RDONLY);
    const int replaced=::open(other_path.c_str(),O_RDWR);
    std::array<std::uint8_t,52> replacement{},saved{};
    assert(original>=0 && replaced>=0 &&
           ::pread(original,replacement.data(),52,236)==52 &&
           ::pread(replaced,saved.data(),52,236)==52 && saved!=replacement);
    assert(::pwrite(replaced,replacement.data(),52,236)==52 && ::fsync(replaced)==0);
    assert(!other.verifies_witnessed_ack(*tail));
    const auto third=other_journal.append(record(3));
    assert(third && !other.witness_write(*third) && other.witnessed_cut().sequence==2);
    assert(::pwrite(replaced,saved.data(),52,236)==52 && ::fsync(replaced)==0);
    assert(other.verifies_witnessed_ack(*tail));
    // Leave the valid, unrelated first witness in place across restart.
    assert(::pwrite(replaced,replacement.data(),52,236)==52 && ::fsync(replaced)==0);
    assert(::close(original)==0 && ::close(replaced)==0);
  }
  {
    Grc2TransitionAnchorV1 anchor(dir/"other.gra2",dir/"other.grc2",binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(anchor.healthy() && anchor.witnessed_cut().sequence==2);
    Grc2CausalJournalV1 journal(dir/"other.grc2",binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy() && journal.recovered().size()==3);
    assert(!anchor.verifies_witnessed_ack(journal.recovered()[1]));
    assert(!anchor.catch_up(journal.recovered()) &&
           anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
    assert(!anchor.verifies_witnessed_ack(journal.recovered()[1]));
    assert(std::filesystem::file_size(dir/"other.gra2")==236+2*52);
  }
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    // Crash after journal fsync, before witness/owner ACK.
    assert(anchor.healthy() && anchor.witnessed_cut().sequence==1);
    Grc2CausalJournalV1 journal(log_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy() && journal.recovered().size()==2);
    assert(anchor.catch_up(journal.recovered()) &&
           anchor.witnessed_cut().sequence==2 &&
           anchor.witnessed_cut().prefix_crc==second.prefix_crc);
    assert(anchor.verifies_witnessed_ack(journal.recovered()[0]));
    assert(anchor.verifies_witnessed_ack(second));
    auto altered=second;
    altered.prefix_crc^=1;
    assert(!anchor.verifies_witnessed_ack(altered));
    const int fd=::open(log_path.c_str(),O_RDWR);
    assert(fd>=0);
    char saved{};
    assert(::pread(fd,&saved,1,40)==1);
    const char changed=static_cast<char>(saved^1);
    assert(::pwrite(fd,&changed,1,40)==1 && ::fsync(fd)==0);
    assert(!anchor.verifies_witnessed_ack(journal.recovered()[0]));
    assert(!anchor.verifies_witnessed_ack(second));
    assert(::pwrite(fd,&saved,1,40)==1 && ::fsync(fd)==0);
    ::close(fd);
    assert(anchor.verifies_witnessed_ack(journal.recovered()[0]));
    assert(anchor.verifies_witnessed_ack(second));
    const auto moved_log=dir/"commands-moved.grc2";
    std::filesystem::rename(log_path,moved_log);
    std::ofstream(log_path).close();
    assert(!anchor.verifies_witnessed_ack(journal.recovered()[0]));
    std::filesystem::remove(log_path);
    std::filesystem::rename(moved_log,log_path);
    const auto moved_anchor=dir/"anchor-moved.gra2";
    std::filesystem::rename(anchor_path,moved_anchor);
    std::ofstream(anchor_path).close();
    assert(!anchor.verifies_witnessed_ack(journal.recovered()[0]));
    std::filesystem::remove(anchor_path);
    std::filesystem::rename(moved_anchor,anchor_path);
    assert(anchor.verifies_witnessed_ack(journal.recovered()[0]));
  }
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(anchor.healthy());
    Grc2CausalJournalV1 journal(log_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy());
    const auto moved=dir/"transition-moved.gra2";
    std::filesystem::rename(anchor_path,moved);
    std::ofstream(anchor_path).close();
    assert(!anchor.catch_up(journal.recovered()) &&
           anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
    std::filesystem::remove(anchor_path);
    std::filesystem::rename(moved,anchor_path);
  }
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    Grc2CausalJournalV1 journal(log_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy() && journal.recovered().size()==2);
    // Replace an older journal frame after replay. It is still a valid
    // frame, but no longer the command seen by the recovering journal.
    const int fd=::open(log_path.c_str(),O_RDWR);
    auto alternative=record(1);
    ++alternative.command.order_id;
    const auto changed=encode_grc2(alternative),original=encode_grc2(record(1));
    assert(fd>=0 && changed && original && *changed!=*original);
    assert(::pwrite(fd,changed->data(),380,0)==380 && ::fsync(fd)==0);
    assert(!anchor.catch_up(journal.recovered()) &&
           anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
    assert(::pwrite(fd,original->data(),380,0)==380 && ::fsync(fd)==0 && ::close(fd)==0);
  }
  {
    // A caller cannot authorize a changed earlier command by keeping the
    // cut and checksum fields of the original recovered acknowledgement.
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    Grc2CausalJournalV1 journal(log_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy() && journal.recovered().size()==2);
    std::array forged{journal.recovered()[0],journal.recovered()[1]};
    ++forged[0].record.command.order_id;
    assert(!anchor.catch_up(forged) &&
           anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
  }
  {
    auto changed=binding();
    changed.source_authority.manifest_checksum^=1;
    Grc2TransitionAnchorV1 mismatch(anchor_path,log_path,changed,
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(mismatch.status()==Grc2AnchorStatusV1::BindingMismatch);
  }
  assert(::truncate(anchor_path.c_str(),236)==0);
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(anchor.healthy() && anchor.witnessed_cut().sequence==0);
    assert(!anchor.catch_up({}) &&
           anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
  }
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(anchor.healthy() && anchor.witnessed_cut().sequence==0);
    Grc2CausalJournalV1 journal(log_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy() && journal.recovered().size()==2);
    assert(anchor.catch_up(journal.recovered()) &&
           anchor.witnessed_cut().sequence==2);
  }
  assert(::truncate(log_path.c_str(),380)==0);
  {
    Grc2TransitionAnchorV1 anchor(anchor_path,log_path,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(anchor.status()==Grc2AnchorStatusV1::BindingMismatch);
  }
  {
    const auto unsynced_log=dir/"unsynced.grc2";
    const auto unsynced_anchor=dir/"unsynced.gra2";
    Grc2CausalJournalV1 journal(unsynced_log,binding(),4);
    assert(journal.healthy());
    Grc2TransitionAnchorV1 anchor(unsynced_anchor,unsynced_log,binding(),
        Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity(),
        {0,false,true});
    assert(anchor.status()==Grc2AnchorStatusV1::IoError);
    Grc2TransitionAnchorV1 retry(unsynced_anchor,unsynced_log,binding(),
        Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
    assert(retry.status()==Grc2AnchorStatusV1::AlreadyExists);
  }
  {
    const auto damaged_log=dir/"damaged.grc2";
    const auto damaged_anchor=dir/"damaged.gra2";
    Grc2CausalJournalV1 journal(damaged_log,binding(),4);
    assert(journal.healthy());
    {
      Grc2TransitionAnchorV1 anchor(damaged_anchor,damaged_log,binding(),
          Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
      assert(anchor.healthy());
    }
    const int fd=::open(damaged_anchor.c_str(),O_RDWR);
    assert(fd>=0);
    char byte{};
    assert(::pread(fd,&byte,1,40)==1);
    byte^=1;
    assert(::pwrite(fd,&byte,1,40)==1 && ::fsync(fd)==0);
    ::close(fd);
    Grc2TransitionAnchorV1 corrupt(damaged_anchor,damaged_log,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(corrupt.status()==Grc2AnchorStatusV1::Corrupt);
  }
  {
    const auto partial_log=dir/"partial.grc2";
    const auto partial_anchor=dir/"partial.gra2";
    Grc2CausalJournalV1 journal(partial_log,binding(),4);
    assert(journal.healthy());
    {
      Grc2TransitionAnchorV1 anchor(partial_anchor,partial_log,binding(),
          Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity(),
          {0,false,false,13,false});
      assert(anchor.healthy());
      const auto write=journal.append(record(1));
      assert(write && !anchor.witness_write(*write) &&
             anchor.status()==Grc2AnchorStatusV1::IoError);
    }
    Grc2TransitionAnchorV1 torn(partial_anchor,partial_log,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(torn.status()==Grc2AnchorStatusV1::Corrupt);
  }
  {
    const auto sync_log=dir/"witness-sync.grc2";
    const auto sync_anchor=dir/"witness-sync.gra2";
    {
      Grc2CausalJournalV1 journal(sync_log,binding(),4);
      assert(journal.healthy());
      {
        Grc2TransitionAnchorV1 anchor(sync_anchor,sync_log,binding(),
            Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity(),
            {0,false,false,0,true});
        assert(anchor.healthy());
        const auto write=journal.append(record(1));
        assert(write && !anchor.witness_write(*write) &&
               anchor.status()==Grc2AnchorStatusV1::IoError);
      }
    }
    // The complete witness may have reached disk despite a failed sync.
    // It never produced an owner ACK, and restart validates both records.
    Grc2TransitionAnchorV1 recovered(sync_anchor,sync_log,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.witnessed_cut().sequence==1);
    Grc2CausalJournalV1 replay(sync_log,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},recovered.witnessed_cut());
    assert(replay.healthy() && replay.recovered().size()==1);
  }
  {
    const auto failed_anchor=dir/"recovery-sync.gra2";
    const auto failed_log=dir/"recovery-sync-anchor.grc2";
    {
      Grc2CausalJournalV1 journal(failed_log,binding(),4);
      assert(journal.healthy());
      Grc2TransitionAnchorV1 anchor(failed_anchor,failed_log,binding(),
          Grc2AnchorOpenModeV1::PublishNew,*journal.file_identity());
      assert(anchor.healthy());
      const auto write=journal.append(record(1));
      assert(write && anchor.witness_write(*write));
    }
    Grc2TransitionAnchorV1 anchor(failed_anchor,failed_log,binding(),
        Grc2AnchorOpenModeV1::RecoverExisting,{},
        {0,false,false,0,true});
    assert(anchor.healthy());
    Grc2CausalJournalV1 journal(failed_log,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{},anchor.witnessed_cut());
    assert(journal.healthy());
    assert(!anchor.catch_up(journal.recovered()) &&
           anchor.status()==Grc2AnchorStatusV1::IoError);
  }
  std::filesystem::remove_all(dir);
}
