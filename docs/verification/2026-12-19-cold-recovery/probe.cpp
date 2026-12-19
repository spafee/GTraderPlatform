#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <vector>
#include <unistd.h>

using namespace gtrader::ems;
namespace {
thread_local std::size_t* peak{};
}
void* operator new(std::size_t bytes) {
  if (peak) *peak=std::max(*peak,bytes);
  if (auto* p=std::malloc(bytes ? bytes : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }

int main() {
  using Clock=std::chrono::steady_clock;
  std::puts("pairs,logical_bytes,packed_bytes,operation,trial,largest_new_bytes,elapsed_ns");
  for (const std::size_t count:{256,4096,32768,41527}) {
    char path[]="/tmp/gro2-cold-XXXXXX";
    assert(::mkdtemp(path));
    const std::filesystem::path root{path};
    std::vector<std::uint8_t> frames;
    std::uint64_t random=0x7187fda3a28b3c91ULL;
    for (std::size_t i=1;i<=count;++i) {
      Gro2RecordV1 ready,unknown;
      for (std::size_t field=0;field<46;++field) ready.fields[field]=field+1;
      ready.fields[0]=ready.fields[10]=i;
      ready.fields[11]=1;
      ready.fields[26]=0;
      for (auto field:{1,2,3,4,5,13,14,15,16,17,24,25}) {
        random^=random<<13;
        random^=random>>7;
        random^=random<<17;
        ready.fields[field]=random;
      }
      unknown.kind=Gro2KindV1::Unknown;
      unknown.fields[0]=i;
      for (const auto& record:{ready,unknown}) {
        auto frame=encode_gro2(record);
        assert(frame);
        frames.insert(frames.end(),frame->begin(),frame->end());
      }
    }
    std::array<std::uint8_t,32> digest{};
    assert(gtrader::runtime::plugin_sha256_bytes_v1(frames,digest));
    const auto retired=publish_gro2_packed_genesis_v1(root/"store"/"source.gro2",frames,digest,4096);
    assert(retired);
    const auto& snapshot=retired->snapshot;
    const auto& archive=snapshot.archive;
    for (int trial=0;trial<6;++trial) {
      auto measure=[&](const char* op,auto job) {
        std::size_t largest{};
        const auto start=Clock::now();
        peak=&largest;
        job();
        peak=nullptr;
        const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start);
        std::printf("%zu,%zu,%zu,%s,%d,%zu,%lld\n",count,frames.size(),
            static_cast<std::size_t>(archive.packed_bytes),op,trial,largest,
            static_cast<long long>(ns.count()));
      };
      measure("archive",[&] { assert(verify_gro2_segment_archive_v1(archive)); });
      measure("unknown",[&] {
        auto evidence=recover_gro2_split_unknown_v1(snapshot,count);
        assert(evidence && evidence->ready.fields[0]==count && evidence->unknown.fields[0]==count);
        assert(evidence->unknown_offset==frames.size()-Gro2FrameV1{}.size());
      });
    }
    std::filesystem::remove_all(root);
  }
}
