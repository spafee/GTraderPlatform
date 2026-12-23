// Independent process. Use the same monotonic C++ clock as the trade probe.
#include <chrono>
#include <cstdio>
#include <thread>
#include <array>
int main() {
  using namespace std::chrono;
  using Clock=steady_clock;
  std::array<std::pair<long long,long long>,4096> gaps{};
  std::size_t count=0;
  auto previous=Clock::now();
  const auto finish=previous+seconds(12);
  const auto ns=[](auto t){return duration_cast<nanoseconds>(t.time_since_epoch()).count();};
  const auto start=previous;
  while (previous<finish) {
    std::this_thread::sleep_for(microseconds(250));
    const auto now=Clock::now();
    if (now-previous>=milliseconds(1)) {
      if (count==gaps.size()) return 2;
      gaps[count++]={ns(previous),ns(now)};
    }
    previous=now;
  }
  std::printf("range %lld %lld\n",(long long)ns(start),(long long)ns(previous));
  for (std::size_t i=0;i<count;++i)
    std::printf("%lld %lld\n",gaps[i].first,gaps[i].second);
}
