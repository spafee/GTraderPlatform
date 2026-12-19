#include "../applications/ems/src/gro2_packed_history_v1.hpp"
#include <gtrader/ems/gro2_frame_v1.hpp>

#include <algorithm>
#include <cassert>
#include <limits>

using namespace gtrader::ems;
using detail::extract_verified_history_frame_v1;
using detail::pack_history_v1;
using detail::unpack_history_v1;

namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr auto kFrame=Gro2FrameV1{}.size();

void append(Bytes& out,const Gro2RecordV1& record) {
  const auto frame=encode_gro2(record);
  assert(frame);
  out.insert(out.end(),frame->begin(),frame->end());
}

Gro2RecordV1 ready(std::uint64_t id,std::uint16_t version=1) {
  Gro2RecordV1 record;
  record.version=version;
  const std::size_t fields=version==kGro2CrossingProofVersion ? 22 : 46;
  for (std::size_t i=0;i<fields;++i) record.fields[i]=i+1;
  record.fields[0]=id;
  record.fields[10]=id+42;
  record.fields[11]=1;
  if (version!=1) record.fields[46]=99;
  if (version==kGro2PromotedProofVersion || version==kGro2CommonPluginProofVersion)
    record.fields[47]=81;
  return record;
}

Gro2RecordV1 unknown(const Gro2RecordV1& record) {
  Gro2RecordV1 terminal;
  terminal.kind=Gro2KindV1::Unknown;
  terminal.version=record.version;
  terminal.fields[0]=record.fields[0];
  return terminal;
}

Bytes round_trip(const Bytes& canonical) {
  const auto packed=pack_history_v1(canonical);
  assert(packed);
  const auto restored=unpack_history_v1(*packed,canonical.size());
  assert(restored && *restored==canonical);
  const auto count=canonical.size()/kFrame;
  for (std::size_t i=0;i<count;++i) {
    // Cover every mixed/raw frame and sample both ends of large affine lanes.
    if (count>1024 && i>=2 && i+2<count && i%1024>1) continue;
    const auto frame=extract_verified_history_frame_v1(*packed,canonical.size(),i);
    assert(frame && std::equal(frame->begin(),frame->end(),canonical.data()+i*kFrame));
  }
  assert(!extract_verified_history_frame_v1(*packed,canonical.size(),count));
  assert(!extract_verified_history_frame_v1(*packed,canonical.size(),
                                             std::numeric_limits<std::size_t>::max()));
  return *packed;
}

void wire_image() {
  Bytes input;
  append(input,unknown(ready(0x0102030405060708ULL)));
  Bytes expected{'G','2','Z','1',0,0,0,1,
                 1,0,0,0,0,0,1,0,2,
                 1,1,2,3,4,5,6,7,8};
  expected.insert(expected.end(),47,0);
  assert(round_trip(input)==expected);
}

void malformed_input() {
  Bytes input;
  append(input,ready(7));
  const auto packed=round_trip(input);
  assert(!pack_history_v1({}));
  assert(!pack_history_v1(std::span(input).first(kFrame-1)));
  for (const auto offset:{0U,8U,17U,396U,403U}) {
    input[offset]^=1;
    assert(!pack_history_v1(input));
    input[offset]^=1;
  }
  for (std::size_t n=0;n<packed.size();++n) {
    assert(!unpack_history_v1(std::span(packed).first(n),kFrame));
    assert(!extract_verified_history_frame_v1(std::span(packed).first(n),kFrame,0));
  }
  for (const auto length:{std::size_t{0},kFrame-1,2*kFrame,
                          std::numeric_limits<std::size_t>::max()})
    assert(!unpack_history_v1(packed,length));
  auto bad=packed;
  bad.push_back(0);
  assert(!unpack_history_v1(bad,kFrame));
  for (const auto offset:{0U,7U,8U,9U,16U}) {
    // Magic, count, mode, high bits of version/kind and unknown kind.
    bad=packed;
    bad[offset]^=0xff;
    assert(!unpack_history_v1(bad,kFrame));
    assert(!extract_verified_history_frame_v1(bad,kFrame,0));
  }
  constexpr auto oversized=(32U*1024U*1024U/kFrame+1)*kFrame;
  const Bytes huge(oversized,0);
  assert(!pack_history_v1(huge) && !unpack_history_v1(huge,kFrame) &&
         !unpack_history_v1(packed,oversized));
}

