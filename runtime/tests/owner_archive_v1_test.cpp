#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/owner_archive_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {
using namespace gtrader::runtime;
using U=std::uint64_t;
using Path=std::filesystem::path;
using Status=ArchiveStatusV1;
using Recorder=OwnerRecorderV1<U,U>;
constexpr ReplayManifestV1 scenario{{1,7,42,3},5,1,101,102,103,104,0};

struct Codec {
  static constexpr U domain=5,schema=1,width=2;
  std::array<U,width> encode(U lots,U filled) const { return {lots,filled}; }
  bool decode(std::span<const U> words,U& lots,U& filled) const {
    if (words.size()!=width || !words[0]) return false;
    lots=words[0];
    filled=words[1];
    return true;
  }
};

struct Strict:Codec { static constexpr bool ordinal_envelope=true; };

struct NoDecode:Codec {
  bool decode(std::span<const U>,U&,U&) const { std::abort(); }
};

bool publish(Recorder& recorder,U ordinal,U now,U lots=1) {
  HotPathIoScopeV1 hot;
  return recorder.record({ordinal,1,7,9,ordinal,80,81},500-ordinal,now,lots,ordinal);
}

struct Gate {
  std::atomic<bool> entered{},resume{};
  unsigned syncs{};
  static int sync(void* p,int fd) noexcept {
    auto& g=*static_cast<Gate*>(p);
    assert(!HotPathIoScopeV1::active());
    if (++g.syncs==1) {
      g.entered.store(true);
      while (!g.resume.load()) std::this_thread::yield();
    }
    return ::fsync(fd);
  }
};

