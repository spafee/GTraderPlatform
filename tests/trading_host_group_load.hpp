#pragma once

#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdio>

namespace gtrader::test {

class HostGroupLoadPartition {
  using Clock=std::chrono::steady_clock;
  using Submit=runtime::PartitionSubmitStatusV1;
  static constexpr std::size_t kMaxCommands=64;
  const unsigned partition_;
  const std::size_t count_;
  std::array<Clock::time_point,kMaxCommands> submitted_at_{},dispatch_at_{},done_at_{};
  std::size_t attempted_backpressure_{},submitted_{},queue_high_water_{};
  std::size_t previous_round_{},max_visit_gap_{},owner_backpressure_visits_{},dispatched_{};
  std::atomic<std::size_t> completed_{};

  static long long ns(Clock::duration interval) noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
  }

public:
  HostGroupLoadPartition(unsigned partition,std::size_t count) noexcept
      :partition_(partition),count_(count) {
    assert(count && count<=kMaxCommands);
  }

  [[nodiscard]] std::size_t submitted() const noexcept { return submitted_; }
  [[nodiscard]] bool submitted_all() const noexcept { return submitted_==count_; }
  [[nodiscard]] std::size_t completed() const noexcept {
    return completed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool completed_all() const noexcept { return completed()==count_; }

  // Producer-side timestamps become visible through the command's publication.
  template<class Enqueue,class Pending>
  bool offer(Enqueue&& enqueue,Pending&& pending) {
    assert(!submitted_all());
    submitted_at_[submitted_]=Clock::now();
    const auto status=enqueue(submitted_);
    if (status==Submit::Backpressure) {
      ++attempted_backpressure_;
      return false;
    }
    assert(status==Submit::Accepted);
    ++submitted_;
    queue_high_water_=std::max(queue_high_water_,pending());
    return true;
  }

  void visit(const runtime::PartitionVisitV1& visit,std::size_t round) noexcept {
    using Drain=runtime::PartitionDrainStatusV1;
    assert(visit.key.partition==partition_);
    if (previous_round_) max_visit_gap_=std::max(max_visit_gap_,round-previous_round_);
    previous_round_=round;
    if (visit.tick.command==Drain::Backpressure) ++owner_backpressure_visits_;
    if (visit.tick.command==Drain::Drained) {
      assert(dispatched_<count_);
      dispatch_at_[dispatched_++]=Clock::now();
    }
  }

  void complete(std::size_t one_based_index) noexcept {
    assert(one_based_index==completed_.load(std::memory_order_relaxed)+1 &&
           one_based_index<=dispatched_);
    done_at_[one_based_index-1]=Clock::now();
    completed_.store(one_based_index,std::memory_order_release);
  }

  // Use actual intervals from the joined owners, including overlap during a pause.
  [[nodiscard]] std::size_t overlapping_commands(const HostGroupLoadPartition& other) const {
    assert(completed_all() && other.completed_all());
    std::size_t overlap{};
    for (std::size_t i=0;i<count_;++i) {
      for (std::size_t j=0;j<other.count_;++j) {
        if (submitted_at_[i]<other.done_at_[j] && other.submitted_at_[j]<done_at_[i]) {
          ++overlap;
          break;
        }
      }
    }
    return overlap;
  }

  [[nodiscard]] Clock::time_point first_submission() const noexcept {
    assert(submitted_all());
    return submitted_at_.front();
  }

  [[nodiscard]] Clock::time_point last_completion() const noexcept {
    assert(completed_all());
    return done_at_[count_-1];
  }

  // The controller calls this after all owners join.
  void print() const {
    assert(completed_all() && submitted_all());
    std::printf("{\"partition\":%u,\"accepted\":%zu,\"elapsed_ns\":%lld,"
                "\"max_visit_gap_rounds\":%zu,\"command_queue_high_water\":%zu,"
                "\"producer_backpressure\":%zu,\"owner_backpressure_visits\":%zu",
        partition_,count_,ns(done_at_[count_-1]-submitted_at_[0]),
        max_visit_gap_,queue_high_water_,attempted_backpressure_,
        owner_backpressure_visits_);
    std::printf(",\"dispatch_wait_ns\":[");
    for (std::size_t i=0;i<count_;++i)
      std::printf("%s%lld",i ? "," : "",ns(dispatch_at_[i]-submitted_at_[i]));
    std::printf("],\"completion_ns\":[");
    for (std::size_t i=0;i<count_;++i)
      std::printf("%s%lld",i ? "," : "",ns(done_at_[i]-submitted_at_[i]));
    std::printf("]}");
  }
};

struct HostGroupLoad {
  static constexpr std::size_t kHotCount=64,kColdCount=8;
  HostGroupLoadPartition execution{7,2},hot{8,kHotCount},cold{9,kColdCount};
  std::atomic<bool> execution_backpressured{};
};

} // namespace gtrader::test