void variable_history() {
  Bytes records;
  std::uint64_t state=47;
  for (std::uint64_t i=1;i<=257;++i) {
    auto record=ready(1000+i,static_cast<std::uint16_t>(1+i%7));
    state=state*6364136223846793005ULL+1;
    record.fields[1]=state|1U;
    record.fields[2]=i*i;
    record.fields[3]=10000-i;
    append(records,record);
    if (i%3!=0) append(records,unknown(record));
  }
  assert(records.size()%(2*kFrame)==kFrame);
  auto packed=round_trip(records);
  packed.pop_back();
  assert(!unpack_history_v1(packed,records.size()));
  assert(!extract_verified_history_frame_v1(packed,records.size(),0));

  // Only the first parity lane's plan ID is nonaffine. Its three raw
  // words are the final 24 bytes. Rewriting the last to 3 creates a
  // noncanonical raw sequence that should have used affine mode.
  Bytes raw;
  for (const auto id:{1,8,2,9,4}) append(raw,unknown(ready(id)));
  auto image=round_trip(raw);
  assert(image.back()==4);
  image.back()=3;
  assert(!unpack_history_v1(image,raw.size()));
}

void bounded_decode() {
  Bytes input;
  for (std::size_t n=1;n<=129;++n) {
    // The very last word forces a raw column in lane zero.
    append(input,unknown(ready(n==129 ? 130 : n)));
    if (n!=63 && n!=64 && n!=65 && n!=128 && n!=129) continue;
    auto encoded=round_trip(input);
    std::size_t consumed{},calls{};
    auto observe=[&](std::size_t offset,std::span<const std::uint8_t> bytes) {
      ++calls;
      assert(offset==consumed && !bytes.empty() && bytes.size()<=64*kFrame &&
             bytes.size()%kFrame==0 && consumed+bytes.size()<=input.size());
      assert(std::equal(bytes.begin(),bytes.end(),input.begin()+offset));
      consumed+=bytes.size();
      return true;
    };
    assert(detail::visit_history_v1(encoded,input.size(),observe));
    assert(consumed==input.size() && calls==(n+63)/64);
    if (n!=129) continue;
    calls=0;
    assert(!detail::visit_history_v1(encoded,input.size(),[&](auto,auto) {
      return ++calls!=2;
    }));
    assert(calls==2);
    // Fully reconstructed frames still cannot establish canonicality
    // until all raw words have been seen.
    assert(encoded.back()==130);
    encoded.back()=129;
    consumed=calls=0;
    assert(!detail::visit_history_v1(encoded,input.size(),observe));
    assert(calls==2 && consumed==128*kFrame);
    assert(!unpack_history_v1(encoded,input.size()));
  }
}

void affine_history() {
  Bytes records;
  records.reserve(65536*kFrame);
  std::size_t small_size{};
  for (std::uint64_t i=0;i<32768;++i) {
    auto record=ready(1+13*i);
    record.fields[1]=100000-2*i;
    record.fields[2]=std::numeric_limits<std::uint64_t>::max()-2+4*i;
    append(records,record);
    append(records,unknown(record));
    if (i==7) small_size=round_trip(records).size();
  }
  const auto packed=round_trip(records);
  assert(packed.size()==small_size && packed.size()<2048);
}
} // namespace

int main() {
  wire_image();
  malformed_input();
  variable_history();
  bounded_decode();
  affine_history();
}
