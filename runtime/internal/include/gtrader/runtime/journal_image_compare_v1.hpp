#pragma once

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <algorithm>
#include <array>
#include <limits>
#include <unistd.h>
#if defined(__APPLE__)
#include <gtrader/runtime/journal_read_team_v1.hpp>
#endif

namespace gtrader::runtime {

// Scoped to a serialized background owner. The caller retains the descriptor,
// file identity checks and immutable reference until all reads have joined.
class ParallelJournalImagesV1 final {
  static inline thread_local ParallelJournalImagesV1* current_{};
  ParallelJournalImagesV1* const previous_{current_};
  const pid_t process_{::getpid()};
  static constexpr std::size_t block=64*1024;
#if defined(__APPLE__)
  JournalReadTeamV1 team_;
  static constexpr std::size_t lanes=JournalReadTeamV1::lanes;

  struct Batch {
    int fd;
    std::uint64_t offset;
    std::span<const std::uint8_t> image;
    std::array<bool,lanes> matched{};
    std::atomic<std::size_t> next{};
  };
  static void compare(void* context,std::size_t lane) noexcept {
    auto& batch=*static_cast<Batch*>(context);
    std::array<std::uint8_t,block> scratch;
    // Each ticket covers exactly one original read, including a short tail.
    const auto blocks=1+(batch.image.size()-1)/block;
    for (;;) {
      const auto ticket=batch.next.fetch_add(1,std::memory_order_relaxed);
      if (ticket>=blocks) break;
      const auto first=ticket*block;
      const auto length=std::min(block,batch.image.size()-first);
      const auto result=journal_compare_range_v1(batch.fd,batch.offset+first,
          batch.image.subspan(first,length),scratch);
      if (result.status!=JournalCompareStatusV1::Equal || result.matched_bytes!=length) return;
    }
    batch.matched[lane]=true;
  }
#endif
public:
  ParallelJournalImagesV1() { current_=this; }
  ~ParallelJournalImagesV1() { current_=previous_; }
  ParallelJournalImagesV1(const ParallelJournalImagesV1&)=delete;
  ParallelJournalImagesV1& operator=(const ParallelJournalImagesV1&)=delete;

  [[nodiscard]] static bool matches(int fd,std::uint64_t offset,
                                     std::span<const std::uint8_t> image) noexcept {
    if (HotPathIoScopeV1::active() || fd<0 || (current_ && current_->process_!=::getpid())) return false;
    constexpr auto limit=static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (!image.empty() && (offset>limit || image.size()-1>limit-offset)) return false;
#if defined(__APPLE__)
    if (current_ && image.size()>=8*block) {
      Batch batch{fd,offset,image};
      if (!current_->team_.run(&batch,compare)) return false;
      return std::all_of(batch.matched.begin(),batch.matched.end(),[](bool ok){ return ok; });
    }
#endif
    std::array<std::uint8_t,block> scratch;
    const auto result=journal_compare_range_v1(fd,offset,image,scratch);
    return result.status==JournalCompareStatusV1::Equal && result.matched_bytes==image.size();
  }
};

} // namespace gtrader::runtime
