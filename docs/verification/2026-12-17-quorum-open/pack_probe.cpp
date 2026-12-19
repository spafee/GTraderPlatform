#include "gro2_packed_history_v1.hpp"
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string_view>
#include <time.h>
#include <vector>

namespace ems = gtrader::ems;
constexpr std::size_t pairs = 41'527;

[[noreturn]] void fail(const char* message) {
  std::cerr << message << '\n';
  std::exit(EXIT_FAILURE);
}

std::int64_t now_ns(clockid_t clock) {
  timespec t{};
  if (::clock_gettime(clock, &t) != 0) fail("clock_gettime failed");
  return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

// Match terminal_frames in the varied-history 300 s, 20 pairs/s fixture.
std::vector<std::uint8_t> history() {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(2 * pairs * ems::Gro2FrameV1{}.size());
  std::uint64_t x = 0x7187fda3a28b3c91ULL;
  for (std::size_t i = 0; i < pairs; ++i) {
    ems::Gro2RecordV1 ready{}, unknown{};
    unknown.kind = ems::Gro2KindV1::Unknown;
    for (std::size_t f = 0; f < 46; ++f) ready.fields[f] = f + 1;
    ready.fields[0] = ready.fields[10] = unknown.fields[0] = 1'000'000 + i;
    ready.fields[11] = 1;
    ready.fields[26] = 0;
    for (auto f : {1, 2, 3, 4, 5, 13, 14, 15, 16, 17, 24, 25}) {
      x ^= x << 13;
      x ^= x >> 7;
      x ^= x << 17;
      ready.fields[f] = x;
    }
    for (const auto& record : {ready, unknown}) {
      const auto frame = ems::encode_gro2(record);
      if (!frame) fail("encode failed");
      bytes.insert(bytes.end(), frame->begin(), frame->end());
    }
  }
  return bytes;
}

int main(int argc, char** argv) {
  unsigned rounds = 1;
  if (argc > 1) {
    const std::string_view arg(argv[1]);
    const auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), rounds);
    if (argc > 3 || ec != std::errc{} || end != arg.data() + arg.size() || !rounds)
      fail("usage: pack_probe [positive-rounds [output]]");
  }
  const auto bytes = history();
  const auto input_crc = gtrader::runtime::journal_crc32_v1(bytes);
  for (unsigned i = 0; i < rounds; ++i) {
    const auto cpu_start = now_ns(CLOCK_PROCESS_CPUTIME_ID);
    const auto wall_start = now_ns(CLOCK_MONOTONIC);
    const auto packed = ems::detail::pack_history_v1(bytes);
    const auto wall_ns = now_ns(CLOCK_MONOTONIC) - wall_start;
    const auto cpu_ns = now_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
    if (!packed) fail("pack failed");
    const auto restored = ems::detail::unpack_history_v1(*packed, bytes.size());
    if (!restored || *restored != bytes) fail("round trip failed");
    if (argc == 3 && i == 0) {
      std::ofstream out(argv[2], std::ios::binary);
      out.write(reinterpret_cast<const char*>(packed->data()), packed->size());
      out.close();
      if (!out) fail("output failed");
    }
    std::cout << "{\"round\":" << i + 1 << ",\"pairs\":" << pairs
              << ",\"logical_bytes\":" << bytes.size() << ",\"packed_bytes\":" << packed->size()
              << ",\"logical_crc32\":" << input_crc
              << ",\"packed_crc32\":" << gtrader::runtime::journal_crc32_v1(*packed)
              << ",\"wall_ns\":" << wall_ns << ",\"cpu_ns\":" << cpu_ns << "}\n";
  }
}
