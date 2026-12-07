#include <gtrader/ems/gro2_wal_v1.hpp>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

using namespace gtrader::ems;

namespace {
std::uint64_t parse_count(const char* value) {
  if (!value || !*value) return 0;
  errno=0;
  char* end{};
  const auto parsed=std::strtoull(value,&end,10);
  if (errno || end==value || *end!='\0' || parsed==0 || parsed>100000 ||
      std::to_string(parsed)!=value) return 0;
  return parsed;
}

struct TemporaryDirectory {
  std::string path;
  ~TemporaryDirectory() {
    if (!path.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(path,ignored);
    }
  }
};

struct SyncMeasurements {
  std::vector<std::uint64_t> samples;

  int operator()(int descriptor) {
    const auto start=std::chrono::steady_clock::now();
    const auto result=::fsync(descriptor);
    samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-start).count());
    return result;
  }
};

std::uint64_t nearest_rank(const std::vector<std::uint64_t>& sorted,
                           std::uint64_t numerator) {
  const auto rank=(sorted.size()*numerator+999)/1000;
  return sorted[rank-1];
}
} // namespace

int main(int argc,char** argv) {
  // Manual, offline measurement. No timing threshold is used as a test gate.
  if (argc!=2) {
    std::cerr<<"usage: gtrader_gro2_prefix_cost <ready-count>\n";
    return 2;
  }
  const auto count=parse_count(argv[1]);
  if (count==0) return 2;
  char directory[]="/tmp/gtrader-gro2-prefix-XXXXXX";
  if (!::mkdtemp(directory)) return 2;
  TemporaryDirectory cleanup{directory};
  const auto path=std::filesystem::path(directory)/"routes.gro2";
  try {
    std::vector<std::uint64_t> samples;
    samples.reserve(count);
    SyncMeasurements sync_measurements;
    sync_measurements.samples.reserve(count+1);
    int result=0;
    {
      Gro2WalV1 wal(path,Gro2WalOpenModeV1::CreateIfMissing,
          [&sync_measurements](int descriptor) {
            return sync_measurements(descriptor);
          });
      if (!wal.healthy()) result=1;
      for (std::uint64_t i=1;result==0 && i<=count;++i) {
        Gro2RecordV1 record;
        record.kind=Gro2KindV1::Ready;
        for (std::size_t field=0;field<46;++field) record.fields[field]=field+1;
        record.fields[0]=i;
        record.fields[10]=i;
        record.fields[11]=1;
        record.fields[26]=0;
        const auto start=std::chrono::steady_clock::now();
        if (wal.append_ready(record)!=Gro2ReadyStatusV1::Appended) {
          result=1;
          break;
        }
        samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count());
      }
      if (result==0) {
        const auto start=std::chrono::steady_clock::now();
        if (wal.append_unknown(count)!=Gro2UnknownStatusV1::Appended) result=1;
        else std::cout<<"unknown_ns="<<std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()<<'\n';
      }
      const auto read_stats=wal.read_stats();
      std::cout<<"pread_calls="<<read_stats.pread_calls
               <<" bytes_read="<<read_stats.bytes_read
               <<" complete_frames_read="<<read_stats.complete_frames_read
               <<'\n';
    }
    if (!sync_measurements.samples.empty()) {
      std::sort(sync_measurements.samples.begin(),sync_measurements.samples.end());
      std::uint64_t total{};
      for (const auto sample:sync_measurements.samples) total+=sample;
      std::cout<<"wal_sync_calls="<<sync_measurements.samples.size()
               <<" wal_sync_total_ns="<<total
               <<" wal_sync_p50_ns="<<nearest_rank(sync_measurements.samples,500)
               <<" wal_sync_p99_ns="<<nearest_rank(sync_measurements.samples,990)
               <<" wal_sync_p999_ns="<<nearest_rank(sync_measurements.samples,999)
               <<" wal_sync_max_ns="<<sync_measurements.samples.back()<<'\n';
    }
    if (result==0) {
      std::sort(samples.begin(),samples.end());
      std::cout<<"ready_count="<<count<<" frame_bytes="<<Gro2FrameV1{}.size()
               <<" file_bytes="<<std::filesystem::file_size(path)
               <<" ready_p50_ns="<<nearest_rank(samples,500)
               <<" ready_p99_ns="<<nearest_rank(samples,990)
               <<" ready_p999_ns="<<nearest_rank(samples,999)
               <<" ready_max_ns="<<samples.back()
               <<'\n';
    }
    return result;
  } catch (const std::exception& error) {
    std::cerr<<"GRO2 cost probe failed: "<<error.what()<<'\n';
    return 1;
  }
}
