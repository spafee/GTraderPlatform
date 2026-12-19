#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/owner_archive_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <fstream>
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

void exercise(const Path& path,bool overflow) {
  Recorder recorder(scenario.scope,128);
  Gate gate;
  std::atomic<bool> finished{};
  std::atomic<bool> stopped{};
  ArchiveResultV1 result;
  assert(archive_owner_v1(path,scenario,recorder,stopped,Codec{}).status==Status::Forbidden);
  assert(!std::filesystem::exists(path));
  std::thread worker([&] {
    result=archive_owner_v1(path,scenario,recorder,stopped,Codec{},{&gate,nullptr,Gate::sync});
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
  assert(gate.syncs==3);
  if (overflow) {
    assert(result.status==Status::Loss && !result.seal);
    assert(recorder.cut().attempted==131 && recorder.cut().first_loss==130);
    return;
  }
  assert(result.status==Status::Sealed && result.seal);
  const auto seal=*result.seal;
  const auto load=[&](ReplaySealV1 proof) {
    return load_owner_archive_v1<U,U>(path,proof.manifest,proof,Codec{});
  };
  auto rows=load(seal);
  assert(rows && rows->size()==129);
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
      result=archive_owner_v1(file,scenario,recorder,stopped,Codec{},io);
    });
    worker.join();
    assert(!result.seal);
    if (fault==ShortWrite) assert(writes==2 && std::filesystem::file_size(file)==9);
    if (fault==ShortWrite || fault==FailedSync) assert(result.status==Status::Unknown);
    else if (fault==Busy) {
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
  faults(dir);
  std::filesystem::remove_all(dir);
}
