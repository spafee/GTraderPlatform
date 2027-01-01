#pragma once
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include "storage_v1.hpp"
#include "offline_receipt_image_v1.hpp"
#include <array>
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

U elapsed_ns() {
  return U(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Cold proof and receipt publication only. Keep the journal's native write loop and
// error handling. Its sync callback runs once after the last byte is written.
struct ColdWriteTimes {
  U opened{},written{},synced{},closed{};
  runtime::JournalCommitIoV1 begin() {
    opened=elapsed_ns();
    return {this,nullptr,sync};
  }
  static int sync(void* context,int fd) noexcept {
    static_cast<ColdWriteTimes*>(context)->written=elapsed_ns();
    return ::fsync(fd);
  }
};

// One immutable snapshot per segment in a private offline directory.
// Publish with a no-replace link only after the entire file is synced.
class Sink final:public D::Consumer {
  using Header=std::array<U,6>;
  Path dir_;
  U max_bytes_;
public:
  struct Pending:ColdWriteTimes { U encoded{}; };
  U stamp{};
  explicit Sink(Path dir,U max_bytes=66000):dir_(std::move(dir)),max_bytes_(max_bytes) {}
  D::Attempt submit(const D::Receipt& r,const D::Receipt* prior) override {
    return publish(r,prior,nullptr);
  }
  D::Attempt publish(const D::Receipt& r,const D::Receipt* prior,Pending* timing,
                     OfflineReceiptImageV1* image=nullptr) {
    if (prior) return D::Attempt::Rejected;
    const auto bytes=OfflineReceiptImageV1::encode(r);
    if (timing) timing->encoded=elapsed_ns();
    if (image) {
      const auto raw=std::span{reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()*sizeof(U)};
      return timing && image->publish(dir_,r,raw,*timing,elapsed_ns) ?
          D::Attempt::Submitted : D::Attempt::Unknown;
    }
    const auto temp=dir_/"pending";
    const int fd=open(temp.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    if (fd<0) return D::Attempt::Unknown;
    runtime::JournalCommitIoV1 io{};
    if (timing) io=timing->begin();
    const auto status=runtime::journal_commit_bytes_v1(fd,
        {reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()*sizeof(U)},io);
    if (timing) timing->synced=elapsed_ns();
    const int closed=close(fd);
    if (timing) timing->closed=elapsed_ns();
    if (closed || status!=runtime::JournalCommitStatusV1::Durable ||
        link(temp.c_str(),(dir_/"committed").c_str())) return D::Attempt::Unknown;
    return D::Attempt::Submitted;
  }
  struct LookupTimes {
    U opened{},synced{},closed{},read{},stamped{};
  };
  std::optional<D::Receipt> lookup(const D::Key& key) override {
    return read_receipt(key,nullptr,nullptr);
  }
  std::optional<D::Receipt> read_receipt(const D::Key& key,LookupTimes* times,
                                         std::atomic<const char*>* phase) {
    if (phase) *phase="lookup_open";
    stamp=0;
    const int fd=open(dir_.c_str(),O_RDONLY|O_DIRECTORY);
    if (fd<0) return {};
    if (phase) *phase="lookup_sync";
    if (times) times->opened=elapsed_ns();
    const int rc=fsync(fd);
    if (times) times->synced=elapsed_ns();
    if (phase) *phase="lookup_close";
    if (close(fd) || rc) return {};
    if (times) times->closed=elapsed_ns();
    if (phase) *phase="lookup_read";
    std::ifstream file(dir_/"committed",std::ios::binary|std::ios::ate);
    const auto n=file.tellg();
    const auto expected=OfflineReceiptImageV1::header(key);
    Header actual;
    constexpr auto prefix=Header{}.size()*sizeof(U);
    if (n<0 || U(n)>max_bytes_ || n%sizeof(U) || U(n)<=prefix) return {};
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(actual.data()),prefix) || actual!=expected) return {};
    // Read the body into its final allocation. Keep the exact on-disk
    // stamp and let resolve() compare all words with the candidate.
    std::vector<U> body((std::size_t(n)-prefix)/sizeof(U));
    if (!file.read(reinterpret_cast<char*>(body.data()),body.size()*sizeof(U))) return {};
    if (times) times->read=elapsed_ns();
    if (phase) *phase="lookup_stamp";
    stamp=Storage::stamp(actual,body);
    if (times) times->stamped=elapsed_ns();
    if (phase) *phase="lookup_resolve";
    return D::Receipt{key,std::move(body)};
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