void confirmed_ranges(const Path& source,const ReplaySealV1& seal) {
  const Path path=source.string()+".growing",old=source.string()+".old";
  constexpr U size=owner_frame_header_and_trailer_v1+8*Codec::width;
  std::string bytes(seal.file.length,'\0');
  assert(std::ifstream(source,std::ios::binary).read(bytes.data(),bytes.size()));
  assert(std::ofstream(path,std::ios::binary).write(bytes.data(),64*size));
  ArchiveDiagnosticV1 report;
  JournalCrc32V1 crc;
  VerifiedFileCutV1 prefix{};
  U seen=0;
  std::function<bool(U)> stage;
  const auto scan=[&](U after,U end,U limit=129) {
    const auto before=prefix;
    const auto prior=crc.value();
    seen=0;
    const bool ok=scan_confirmed_ordinal_range_v1<U,U>(path,scenario,Codec{},limit,after,end,
        [&](const auto& row) {
          assert(row.ordinal==after+(++seen) && row.expected==row.ordinal);
          return !stage || stage(row.ordinal);
        },report,crc,prefix);
    if (!ok) assert(prefix==before && crc.value()==prior);
    return ok;
  };
  assert(!scan(0,0) && !scan(0,65) && report.first.ordinal==65 && report.missing);
  assert(!scan(0,UINT64_MAX,UINT64_MAX) && !seen);
  prefix.inode=1;
  assert(!scan(0,64) && !seen);
  prefix={};
  {
    HotPathIoScopeV1 hot;
    assert(!scan(0,64) && !seen);
  }
  // A complete next batch and a torn tail may arrive while staging this one.
  stage=[&](U n) {
    if (n==1) {
      std::ofstream append(path,std::ios::app|std::ios::binary);
      assert(append.write(bytes.data()+64*size,65*size).put('x'));
    }
    return true;
  };
  assert(scan(0,64) && seen==64 && !report.first && !report.confirmed_through);
  const auto first=verified_file_cut_v1(path,{64*size,{}}).value();
  assert(prefix==first && prefix.file_size==129*size+1 && crc.value()==first.crc32);
  stage={};
  assert(!scan(63,129) && !scan(65,129) && !scan(64,129,128) && !seen);
  for (auto field:{&prefix.device,&prefix.inode,&prefix.length,&prefix.crc32,&prefix.file_size}) {
    ++*field;
    assert(!scan(64,129) && !seen);
    prefix=first;
  }
  const auto saved=crc;
  crc={};
  assert(!scan(64,129) && !seen);
  crc=saved;

  // Corrupt the join frame or the last frame of a multi-batch scan.
  for (U n:{64,129}) {
    const auto pos=n*size-1;
    auto write=[&](char v) {
      std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
      assert(file.seekp(pos).put(v));
    };
    write('x');
    assert(!scan(64,129) && report.first.field=="frame" && report.first.ordinal==n);
    write(bytes[pos]);
  }
  // Change a word in frame 65 and recompute its checksum. The framing alone
  // must not permit a clock regression across the interval boundary.
  const auto change=[&](U index,U value) {
    auto frame=bytes.substr(64*size,size);
    auto raw=std::span{reinterpret_cast<std::uint8_t*>(frame.data()),size};
    auto word=raw.subspan(10+8*index,8);
    detail::put_be(word,value);
    auto trailer=raw.last(8);
    detail::put_be(trailer,journal_crc32_v1(raw.first(size-8)));
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    assert(file.seekp(64*size).write(frame.data(),frame.size()));
  };
  change(22,131);
  assert(!scan(64,129) && !seen && report.first.ordinal==65 && report.first.field=="owner_ns");
  change(16,9);
  assert(!scan(64,129) && !seen && report.first.field=="identity");
  change(20,66);
  assert(!scan(64,129) && !seen && report.first.field=="ordinal");
  change(23,0);
  assert(!scan(64,129) && !seen && report.first.field=="payload");
  change(22,132);
  stage=[](U n) {return n!=128;};
  assert(!scan(64,129) && seen==64 && report.first.field=="transition");
  stage=[](U)->bool {throw 1;};
  assert(!scan(64,129) && seen==1);

  // Even after the last callback, reject a different inode at the same path.
  stage=[&](U n) {
    if (n==129) {
      std::filesystem::rename(path,old);
      assert(std::filesystem::copy_file(old,path));
    }
    return true;
  };
  assert(!scan(64,129) && seen==65);
  stage={};
  assert(!scan(64,129) && !seen);
  std::filesystem::remove(path);
  std::filesystem::create_symlink(old,path);
  assert(!scan(64,129) && !seen);
  std::filesystem::rename(old,path);
  stage=[&](U n) {
    if (n==129) std::filesystem::resize_file(path,129*size-1);
    return true;
  };
  assert(!scan(64,129) && seen==65);
  assert(!scan(64,129) && !seen);
  {
    std::ofstream append(path,std::ios::app|std::ios::binary);
    assert(append.put(bytes.back()).put('x'));
  }
  stage={};
  assert(scan(64,129) && seen==65 && !report.first && !report.missing);
  assert(prefix.length==seal.file.length && prefix.file_size==prefix.length+1 &&
         prefix.crc32==seal.file.crc32 && crc.value()==seal.file.crc32);
  // The join row is read again but belongs to the previous checksum.
  // Exercise full batches and short tails on either side of the join.
  const auto complete=prefix;
  for (U split:{1,63,64,65,66,127,128}) {
    crc={};
    prefix={};
    assert(scan(0,split) && seen==split);
    assert(prefix==verified_file_cut_v1(path,{split*size,{}}).value());
    // Failure after any completed batches must not publish partial progress.
    stage=[](U n) { return n!=129; };
    assert(!scan(split,129) && report.first.ordinal==129 && report.first.field=="transition");
    stage={};
    assert(scan(split,129) && seen==129-split && !report.first);
    assert(prefix==complete && crc.value()==seal.file.crc32);
  }
}

