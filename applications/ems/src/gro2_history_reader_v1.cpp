#include "gro2_history_reader_v1.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <gtrader/runtime/journal_read_team_v1.hpp>
#include <vector>

namespace gtrader::ems::detail {

struct Gro2HistoryReaderV1::Impl {
  static constexpr std::size_t block=192*1024;
  struct Lane {
    std::vector<std::uint8_t> buffer=std::vector<std::uint8_t>(block);
    bool matched{};
    std::chrono::nanoseconds comparison{};
  };
  std::array<Lane,runtime::JournalReadTeamV1::lanes> lanes;
  runtime::JournalReadTeamV1 team;
  bool failed{};

  struct Batch {
    int source,replica;
    Bytes expected;
    SourceCheck check;
    bool measure;
  };

  void compare(std::size_t i,const Batch& batch,std::atomic<std::size_t>& next_block) noexcept {
    auto& lane=lanes[i];
    // A ticket names exactly one descriptor and range in this batch.
    // Phase publishes the batch. Tickets only need uniqueness.
    const auto copies=batch.check ? 2U : 1U;
    // Even tiny fixtures must issue separate reads for each original shard.
    const auto width=std::min(block,batch.expected.size()/(lanes.size()/copies));
    const auto tickets=((batch.expected.size()-1)/width+1)*copies;
    lane.comparison={};
    lane.matched=false;
    for (;;) {
      const auto ticket=next_block.fetch_add(1,std::memory_order_relaxed);
      if (ticket>=tickets) break;
      const auto offset=(ticket/copies)*width;
      const auto bytes=batch.expected.subspan(offset,std::min(width,batch.expected.size()-offset));
      if (batch.check && ticket%copies==0) {
        if (!batch.check(batch.source,offset,bytes,lane.buffer)) return;
      } else {
        const auto result=runtime::journal_compare_range_v1(
            batch.replica,offset,bytes,lane.buffer,batch.measure);
        if (result.status!=runtime::JournalCompareStatusV1::Equal ||
            result.matched_bytes!=bytes.size()) return;
        lane.comparison+=result.comparison_time;
      }
    }
    lane.matched=true;
  }
  bool run(Batch next,std::chrono::nanoseconds* elapsed) noexcept {
    if (!team.available() || runtime::HotPathIoScopeV1::active() || failed || next.replica<0 ||
        next.expected.size()<4 || (next.check && (next.source<0 || next.source==next.replica)))
      return false;
    struct Work {
      Impl& reader;
      Batch& input;
      std::atomic<std::size_t> next_block{};
    } work{*this,next};
    if (!team.run(&work,[](void* context,std::size_t i) noexcept {
          auto& w=*static_cast<Work*>(context);
          w.reader.compare(i,w.input,w.next_block);
        })) return false;
    std::chrono::nanoseconds total{};
    for (const auto& lane:lanes) {
      if (!lane.matched) failed=true;
      total+=lane.comparison;
    }
    if (!failed && elapsed) *elapsed=total;
    return !failed;
  }
};

Gro2HistoryReaderV1::Gro2HistoryReaderV1():impl_(std::make_unique<Impl>()) {}
Gro2HistoryReaderV1::~Gro2HistoryReaderV1()=default;
runtime::JournalReadTeamV1& Gro2HistoryReaderV1::read_team() noexcept {
  return impl_->team;
}
bool Gro2HistoryReaderV1::pair(int source,int replica,Bytes expected,SourceCheck check,
                               std::chrono::nanoseconds* comparison) noexcept {
  return check && impl_->run({source,replica,expected,check,comparison!=nullptr},comparison);
}
bool Gro2HistoryReaderV1::seal(int file,Bytes expected) noexcept {
  return impl_->run({-1,file,expected,nullptr,false},nullptr);
}
} // namespace gtrader::ems::detail
