// Standalone offline probe. Measures publication only, with a stalled reader.
// Build separately so timing instrumentation never enters the runtime library.
#include <gtrader/runtime/owner_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <vector>

int main() {
  using namespace gtrader::runtime;
  using Clock=std::chrono::steady_clock;
  using Payload=std::array<std::uint64_t,8>;
  constexpr std::size_t count=100000;
  OwnerRecorderV1<Payload,Payload> recorder({1,7,1,1},count);
  std::vector<std::int64_t> elapsed(count);
  for (std::uint64_t n=1;n<=count;++n) {
    const EventEnvelopeV1 event{n,1,7,10,n};
    const auto start=Clock::now();
    if (!recorder.record(event,n,n,{n},{n})) return 1;
    elapsed[n-1]=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
  }
  if (!recorder.bind_archive()) return 1;
  for (std::uint64_t n=1;n<=count;++n) {
    const auto row=recorder.take();
    if (!row.value || row.value->ordinal!=n || row.value->event.event_id!=n ||
        row.value->input[0]!=n || row.value->expected[0]!=n) return 1;
  }
  std::sort(elapsed.begin(),elapsed.end());
  std::printf("record_bytes=%zu samples=%zu p50_ns=%lld p99_ns=%lld p999_ns=%lld max_ns=%lld\n",
      sizeof(OwnerRecordV1<Payload,Payload>),count,
      static_cast<long long>(elapsed[49999]),static_cast<long long>(elapsed[98999]),
      static_cast<long long>(elapsed[99899]),static_cast<long long>(elapsed.back()));
}
