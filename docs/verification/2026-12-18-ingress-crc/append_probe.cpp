#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution/ingress_journal.hpp>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

using namespace gtrader;
namespace fs=std::filesystem;
using Clock=std::chrono::steady_clock;
using Journal=execution::ExecutionIngressJournal;
constexpr execution::IngressStreamV1 stream{1,90,7,42};
#ifdef COUNT_CRC
std::uint64_t crc_bytes{};
#endif

static void append(Journal& journal,std::uint64_t sequence) {
  const auto outcome=journal.append_non_economic({1000+sequence,1,7,90,sequence,0,0,1});
  assert(outcome.ack==execution::AckLevel::BusinessApplied);
}

int main(int argc,char** argv) {
  assert(argc==4);
  const fs::path path(argv[1]);
  const auto base=std::stoull(argv[2]);
  const auto count=std::stoull(argv[3]);
  if (!base) {
    assert(!fs::exists(path));
    Journal seed(path,stream);
    for (std::uint64_t i=1;i<=count;++i) append(seed,i);
    assert(seed.validated_complete_prefix_cut()->sequence==count);
    return 0;
  }
  Journal journal(path,stream,{},execution::IngressOpenMode::RecoverExisting);
  const auto before=journal.validated_complete_prefix_cut();
  assert(before && before->sequence==base && before->byte_size==base*160);
#ifdef COUNT_CRC
  crc_bytes=0;
#endif
  const auto begin=Clock::now();
  for (std::uint64_t i=1;i<=count;++i) append(journal,base+i);
  const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
#ifdef COUNT_CRC
  const auto work=crc_bytes;
#else
  const std::uint64_t work=0;
#endif
  const auto after=journal.validated_complete_prefix_cut();
  const auto all=journal.validated_classified_prefix_cuts();
  assert(after && after->sequence==base+count && after->byte_size==(base+count)*160);
  assert(all && all->size()==base+count && all->back()==after);
  std::printf("%llu,%llu,%lld,%llu,%u\n",base,count,static_cast<long long>(ns),
              static_cast<unsigned long long>(work),after->crc32);
#ifdef COUNT_CRC
  // Only new frames and their fixed-size encoding checks may contribute.
  return work>count*2*160 ? 1 : 0;
#endif
}
