#pragma once
#include <array>
#include <cstdint>
#include <ostream>

namespace gtrader::continuous_sim {
// Compare complete BC samples and empty clock gaps with identical boundaries.
// The four categories distinguish a late start from a millisecond crossing.
struct CorePhase {
  using U=std::uint64_t;
  static constexpr U threshold=10000;
  static constexpr U window(U b) { return b%1000000/50000; }
  static constexpr U bucket(U b,U c) {
    return 2*(window(b)==19)+(b/1000000!=c/1000000);
  }
  static constexpr bool over(U b,U c) { return c-b>threshold; }

  // Classify by B alone, without conditioning on C crossing the boundary.
  std::array<U,50> first{};
  std::array<U,40> before{};
  std::array<U,10> edge{};
  void record(U b) {
    const auto us=b%1000000/1000;
    if (us<50) ++first[us];
    else if (us>=990) ++edge[us-990];
    else if (us>=950) ++before[us-950];
  }
  static void print(std::ostream& out,const auto& bins) {
    for (U i=0;i<bins.size();++i) out<<(i?",":"")<<bins[i];
  }
  // Each entry is misses/population for a one-microsecond start bin.
  // The last 50 us join the two existing clock-control ranges in time order.
  void report_edges(std::ostream& out,const CorePhase& all) const {
    const auto emit=[&](const auto& missed,const auto& total) {
      for (U i=0;i<missed.size();++i)
        out<<(i?",":"")<<missed[i]<<'/'<<total[i];
    };
    out<<"business_core_first_1us=";
    emit(first,all.first);
    out<<"\nbusiness_core_last_1us=";
    emit(before,all.before);
    out<<',';
    emit(edge,all.edge);
    out<<'\n';
  }
};
}  // namespace gtrader::continuous_sim
