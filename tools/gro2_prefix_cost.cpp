#include <gtrader/ems/gro2_wal_v1.hpp>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

using namespace gtrader::ems;

namespace {
using Clock=std::chrono::steady_clock;

Gro2RecordV1 ready_record(std::uint64_t id) {
  Gro2RecordV1 record;
  record.kind=Gro2KindV1::Ready;
  for (std::size_t field=0;field<46;++field) record.fields[field]=field+1;
  record.fields[0]=id;
  record.fields[10]=id;
  record.fields[11]=1;
  record.fields[26]=0;
  return record;
}

std::uint64_t elapsed_ns(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
}

bool seed_history(const std::filesystem::path& path,std::uint64_t pairs) {
  std::ofstream out(path,std::ios::binary);
  for (std::uint64_t id=1;id<=pairs && out;++id) {
    Gro2RecordV1 unknown;
    unknown.kind=Gro2KindV1::Unknown;
    unknown.fields[0]=id;
    for (const auto& record:{ready_record(id),unknown}) {
      const auto frame=encode_gro2(record);
      if (!frame) return false;
      out.write(reinterpret_cast<const char*>(frame->data()),frame->size());
    }
  }
  out.close();
  if (!out) return false;
  const int descriptor=::open(path.c_str(),O_WRONLY|O_CLOEXEC);
  if (descriptor<0) return false;
  const bool synced=::fsync(descriptor)==0;
  const bool closed=::close(descriptor)==0;
  return synced && closed;
}

void report(std::string_view phase,std::vector<std::uint64_t>& samples,
            const Gro2ReadMetricsV1* reads=nullptr) {
  std::sort(samples.begin(),samples.end());
  const auto at=[&](std::size_t numerator) {
    return samples[(samples.size()*numerator-1)/1000];
  };
  std::cout<<"phase="<<phase<<" samples="<<samples.size()
           <<" p50_ns="<<at(500)<<" p99_ns="<<at(990)
           <<" p999_ns="<<at(999)<<" max_ns="<<samples.back();
  if (reads)
    std::cout<<" pread_calls_total="<<reads->pread_calls
             <<" pread_bytes_total="<<reads->bytes_returned;
  std::cout<<'\n';
}

int measure_fixed(const std::filesystem::path& path,std::uint64_t pairs,
    std::uint64_t sample_count) {
  if (!seed_history(path,pairs)) return 1;
  std::uint64_t sync_ns{};
  const auto reopen_start=Clock::now();
  Gro2WalV1 wal(path,Gro2WalOpenModeV1::RecoverExisting,[&](int descriptor) {
    const auto start=Clock::now();
    const auto status=::fsync(descriptor);
    sync_ns=elapsed_ns(start);
    return status;
  });
  const auto reopen_ns=elapsed_ns(reopen_start);
  if (wal.status()!=Gro2WalStatusV1::Ready) return 1;
  const auto seeded_bytes=std::filesystem::file_size(path);
  std::vector<std::uint64_t> scan,ready,unknown,ready_sync,unknown_sync;
  for (auto* samples:{&scan,&ready,&unknown,&ready_sync,&unknown_sync})
    samples->reserve(sample_count);
  reset_gro2_read_metrics_v1();
  for (std::uint64_t i=0;i<sample_count;++i) {
    const auto start=Clock::now();
    if (!wal.healthy()) return 1;
    scan.push_back(elapsed_ns(start));
  }
  const auto scan_reads=gro2_read_metrics_v1();
  reset_gro2_read_metrics_v1();
  for (std::uint64_t id=pairs+1;id<=pairs+sample_count;++id) {
    const auto record=ready_record(id);
    const auto ready_start=Clock::now();
    if (wal.append_ready(record)!=Gro2ReadyStatusV1::Appended) return 1;
    ready.push_back(elapsed_ns(ready_start));
    ready_sync.push_back(sync_ns);
  }
  const auto ready_reads=gro2_read_metrics_v1();
  reset_gro2_read_metrics_v1();
  for (std::uint64_t id=pairs+1;id<=pairs+sample_count;++id) {
    const auto unknown_start=Clock::now();
    if (wal.append_unknown(id)!=Gro2UnknownStatusV1::Appended) return 1;
    unknown.push_back(elapsed_ns(unknown_start));
    unknown_sync.push_back(sync_ns);
  }
  const auto unknown_reads=gro2_read_metrics_v1();
  std::cout<<"seed_pairs="<<pairs<<" seed_frames="<<2*pairs
           <<" frame_bytes="<<Gro2FrameV1{}.size()
           <<" verified_bytes_per_fixed_scan="<<seeded_bytes
           <<" reopen_ns="<<reopen_ns
           <<" final_file_bytes="<<std::filesystem::file_size(path)<<'\n';
  report("fixed_prefix_validation",scan,&scan_reads);
  report("ready_append",ready,&ready_reads);
  report("ready_fsync",ready_sync);
  report("unknown_append",unknown,&unknown_reads);
  report("unknown_fsync",unknown_sync);
  return 0;
}

std::uint64_t parse_count(const char* value,std::uint64_t maximum) {
  if (!value || !*value) return 0;
  errno=0;
  char* end{};
  const auto parsed=std::strtoull(value,&end,10);
  if (errno || end==value || *end!='\0' || parsed==0 || parsed>maximum ||
      std::to_string(parsed)!=value) return 0;
  return parsed;
}

struct TemporaryDirectory {
  const char* path{};
  ~TemporaryDirectory() {
    if (path) {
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
  const bool fixed=argc==4 && std::string_view(argv[1])=="--fixed";
  if (argc!=2 && !fixed) {
    std::cerr<<"usage: gtrader_gro2_prefix_cost <ready-count> or "
                "--fixed <seed-pairs> <sample-count>\n";
    return 2;
  }
  const auto count=parse_count(argv[fixed ? 2 : 1],100000);
  if (count==0) return 2;
  const auto sample_count=fixed ? parse_count(argv[3],1000) : 0;
  if (fixed && sample_count==0) return 2;
  char directory[]="/tmp/gtrader-gro2-prefix-XXXXXX";
  if (!::mkdtemp(directory)) return 2;
  TemporaryDirectory cleanup{directory};
  const auto path=std::filesystem::path(directory)/"routes.gro2";
  try {
    if (fixed) return measure_fixed(path,count,sample_count);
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
        const auto record=ready_record(i);
        const auto start=Clock::now();
        if (wal.append_ready(record)!=Gro2ReadyStatusV1::Appended) {
          result=1;
          break;
        }
        samples.push_back(elapsed_ns(start));
      }
      if (result==0) {
        const auto start=Clock::now();
        if (wal.append_unknown(count)!=Gro2UnknownStatusV1::Appended) result=1;
        else std::cout<<"unknown_ns="<<elapsed_ns(start)<<'\n';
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