void exercise(const Path& path,bool overflow,ArchiveBatchV1 mode=ArchiveBatchV1::Standard) {
  Recorder recorder(scenario.scope,128);
  Gate gate;
  std::atomic<bool> finished{};
  std::atomic<bool> stopped{};
  ArchiveResultV1 result;
  ArchiveDiagnosticV1 report;
  assert(archive_owner_v1(path,scenario,recorder,stopped,Codec{}).status==Status::Forbidden);
  assert(!std::filesystem::exists(path));
  std::thread worker([&] {
    result=archive_owner_v1(path,scenario,recorder,stopped,Codec{},
                            {&gate,nullptr,Gate::sync},report,nullptr,mode);
    finished.store(true);
  });
  assert(publish(recorder,1,100));
  while (!gate.entered.load() && !finished.load()) std::this_thread::yield();
  assert(gate.entered.load());
  // The first sync is paused. Fill the entire ring before allowing it back.
  for (U i=2;i<=129;++i) assert(publish(recorder,i,100+i/2));
  if (overflow) {
    assert(!publish(recorder,130,165));
    assert(!publish(recorder,131,166));
  }
  stopped.store(true,std::memory_order_release);
  gate.resume.store(true);
  worker.join();
  assert(gate.syncs==(mode==ArchiveBatchV1::Burst ? 2u : 3u));
  assert(report.confirmed_through==129 && !report.uncertain);
  if (overflow) {
    assert(result.status==Status::Loss && !result.seal);
    assert(recorder.cut().attempted==131 && recorder.cut().first_loss==130);
    assert(report.first.ordinal==130 && report.first.field=="loss");
    assert(report.missing && report.missing->first==130 && report.missing->last==131);
    return;
  }
  assert(result.status==Status::Sealed && result.seal);
  assert(!report.first && !report.missing);
  const auto seal=*result.seal;
  const auto load=[&](ReplaySealV1 proof) {
    return load_owner_archive_v1<U,U>(path,proof.manifest,proof,Codec{});
  };
  confirmed_ranges(path,seal);
  auto rows=load(seal);
  assert(rows && rows->size()==129);
  U seen=0;
  ArchiveDiagnosticV1 scanned;
  const auto scan=[&](U limit,U fail_at) {
    seen=0;
    return scan_ordinal_archive_v1<U,U>(path,scenario,seal,Codec{},limit,[&](const auto& row) {
      assert(row.ordinal==++seen && row.expected==seen);
      return seen!=fail_at;
    },scanned);
  };
  assert(!scan(128,0) && !seen);
  assert(!scan(129,65) && scanned.first.ordinal==65 && scanned.first.field=="transition");
  assert(scan(129,0) && seen==129 && !scanned.first);
  for (U i=1;i<=129;++i) {
    const auto& row=rows->at(i-1);
    assert(row.ordinal==i && row.expected==i && row.source_ns==500-i);
    assert(row.owner_ns==100+i/2 && row.event.causation_id==81 && row.input==1);
  }
  {
    HotPathIoScopeV1 hot;
    assert(!load(seal));
  }
  auto other=seal;
  ++other.manifest.configuration;
  assert(!load(other));
  other=seal;
  other.manifest.experiment=true;
  assert(!load(other));
  other=seal;
  --other.cut.attempted;
  assert(!load(other));
  other=seal;
  other.cut.first_loss=1;
  assert(!load(other));

  std::ofstream(path,std::ios::app|std::ios::binary).put('x');
  assert(!load(seal));
  std::filesystem::resize_file(path,seal.file.length);
  assert(load(seal));
  // Even a fresh whole-file cut cannot repair a corrupt inner frame.
  std::fstream edit(path,std::ios::in|std::ios::out|std::ios::binary);
  edit.seekp(-1,std::ios::end);
  edit.put('x');
  edit.close();
  assert(!load(seal));
  other=seal;
  other.file=verified_file_cut_v1(path).value();
  assert(!load(other));
  std::filesystem::resize_file(path,seal.file.length-1);
  assert(!load(seal));
}

