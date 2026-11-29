#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>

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
  char name[]="/tmp/gtrader-grc2-journal-XXXXXX";
  assert(::mkdtemp(name));
  return name;
}
Grc2JournalWitnessV1 witness(const Grc2JournalAckV1& ack) {
  return {{ack.device,ack.inode},ack.record.sequence,
          ack.byte_cut,ack.prefix_crc,ack.frame_crc};
}
Grc2JournalWitnessV1 genesis(Grc2FileIdentityV1 file) {
  return {file,0,0,0,0};
}
}
int main() {
  const auto dir=temp_dir();
  const auto path=dir/"commands.grc2";
  Grc2JournalAckV1 first{};
  Grc2JournalAckV1 second{};
  Grc2JournalAckV1 third{};
  Grc2FileIdentityV1 original_file{};
  {
    Grc2CausalJournalV1 journal(path,binding(),4);
    assert(journal.healthy() && journal.recovered().empty());
    original_file=*journal.file_identity();
    assert(original_file.device && original_file.inode);
    first=*journal.append(record(1));
    assert(first.byte_cut==380 && first.device && first.inode &&
           first.record.sequence==1 && first.frame_crc && first.prefix_crc);
    auto later=record(2);
    later.ingress.sequence=1;
    later.ingress.byte_size=512;
    later.ingress.prefix_crc32=0x87654321;
    second=*journal.append(later);
    assert(second.byte_cut==760 &&
           second.prefix_crc!=first.prefix_crc);
    assert(!journal.append(record(3))); // Ingress cut may not regress.
    assert(journal.healthy());
  }
  {
    Grc2CausalJournalV1 journal(path,binding(),4,
                                Grc2JournalOpenModeV1::RecoverExisting,
                                {},witness(second));
    assert(journal.healthy() && journal.recovered().size()==2 &&
           journal.next_sequence()==3 &&
           journal.recovered()[0].prefix_crc==first.prefix_crc &&
           journal.recovered()[1].record.ingress.sequence==1);
    auto third_record=record(3);
    third_record.ingress=journal.recovered()[1].record.ingress;
    const auto applied=journal.append(third_record);
    assert(applied);
    third=*applied;
  }
  {
    auto changed=binding();
    changed.source_authority.manifest_checksum^=1;
    Grc2CausalJournalV1 journal(path,changed,4,
                                Grc2JournalOpenModeV1::RecoverExisting,
                                {},witness(third));
    assert(journal.status()==Grc2JournalStatusV1::BindingMismatch);
  }
  {
    Grc2CausalJournalV1 full(path,binding(),2,
                             Grc2JournalOpenModeV1::RecoverExisting,
                             {},witness(third));
    assert(full.status()==Grc2JournalStatusV1::CapacityExceeded);
  }
  {
    Grc2CausalJournalV1 holder(path,binding(),4,
                               Grc2JournalOpenModeV1::RecoverExisting,
                               {},witness(third));
    assert(holder.healthy());
    Grc2CausalJournalV1 other(path,binding(),4,
                              Grc2JournalOpenModeV1::RecoverExisting,
                              {},witness(third));
    assert(other.status()==Grc2JournalStatusV1::WriterBusy);
    const auto moved=dir/"moved.grc2";
    std::filesystem::rename(path,moved);
    std::ofstream(path).put('x');
    auto fourth=record(4);
    fourth.ingress={{1,90,70,42},{10,11},1,512,0x87654321};
    assert(!holder.append(fourth));
    assert(holder.status()==Grc2JournalStatusV1::IoError);
    std::filesystem::remove(path);
    std::filesystem::rename(moved,path);
  }
  {
    Grc2CausalJournalV1 existing(path,binding(),4);
    assert(existing.status()==Grc2JournalStatusV1::AlreadyExists);
    Grc2CausalJournalV1 unanchored(path,binding(),4,
                                   Grc2JournalOpenModeV1::RecoverExisting);
    assert(unanchored.status()==Grc2JournalStatusV1::InvalidConfig);
    const auto moved=dir/"old.grc2";
    std::filesystem::rename(path,moved);
    std::ofstream(path).close();
    Grc2CausalJournalV1 replaced(path,binding(),4,
                                  Grc2JournalOpenModeV1::RecoverExisting,
                                  {},witness(third));
    assert(replaced.status()==Grc2JournalStatusV1::BindingMismatch);
    std::filesystem::remove(path);
    std::filesystem::rename(moved,path);
  }
  {
    const auto short_path=dir/"short.grc2";
    Grc2FileIdentityV1 short_file{};
    {
      Grc2CausalJournalV1 journal(short_path,binding(),4,
                                  Grc2JournalOpenModeV1::CreateIfMissing,
                                  {31,false,false});
      short_file=*journal.file_identity();
      assert(journal.healthy() && !journal.append(record(1)) &&
             journal.status()==Grc2JournalStatusV1::IoError);
    }
    Grc2CausalJournalV1 torn(short_path,binding(),4,
                             Grc2JournalOpenModeV1::RecoverExisting,
                             {},genesis(short_file));
    assert(torn.status()==Grc2JournalStatusV1::Corrupt);
  }
  {
    const auto sync_path=dir/"sync.grc2";
    Grc2FileIdentityV1 sync_file{};
    {
      Grc2CausalJournalV1 journal(sync_path,binding(),4,
                                  Grc2JournalOpenModeV1::CreateIfMissing,
                                  {0,true,false});
      sync_file=*journal.file_identity();
      assert(journal.healthy() && !journal.append(record(1)) &&
             journal.status()==Grc2JournalStatusV1::IoError);
    }
    // A failed sync gives no ACK. If the complete frame survives, startup
    // replays it exactly once rather than issuing a second admission.
    Grc2CausalJournalV1 recovered(sync_path,binding(),4,
                                   Grc2JournalOpenModeV1::RecoverExisting,
                                   {},genesis(sync_file));
    assert(recovered.healthy() && recovered.recovered().size()==1 &&
           recovered.recovered()[0].record.sequence==1);
  }
  {
    const auto barrier_path=dir/"recovery-sync.grc2";
    Grc2JournalAckV1 durable{};
    {
      Grc2CausalJournalV1 journal(barrier_path,binding(),4);
      assert(journal.healthy());
      durable=*journal.append(record(1));
    }
    Grc2CausalJournalV1 failed(barrier_path,binding(),4,
        Grc2JournalOpenModeV1::RecoverExisting,{0,true,false},
        witness(durable));
    assert(failed.status()==Grc2JournalStatusV1::IoError);
  }
  {
    const auto corrupt_path=dir/"corrupt.grc2";
    Grc2FileIdentityV1 corrupt_file{};
    {
      Grc2CausalJournalV1 journal(corrupt_path,binding(),4);
      corrupt_file=*journal.file_identity();
      assert(journal.healthy() && journal.append(record(1)));
    }
    const int fd=::open(corrupt_path.c_str(),O_RDWR);
    assert(fd>=0);
    char byte{};
    assert(::pread(fd,&byte,1,120)==1);
    byte^=1;
    assert(::pwrite(fd,&byte,1,120)==1 && ::fsync(fd)==0);
    ::close(fd);
    Grc2CausalJournalV1 corrupt(corrupt_path,binding(),4,
                                Grc2JournalOpenModeV1::RecoverExisting,
                                {},genesis(corrupt_file));
    assert(corrupt.status()==Grc2JournalStatusV1::Corrupt);
  }
  {
    const auto unsynced_path=dir/"unsynced.grc2";
    Grc2CausalJournalV1 unsynced(unsynced_path,binding(),4,
                                 Grc2JournalOpenModeV1::CreateIfMissing,
                                 {0,false,true});
    assert(unsynced.status()==Grc2JournalStatusV1::IoError);
    Grc2CausalJournalV1 retry(unsynced_path,binding(),4);
    assert(retry.status()==Grc2JournalStatusV1::AlreadyExists);
  }
  {
    const auto truncated_path=dir/"truncated.grc2";
    Grc2JournalAckV1 durable{};
    {
      Grc2CausalJournalV1 journal(truncated_path,binding(),4);
      assert(journal.healthy());
      durable=*journal.append(record(1));
    }
    assert(::truncate(truncated_path.c_str(),0)==0);
    Grc2CausalJournalV1 lost(truncated_path,binding(),4,
                             Grc2JournalOpenModeV1::RecoverExisting,
                             {},witness(durable));
    assert(lost.status()==Grc2JournalStatusV1::BindingMismatch);
  }
  std::filesystem::remove_all(dir);
}
