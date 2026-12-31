#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <cassert>
#include <cstdlib>
#include <unistd.h>

using namespace gtrader::runtime;

namespace {
// Independent, bit-at-a-time reference for the stored IEEE checksum.
std::uint32_t reference_crc32(std::span<const std::uint8_t> bytes) {
  std::uint32_t crc=0xffffffffU;
  for (const auto byte:bytes) {
    crc^=byte;
    for (int bit=0;bit<8;++bit)
      crc=(crc>>1U)^((crc&1U) ? 0xedb88320U : 0U);
  }
  return ~crc;
}

void verify_crc32_updates() {
  assert(journal_crc32_v1({})==0);
  std::array<std::uint8_t,8200> data{};
  for (std::size_t i=0;i<data.size();++i)
    data[i]=static_cast<std::uint8_t>((i*137U)^(i>>3U));
  for (std::size_t offset=0;offset<8;++offset) {
    const auto input=std::span(data).subspan(offset);
    for (std::size_t length=0;length<=31;++length) {
      const auto bytes=input.first(length);
      const auto expected=reference_crc32(bytes);
      assert(journal_crc32_v1(bytes)==expected);
      for (std::size_t split=0;split<=length;++split) {
        JournalCrc32V1 crc;
        crc.update(bytes.first(split));
        crc.update({});
        crc.update(bytes.subspan(split));
        assert(crc.value()==expected);
      }
    }
    // Every possible byte in every slice, with a non-empty partial update.
    std::array<std::uint8_t,8*256+7> stripes{};
    for (std::size_t i=0;i<256;++i) stripes[i*8+offset]=static_cast<std::uint8_t>(i);
    JournalCrc32V1 striped;
    striped.update(input.first(5));
    striped.update(stripes);
    std::array<std::uint8_t,5+stripes.size()> joined{};
    for (std::size_t i=0;i<5;++i) joined[i]=input[i];
    for (std::size_t i=0;i<stripes.size();++i) joined[i+5]=stripes[i];
    assert(striped.value()==reference_crc32(joined));
    JournalCrc32V1 stream;
    std::size_t previous{};
    for (const std::size_t end:{396U,404U,962U,970U,4095U,4096U,8193U}) {
      stream.update(input.subspan(previous,end-previous));
      previous=end;
      const auto expected=reference_crc32(input.first(end));
      assert(stream.value()==expected && journal_crc32_v1(input.first(end))==expected);
    }
  }
}

// A daily archive has 6007 rows of 970 bytes. Exercise unaligned
// payload, frame, file-reader and single-update sizes with the same bytes.
// Timing is diagnostic only. Always check against the independent oracle.
void archive_crc() {
  using Clock=std::chrono::steady_clock;
  constexpr std::size_t length=6007*970;
  std::vector<std::uint8_t> storage(length+3);
  for (std::size_t i=0;i<storage.size();++i)
    storage[i]=static_cast<std::uint8_t>((i*137U)^(i>>3U));
  const auto bytes=std::span<const std::uint8_t>(storage).subspan(3);
  const auto expected=reference_crc32(bytes);
  assert(expected==0x927fbe17U);
  for (std::size_t chunk:std::array<std::size_t,4>{962,970,65536,length}) {
    std::array<long long,7> elapsed{};
    for (auto& ns:elapsed) {
      JournalCrc32V1 crc;
      const auto start=Clock::now();
      for (std::size_t at=0;at<length;at+=chunk)
        crc.update(bytes.subspan(at,std::min(chunk,length-at)));
      ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
      crc.update({});
      assert(crc.value()==expected);
    }
    std::sort(elapsed.begin(),elapsed.end());
    std::printf("archive_crc32 bytes=%zu chunk=%zu crc=%08x median_ns=%lld\n",
                length,chunk,static_cast<unsigned>(expected),elapsed[elapsed.size()/2]);
  }
}

JournalFrameStatusV1 dialect(std::uint16_t version,std::uint32_t size) noexcept {
  if (version!=1) return JournalFrameStatusV1::UnsupportedVersion;
  return size==20 ? JournalFrameStatusV1::Frame : JournalFrameStatusV1::Corrupt;
}
}

int main(int argc,char** argv) {
  verify_crc32_updates();
  if (argc==2 && std::string_view(argv[1])=="--archive-crc") archive_crc();
  else assert(argc==1);
  constexpr JournalReplayLayoutV1 ingress_like{{'T','E','S','T'},8,12,20,dialect};
  constexpr JournalReplayLayoutV1 oms_like{{'T','E','S','T'},12,12,20,dialect};
  std::array<std::uint8_t,20> record{
      'T','E','S','T',0,0,0,20,0,1,9,7,0x45,0x2e,0x4a,0x1f,'C','O','M','T'};
  const std::array<std::uint8_t,9> known{'1','2','3','4','5','6','7','8','9'};
  assert(journal_crc32_v1(known)==0xcbf43926U);
  JournalCrc32V1 incremental;
  incremental.update(std::span{known}.first(4));
  incremental.update(std::span{known}.subspan(4));
  assert(incremental.value()==0xcbf43926U);

  char name[]="/tmp/gtrader-runtime-journal-replay-XXXXXX";
  const int fd=::mkstemp(name);
  assert(fd>=0 && ::unlink(name)==0);
  assert(journal_write_exact_v1(fd,record.data(),record.size()));
  record[0]='?';
  assert(journal_write_exact_v1(fd,record.data(),8));
  const auto frame=read_journal_frame_v1(fd,0,28,ingress_like);
  assert(frame.status==JournalFrameStatusV1::Frame &&
         frame.version==1 && frame.bytes.size()==20 && frame.bytes[10]==9);
  assert(read_journal_frame_v1(fd,20,28,ingress_like).status==
         JournalFrameStatusV1::Corrupt);
  assert(read_journal_frame_v1(fd,20,28,oms_like).status==
         JournalFrameStatusV1::TornTail);
  assert(read_journal_frame_v1(fd,20,20,oms_like).status==
         JournalFrameStatusV1::End);
  assert(read_journal_frame_v1(fd,0,19,oms_like).status==
         JournalFrameStatusV1::TornTail);
  assert(read_journal_frame_v1(-1,0,20,oms_like).status==
         JournalFrameStatusV1::IoError);
  const std::uint8_t unknown=2;
  assert(::pwrite(fd,&unknown,1,9)==1);
  assert(read_journal_frame_v1(fd,0,19,oms_like).status==
         JournalFrameStatusV1::UnsupportedVersion);
  const std::uint8_t supported=1;
  assert(::pwrite(fd,&supported,1,9)==1);
  const std::uint8_t wrong_size=21;
  assert(::pwrite(fd,&wrong_size,1,7)==1);
  assert(read_journal_frame_v1(fd,0,19,oms_like).status==
         JournalFrameStatusV1::Corrupt);
  const std::uint8_t size=20;
  assert(::pwrite(fd,&size,1,7)==1);
  const std::uint8_t corrupt_payload=8;
  assert(::pwrite(fd,&corrupt_payload,1,11)==1);
  assert(read_journal_frame_v1(fd,0,20,oms_like).status==
         JournalFrameStatusV1::Corrupt);
  const std::uint8_t payload=7;
  assert(::pwrite(fd,&payload,1,11)==1);
  const std::uint8_t bad_marker='?';
  assert(::pwrite(fd,&bad_marker,1,19)==1);
  assert(read_journal_frame_v1(fd,0,20,oms_like).status==
         JournalFrameStatusV1::Corrupt);
  assert(::close(fd)==0);
}