void interrupted(const Path& dir) {
  // Preload the queue so the two full batches and the final short one
  // are independent of the scheduler. The suffix may still be queued.
  enum Fault { SecondSync,LastSync,Payload,Time,SourceConflict };
  for (auto fault:{SecondSync,LastSync,Payload,Time,SourceConflict}) {
    const auto path=dir/("batch"+std::to_string(fault));
    Recorder recorder(scenario.scope,133);
    for (U i=1;i<=133;++i) {
      if (i==79 && fault==SourceConflict)
        assert(recorder.record({i,1,7,9,17,80,81},500-i,100+i,1,i));
      else assert(publish(recorder,i,i==79 && fault==Time ? 100 : 100+i,
                          i==79 && fault==Payload ? 0 : 1));
    }
    struct Sync { unsigned calls,fail; } sync{0,fault==SecondSync ? 2u :
                                              fault==LastSync ? 3u : 0u};
    JournalCommitIoV1 io{&sync,nullptr,[](void* context,int fd) noexcept {
      auto& s=*static_cast<Sync*>(context);
      if (++s.calls==s.fail) { errno=EIO; return -1; }
      return ::fsync(fd);
    }};
    std::atomic<bool> stopped{true};
    ArchiveResultV1 result;
    ArchiveDiagnosticV1 report;
    std::thread worker([&] {
      result=archive_owner_v1(path,scenario,recorder,stopped,Codec{},io,report);
    });
    worker.join();
    assert(!result.seal && !report.missing);
    if (sync.fail) {
      assert(sync.calls==sync.fail && result.status==Status::Unknown);
      assert(report.confirmed_through==(fault==SecondSync ? 64 : 128));
      assert(!report.first && report.uncertain);
      assert(report.uncertain->first==report.confirmed_through+1);
      assert(report.uncertain->last==(fault==SecondSync ? 128 : 133));
    } else {
      assert(result.status==Status::Invalid && !report.uncertain);
      assert(report.confirmed_through==(fault==SourceConflict ? 133 : 64));
      assert(report.first.ordinal==79);
      assert(report.first.field==(fault==Payload ? "payload" :
                                   fault==Time ? "owner_ns" : "producer_sequence"));
    }
  }
}

void rejected_batch_preserves_queue(const Path& dir) {
  using Batch=ArchiveBatchV1;
  for (auto mode:{static_cast<Batch>(1024),Batch::Snapshot}) {
    const auto path=dir/("rejected-"+std::to_string(unsigned(mode)));
    Recorder recorder(scenario.scope,2);
    assert(publish(recorder,1,101));
    const std::atomic<bool> not_stopped{false},stopped{true};
    std::thread worker([&] {
      // If the live request is admitted by mistake, fail its first short
      // commit immediately so the worker cannot wait for another row.
      JournalCommitIoV1 io{nullptr,nullptr,[](void*,int) noexcept { errno=EIO;return -1; }};
      ArchiveDiagnosticV1 report;
      const auto& state=mode==Batch::Snapshot ? not_stopped : stopped;
      const auto rejected=archive_owner_v1(path,scenario,recorder,state,Codec{},io,report,nullptr,mode);
      assert(rejected.status==Status::Invalid && !rejected.seal);
      assert(!report.confirmed_through && !report.uncertain && !report.first && !report.missing);
      assert(!std::filesystem::exists(path) && recorder.pending()==1);
      // A different thread must still be able to claim the consumer.
      std::thread retry([&] {
        const auto saved=archive_owner_v1(path,scenario,recorder,stopped,Codec{});
        assert(saved.seal && saved.seal->cut.attempted==1 && !recorder.pending());
      });
      retry.join();
    });
    worker.join();
  }
}

