#pragma once
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include "storage_v1.hpp"
#include <atomic>
#include <charconv>
#include <chrono>
#include <thread>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using S=ContinuousTradingV1;
using B=BusinessStepV1;
using D=MemorySettlementDeliveryV1;
using R=MemoryBusinessGroupV1::Replay;
using U=std::uint64_t;
using Path=std::filesystem::path;
using Storage=continuous_sim::StorageV1;
using Config=BusinessGroupConfigV1;
void require(bool ok,const char* step) {
  if (!ok) throw std::runtime_error(step);
}

// Cold continuous controller only. After the single durable intent, even an
// absent return receipt permits lookup only. A shutdown leaves the gap frozen.
inline D::Status submit_and_resolve(D& receipt,D::Consumer& sink,const Path& dir,
                                    const std::atomic<bool>& stop) {
  const auto attempt=receipt.submit_once(sink,dir);
  if (attempt!=D::Status::Unknown) return attempt;
  auto status=receipt.resolve(sink);
  if (status==D::Status::Unknown)
    std::cerr<<"settlement pending generation="<<receipt.key().scope.generation<<'\n';
  while (status==D::Status::Unknown && !stop.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!stop.load()) status=receipt.resolve(sink);
  }
  return status;
}

// One immutable snapshot per segment in a private offline directory.
// Publish with a no-replace link only after the entire file is synced.
class Sink final:public D::Consumer {
  Path dir_;
  U max_bytes_;
  static std::vector<U> encode(const D::Receipt& r) {
    const auto& k=r.key;
    std::vector<U> data{k.consumer,k.scope.tenant,k.scope.partition,k.scope.generation,
                        k.scope.revision,k.ordinal};
    data.insert(data.end(),r.committed.begin(),r.committed.end());
    return data;
  }
public:
  U stamp{};
  explicit Sink(Path dir,U max_bytes=66000):dir_(std::move(dir)),max_bytes_(max_bytes) {}
  D::Attempt submit(const D::Receipt& r,const D::Receipt* prior) override {
    if (prior) return D::Attempt::Rejected;
    const auto bytes=encode(r);
    const auto temp=dir_/"pending";
    const int fd=open(temp.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    if (fd<0) return D::Attempt::Unknown;
    const auto status=runtime::journal_commit_bytes_v1(fd,
        {reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()*sizeof(U)});
    if (close(fd) || status!=runtime::JournalCommitStatusV1::Durable ||
        link(temp.c_str(),(dir_/"committed").c_str())) return D::Attempt::Unknown;
    return D::Attempt::Submitted;
  }
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    const int fd=open(dir_.c_str(),O_RDONLY|O_DIRECTORY);
    if (fd<0) return {};
    const int rc=fsync(fd);
    if (close(fd) || rc) return {};
    std::ifstream file(dir_/"committed",std::ios::binary|std::ios::ate);
    const auto n=file.tellg();
    if (n<0 || U(n)>max_bytes_ || n%sizeof(U)) return {};
    std::vector<U> bytes(std::size_t(n)/sizeof(U));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()),n)) return {};
    auto header=encode({key,{}});
    if (bytes.size()<=header.size() || !std::equal(header.begin(),header.end(),bytes.begin())) return {};
    stamp=Storage::stamp(bytes);
    return D::Receipt{key,{bytes.begin()+header.size(),bytes.end()}};
  }
};
Config initial() {
  Config c{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  c.active_slots=2;
  c.memory_budget_bytes=1ULL<<20;
  BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      {{1,20,3,7},10,300,7,99,contracts::Side::Buy,100,1,99,1,10},
      {{1,1,"USD",2},{2,1,"America/New_York"},{1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}},
      902,1,802,602,2,91,43,1,{},1};
  c.partitions.push_back(p);
  return c;
}
}
