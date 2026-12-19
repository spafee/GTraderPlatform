#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <array>
#include <cassert>
#include <utility>
#include <vector>

#if defined(__APPLE__) && defined(GTRADER_EXPECT_PLUGIN_SHA256)
#include <cstdio>
#include <sys/mman.h>

namespace {
void verify_digest_above_4_gib() {
  constexpr std::size_t backing_size=std::size_t{1}<<24;
  constexpr std::size_t input_size=(std::size_t{1}<<32)+17;
  constexpr auto reservation_size=((input_size+backing_size-1)/backing_size)*backing_size;
  // Alias the same 16 MiB backing file so the test crosses the true length
  // boundary with a tail and without allocating a 4 GiB physical buffer.
  auto* backing=std::tmpfile();
  assert(backing);
  {
    std::vector<std::uint8_t> pattern(backing_size);
    for (std::size_t i=0;i<pattern.size();++i)
      pattern[i]=static_cast<std::uint8_t>(i^(i>>8)^(i>>16));
    assert(std::fwrite(pattern.data(),1,pattern.size(),backing)==pattern.size());
    assert(std::fflush(backing)==0);
  }

  const int descriptor=::fileno(backing);
  assert(descriptor>=0);
  void* reservation=::mmap(nullptr,reservation_size,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0);
  assert(reservation!=MAP_FAILED);
  auto* start=static_cast<std::uint8_t*>(reservation);
  for (std::size_t offset=0;offset<reservation_size;offset+=backing_size) {
    // Every fixed mapping replaces part of the reservation owned by this test.
    auto* address=start+offset;
    const auto mapped=::mmap(address,backing_size,PROT_READ,MAP_SHARED|MAP_FIXED,
                             descriptor,0);
    assert(mapped==address);
  }
  assert(std::fclose(backing)==0);
  // Python hashlib over 256 copies of the fixture followed by its first 17 bytes.
  constexpr std::array<std::uint8_t,32> expected{
      0x10,0xa5,0x97,0x15,0xbd,0x3d,0x18,0xa6,
      0x9c,0x75,0x8a,0x61,0x9b,0x53,0xd7,0xb5,
      0xc7,0x01,0xdd,0x00,0x8f,0x27,0x8f,0xae,
      0x8a,0xc3,0x26,0xc4,0x0c,0x9a,0x4a,0xd6};
  std::array<std::uint8_t,32> digest{};
  const bool hashed=gtrader::runtime::plugin_sha256_bytes_v1({start,input_size},digest);
  assert(::munmap(reservation,reservation_size)==0);
  assert(hashed && digest==expected);
}
} // namespace
#endif

namespace {
void verify_sha256_prefix() {
  using namespace gtrader::runtime;
  constexpr std::array<std::uint8_t,3> abc{'a','b','c'};
  constexpr std::array<std::uint8_t,32> zero{};
  std::array<std::uint8_t,32> digest{};
  Sha256PrefixV1 prefix;
  digest.fill(0xff);
  assert(!prefix.size() && !prefix.snapshot(0,digest) && digest==zero);
#ifdef GTRADER_EXPECT_PLUGIN_SHA256
  assert(prefix.append({}) && prefix.append(std::span(abc).first(1)));
  assert(prefix.size()==1);
  std::array<std::uint8_t,32> expected{};
  assert(plugin_sha256_bytes_v1(std::span(abc).first(1),expected));
  assert(prefix.snapshot(1,digest) && digest==expected);
  assert(!prefix.snapshot(2,digest) && digest==zero);
  assert(prefix.snapshot(1,digest) && digest==expected);
  Sha256PrefixV1 live(std::move(prefix));
  assert(!prefix.size() && !prefix.append(abc) &&
         !prefix.snapshot(1,digest) && digest==zero);
  assert(live.append(std::span(abc).subspan(1)) && live.append({}));
  assert(plugin_sha256_bytes_v1(abc,expected));
  assert(live.snapshot(3,digest) && digest==expected);
  assert(!live.snapshot(1,digest) && digest==zero);
  std::vector<std::uint8_t> frames(4096*404);
  for (std::size_t i=0;i<frames.size();++i)
    frames[i]=static_cast<std::uint8_t>(i^(i>>8)^(i>>16));
  Sha256PrefixV1 segmented;
  for (std::size_t at=0;at<frames.size();at+=404) {
    assert(segmented.append(std::span(frames).subspan(at,404)));
    const auto end=at+404;
    assert(segmented.size()==end);
    if (end<=404*32 || end%(404*512)==0) {
      assert(plugin_sha256_bytes_v1(std::span(frames).first(end),expected));
      assert(segmented.snapshot(end,digest) && digest==expected);
    }
  }
  Sha256PrefixV1 recovered;
  assert(recovered.append(frames));
  assert(recovered.snapshot(frames.size(),digest) && digest==expected);
#else
  assert(!prefix.append({}) && !prefix.append(abc) && prefix.size()==0);
  digest.fill(0xff);
  assert(!prefix.snapshot(abc.size(),digest) && digest==zero);
#endif
}
} // namespace

int main() {
  verify_sha256_prefix();
  using namespace gtrader::runtime;
  std::array<std::uint8_t,32> digest{};
  constexpr std::array<std::uint8_t,32> zero{};
  constexpr std::array<std::uint8_t,3> abc{'a','b','c'};
  const bool available=plugin_sha256_bytes_v1(abc,digest);
#ifdef GTRADER_EXPECT_PLUGIN_SHA256
  constexpr std::array<std::uint8_t,32> expected{
      0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
      0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
      0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
      0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
  assert(available && digest==expected);
#else
  assert(!available && digest==zero);
#endif
  assert(!plugin_sha256_bytes_v1({},digest));
  assert(digest==zero);
#if defined(__APPLE__) && defined(GTRADER_EXPECT_PLUGIN_SHA256)
  verify_digest_above_4_gib();
#endif
}