// A closed prefix has deterministic batch boundaries. The sync hook sees
// all bytes of the next batch, but only the preceding confirmed prefix.
void snapshot_batches(const Path& dir) {
  using Batch=ArchiveBatchV1;
  using Worker=AsyncArchiveWorkerV1;
  static_assert(unsigned(Batch::Standard)==64 && unsigned(Batch::Burst)==512 &&
                unsigned(Batch::Snapshot)==8192);
  static constexpr U count=2*8192+3,frame=owner_frame_header_and_trailer_v1+8*Codec::width;
  const auto save=[&](const Path& path,Batch batch,U fail=0) {
    Recorder recorder(scenario.scope,count);
    for (U i=1;i<=count;++i)
      assert(recorder.record({i,1,7,9,i,80,81},i,100+i,1,i));
    std::atomic<bool> stopped{true};
    ArchiveResultV1 result;
    ArchiveDiagnosticV1 report;
    Worker worker;
    struct Sync {
      Worker& worker;
      U limit,fail,calls{};
    } sync{worker,unsigned(batch),fail};
    JournalCommitIoV1 io{&sync,nullptr,[](void* context,int fd) noexcept {
      auto& s=*static_cast<Sync*>(context);
      const U prior=s.calls*s.limit;
      const auto progress=s.worker.progress();
      assert(progress.confirmed==prior && !progress.verified && prior<count);
      const U through=prior+std::min(s.limit,count-prior);
      assert(::lseek(fd,0,SEEK_CUR)==static_cast<off_t>(through*frame));
      if (++s.calls==s.fail) { errno=EIO;return -1; }
      return ::fsync(fd);
    }};
    worker.start([&](Worker& progress) {
      progress.request_stop();
      // A defaulted extra argument would still break typed SDK callbacks.
      using BatchWriter=ArchiveResultV1 (*)(const Path&,ReplayManifestV1,Recorder&,
          const std::atomic<bool>&,Strict&&,JournalCommitIoV1,ArchiveDiagnosticV1&,
          Worker*,Batch) noexcept;
      constexpr BatchWriter write_batch=&archive_owner_v1<U,U,Strict>;
      result=write_batch(path,scenario,recorder,stopped,Strict{},io,report,&progress,batch);
      return result.status==Status::Sealed;
    });
    worker.join();
    const auto progress=worker.progress();
    assert(!report.first && !report.missing && report.confirmed_through==progress.confirmed);
    if (fail) {
      const U prior=(fail-1)*sync.limit,through=prior+std::min(sync.limit,count-prior);
      assert(sync.calls==fail && result.status==Status::Unknown && !result.seal);
      assert(progress.state==Worker::State::Failed && progress.confirmed==prior && !progress.verified);
      assert(report.uncertain && report.uncertain->first==prior+1 && report.uncertain->last==through);
      assert(recorder.pending()==count-through);
      return std::string{};
    }
    assert(sync.calls==(count+sync.limit-1)/sync.limit && !report.uncertain && !recorder.pending());
    assert(progress.state==Worker::State::Drained && progress.confirmed==count && progress.verified==count);
    assert(result.seal && result.seal->cut.attempted==count && result.seal->file.length==count*frame);
    std::string bytes(result.seal->file.length,'\0');
    assert(std::ifstream(path,std::ios::binary).read(bytes.data(),bytes.size()));
    return bytes;
  };
  assert(save(dir/"snapshot",Batch::Snapshot)==save(dir/"burst",Batch::Burst));
  for (U fail:{1,2,3}) save(dir/("snapshot-fail-"+std::to_string(fail)),Batch::Snapshot,fail);
}

// Both forms must produce identical frames. A bad direct encoding is
// rejected before the next batch can be committed, even if it decodes.
void reusable_payload(const Path& dir) {
  struct Direct:Codec {
    const U* storage{};
    U calls{},corrupt{};
    void encode_into(std::span<U,width> out,U lots,U filled) {
      if (!calls) storage=out.data();
      assert(storage==out.data());
      out[0]=lots;
      out[1]=filled+(++calls==corrupt);
    }
  };
  const auto save=[&](const Path& file,auto& codec,bool valid) {
    Recorder recorder(scenario.scope,65);
    for (U i=1;i<=65;++i) assert(publish(recorder,i,100+i));
    std::atomic<bool> stopped{true};
    ArchiveDiagnosticV1 report;
    ArchiveResultV1 result;
    std::thread worker([&] {
      result=archive_owner_v1(file,scenario,recorder,stopped,codec,{},report,
                              nullptr,ArchiveBatchV1::Standard);
    });
    worker.join();
    if (!valid) {
      assert(!result.seal && report.confirmed_through==64 &&
             report.first.ordinal==65 && report.first.field=="payload");
      return std::string{};
    }
    assert(result.seal && report.confirmed_through==65);
    std::string bytes(result.seal->file.length,'\0');
    assert(std::ifstream(file,std::ios::binary).read(bytes.data(),bytes.size()));
    return bytes;
  };
  Codec original;
  Direct direct,wrong;
  assert(save(dir/"original",original,true)==save(dir/"direct",direct,true));
  assert(direct.calls==65);
  wrong.corrupt=65;
  save(dir/"wrong-direct",wrong,false);
}

// A duplicate of row one in the next batch is legal in the general
// redelivery format, but violates the stronger ordinal log contract.
void strict_stream(const Path& path) {
  Recorder recorder(scenario.scope,128);
  for (U i=1;i<=64;++i) assert(publish(recorder,i,100+i));
  assert(publish(recorder,1,165));
  std::atomic<bool> stopped{true};
  ArchiveDiagnosticV1 report;
  std::thread worker([&] {
    auto result=archive_owner_v1(path,scenario,recorder,stopped,Strict{},{},report);
    assert(!result.seal && report.first.ordinal==65 && report.first.field=="identity");
  });
  worker.join();
}

void rejected_scope_preserves_queue(const Path& path) {
  Recorder recorder(scenario.scope,2);
  assert(publish(recorder,1,101));
  std::atomic<bool> stopped{true};
  auto stale=scenario;
  ++stale.scope.generation;
  std::thread worker([&] {
    assert(archive_owner_v1(path,stale,recorder,stopped,Codec{}).status==Status::Invalid);
    assert(!std::filesystem::exists(path));
    // Keep this thread alive so a reused thread id cannot mask a leaked binding.
    std::thread retry([&] {
      const auto result=archive_owner_v1(path,scenario,recorder,stopped,Codec{});
      assert(result.seal && result.seal->cut.attempted==1);
      const auto rows=load_owner_archive_v1<U,U>(path,scenario,*result.seal,Codec{});
      assert(rows && rows->size()==1 && rows->front().ordinal==1);
    });
    retry.join();
  });
  worker.join();
}

void damaged(const Path& path) {
  Recorder recorder(scenario.scope,8);
  for (U i=1;i<=8;++i) assert(publish(recorder,i,100+i));
  std::atomic<bool> stopped{true};
  ArchiveResultV1 result;
  std::thread worker([&] {
    result=archive_owner_v1(path,scenario,recorder,stopped,Codec{});
  });
  worker.join();
  assert(result.seal);
  const auto seal=*result.seal;
  const U size=seal.file.length/8;
  ArchiveDiagnosticV1 report;
  const auto load=[&](const Path& source,const ReplaySealV1& proof) {
    return load_owner_archive_v1<U,U>(source,scenario,proof,Codec{},report);
  };
  const auto flip=[&] {
    std::fstream file(path,std::ios::in|std::ios::out|std::ios::binary);
    file.seekg(3*size);
    const auto byte=file.get();
    assert(byte!=EOF);
    file.seekp(3*size);
    file.put(static_cast<char>(byte^1));
    assert(file);
  };
  flip();
  assert(!load(path,seal) && report.first.ordinal==4 && report.first.field=="frame");
  flip();
  auto wrong=seal;
  wrong.file.crc32^=1;
  assert(!load(path,wrong) && !report.first && !report.missing && !report.uncertain);
  assert((!load_owner_archive_v1<U,U>(path,scenario,wrong,NoDecode{},report)));
  assert(load(path,seal) && !report.first && !report.confirmed_through);
  // Removing row four shifts rows five through eight without changing
  // their CRCs. A short file need not have lost its last ordinal.
  {
    std::string original(seal.file.length, '\0');
    assert(std::ifstream(path,std::ios::binary).read(original.data(),original.size()));
    auto shifted=original;
    shifted.erase(3*size,size);
    assert(std::ofstream(path,std::ios::binary).write(shifted.data(),shifted.size()));
    assert((!load_owner_archive_v1<U,U>(path,scenario,seal,NoDecode{},report)));
    assert(report.first.ordinal==4 && report.first.field=="ordinal" && !report.missing);
    assert(std::ofstream(path,std::ios::binary).write(original.data(),original.size()));
    assert(load(path,seal));
  }
  flip();
  std::filesystem::resize_file(path,size*7);
  assert((!load_owner_archive_v1<U,U>(path,scenario,seal,NoDecode{},report)));
  assert(report.first.ordinal==4 && report.first.field=="frame" && !report.missing);
  flip();
  for (U length:{size*6+1,size*6,U{0}}) {
    std::filesystem::resize_file(path,length);
    assert(!load(path,seal));
    assert(report.first.ordinal==length/size+1 && report.first.field=="coverage");
    assert(report.missing && report.missing->first==report.first.ordinal &&
           report.missing->last==8 && !report.uncertain);
  }
  const auto replacement=path.string()+".other";
  std::ofstream(replacement).put('x');
  assert(!load(replacement,seal) && !report.first && !report.missing);
}

void faults(const Path& dir) {
  enum Fault { ShortWrite,FailedSync,InvalidCodec,Clock,Busy,Hot,Conflict };
  for (auto fault:{ShortWrite,FailedSync,InvalidCodec,Clock,Busy,Hot,Conflict}) {
    const auto file=dir/std::to_string(fault);
    Recorder recorder(scenario.scope,2);
    assert(publish(recorder,1,101,fault==InvalidCodec ? 0 : 1));
    if (fault==Conflict)
      assert(recorder.record({2,1,7,9,1,80,81},498,101,1,2));
    else assert(publish(recorder,2,fault==Clock ? 100 : 101));
    std::atomic<bool> stopped{true};
    ArchiveResultV1 result;
    ArchiveDiagnosticV1 report;
    JournalCommitIoV1 io{};
    int writes=0;
    if (fault==ShortWrite) {
      io.context=&writes;
      io.write=[](void* p,int fd,const std::uint8_t* bytes,std::size_t) noexcept -> ssize_t {
        if (++*static_cast<int*>(p)==1) return ::write(fd,bytes,9);
        errno=EIO;
        return -1;
      };
    }
    if (fault==FailedSync) io.sync=[](void*,int) noexcept { errno=EIO; return -1; };
    if (fault==Busy) std::ofstream(file)<<"existing";
    std::thread worker([&] {
      std::optional<HotPathIoScopeV1> hot;
      if (fault==Hot) hot.emplace();
      result=archive_owner_v1(file,scenario,recorder,stopped,Codec{},io,report);
    });
    worker.join();
    assert(!result.seal);
    if (fault==ShortWrite) assert(writes==2 && std::filesystem::file_size(file)==9);
    if (fault==ShortWrite || fault==FailedSync) {
      assert(result.status==Status::Unknown && !report.confirmed_through && !report.first);
      assert(report.uncertain && report.uncertain->first==1 && report.uncertain->last==2);
    } else if (fault==Busy) {
      assert(result.status==Status::Unavailable && std::filesystem::file_size(file)==8);
    } else if (fault==Hot) {
      assert(result.status==Status::Forbidden && !std::filesystem::exists(file));
    } else assert(result.status==Status::Invalid);
  }
}
} // namespace

int main() {
  char tmp[]="/tmp/goa1-XXXXXX";
  assert(::mkdtemp(tmp));
  const Path dir{tmp};
  exercise(dir/"good",false);
  exercise(dir/"full",true);
  exercise(dir/"live-burst",false,ArchiveBatchV1::Burst);
  reusable_payload(dir);
  rejected_batch_preserves_queue(dir);
  snapshot_batches(dir);
  interrupted(dir);
  strict_stream(dir/"wrong-id");
  rejected_scope_preserves_queue(dir/"retry");
  damaged(dir/"damaged");
  faults(dir);
  std::filesystem::remove_all(dir);
}
