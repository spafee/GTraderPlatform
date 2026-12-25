#include <gtrader/legacy_archive/gro2_frame_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>

using namespace gtrader::ems;

namespace {
std::uint32_t stored_checksum(const Gro2FrameV1& frame) {
  std::uint32_t value{};
  for (const auto byte:std::span(frame).subspan<396,4>()) value=(value<<8U)|byte;
  return value;
}

// The storage adapters rely on a successful decode having just one wire
// representation. Check that property against the old round-trip test even
// for edits carrying a fresh CRC. Changing a legal field may remain valid.
void check_canonical(const Gro2FrameV1& frame) {
  const auto source=decode_gro2(frame);
  assert(source && valid_gro2_record_v1(*source));
  for (std::size_t i=0;i<source->fields.size();++i) {
    for (auto value:std::array<std::uint64_t,3>{0,1,UINT64_MAX}) {
      auto edited=*source;
      edited.fields[i]=value;
      assert(valid_gro2_record_v1(edited)==encode_gro2(edited).has_value());
    }
  }
  const auto accepted=[](const Gro2FrameV1& bytes) {
    const auto decoded=decode_gro2(bytes);
    if (!decoded) return false;
    assert(encode_gro2(*decoded)==bytes);
    return true;
  };
  assert(accepted(frame));
  for (std::size_t i=0;i<frame.size();++i) {
    assert(!decode_gro2(std::span(frame).first(i)));
    for (unsigned bit=0;bit<8;++bit) {
      auto changed=frame;
      changed[i]^=static_cast<std::uint8_t>(1U<<bit);
      assert(!accepted(changed));
      if (i>=396) continue;
      const auto crc=gtrader::runtime::journal_crc32_v1(std::span(changed).first<396>());
      for (std::size_t j=0;j<4;++j)
        changed[396+j]=static_cast<std::uint8_t>(crc>>(24-8*j));
      const bool valid=accepted(changed);
      if (i<8 || (i>=10 && i<12) || (frame[11]==2 && i>=20)) assert(!valid);
    }
  }
  std::array<std::uint8_t,Gro2FrameV1{}.size()+1> extended{};
  std::copy(frame.begin(),frame.end(),extended.begin());
  assert(!decode_gro2(extended));
}
}

int main() {
  Gro2RecordV1 ready;
  ready.kind=Gro2KindV1::Ready;
  for (std::size_t i=0;i<46;++i) ready.fields[i]=i+1;
  ready.fields[11]=1; // canonical Buy side
  const auto encoded=encode_gro2(ready);
  assert(encoded && encoded->size()==404);
  const auto decoded=decode_gro2(*encoded);
  assert(decoded && decoded->kind==Gro2KindV1::Ready &&
         decoded->fields==ready.fields);
  assert((*encoded)[8]==0 && (*encoded)[9]==1);
  auto bound=ready;
  bound.version=2;
  bound.fields[46]=31;
  const auto bound_frame=encode_gro2(bound);
  assert(bound_frame && (*bound_frame)[8]==0 && (*bound_frame)[9]==2);
  const auto bound_recovered=decode_gro2(*bound_frame);
  assert(bound_recovered && bound_recovered->version==2 &&
         bound_recovered->fields==bound.fields);
  bound.fields[46]=0;
  assert(!encode_gro2(bound));
  bound.fields[46]=31;
  bound.fields[47]=1;
  assert(!encode_gro2(bound));
  bound.fields[47]=0;
  bound.version=3;
  const auto causal_frame=encode_gro2(bound);
  assert(causal_frame && (*causal_frame)[8]==0 && (*causal_frame)[9]==3);
  const auto causal_recovered=decode_gro2(*causal_frame);
  assert(causal_recovered && causal_recovered->version==3 &&
         causal_recovered->fields==bound.fields);
  bound.fields[46]=0;
  assert(!encode_gro2(bound));
  bound.fields[46]=31;
  bound.version=kGro2LiveProofVersion;
  const auto live_frame=encode_gro2(bound);
  assert(live_frame && (*live_frame)[8]==0 && (*live_frame)[9]==4);
  const auto live_recovered=decode_gro2(*live_frame);
  assert(live_recovered && live_recovered->version==kGro2LiveProofVersion &&
         live_recovered->fields==bound.fields);
  const auto index=bound.fields[26];
  bound.fields[26]=0;
  assert(!encode_gro2(bound));
  bound.fields[26]=index;
  bound.version=kGro2PromotedProofVersion;
  assert(!encode_gro2(bound));
  bound.fields[47]=0x9876;
  const auto promoted_frame=encode_gro2(bound);
  assert(promoted_frame && (*promoted_frame)[8]==0 &&
      (*promoted_frame)[9]==5);
  const auto promoted_recovered=decode_gro2(*promoted_frame);
  assert(promoted_recovered &&
      promoted_recovered->version==kGro2PromotedProofVersion &&
      promoted_recovered->fields==bound.fields);
  bound.fields[26]=0;
  assert(!encode_gro2(bound));
  bound.fields[26]=index;
  bound.version=kGro2CommonPluginProofVersion;
  const auto common_frame=encode_gro2(bound);
  assert(common_frame && (*common_frame)[8]==0 && (*common_frame)[9]==6);
  const auto common_recovered=decode_gro2(*common_frame);
  assert(common_recovered &&
         common_recovered->version==kGro2CommonPluginProofVersion &&
         common_recovered->fields==bound.fields);
  bound.fields[47]=0;
  assert(!encode_gro2(bound));
  bound.fields[47]=0x9876;
  bound.version=7;
  assert(!encode_gro2(bound));
  Gro2RecordV1 crossing;
  crossing.version=kGro2CrossingProofVersion;
  crossing.kind=Gro2KindV1::Ready;
  for (std::size_t i=0;i<=21;++i) crossing.fields[i]=i+1;
  crossing.fields[11]=1;
  crossing.fields[17]=0;
  crossing.fields[46]=4001;
  const auto crossing_frame=encode_gro2(crossing);
  assert(crossing_frame);
  const auto recovered_crossing=decode_gro2(*crossing_frame);
  assert(recovered_crossing &&
         recovered_crossing->version==kGro2CrossingProofVersion &&
         recovered_crossing->fields==crossing.fields);
  // Wire values computed independently using reflected IEEE CRC-32.
  const std::array ready_frames{*encoded,*bound_frame,*causal_frame,*live_frame,
      *promoted_frame,*common_frame,*crossing_frame};
  constexpr std::array ready_checksums{0xa501bb4aU,0xfb51e9f6U,0x5699a13dU,0xa10257ceU,
      0x0c34cb1eU,0x211d1402U,0x57b0c4d9U};
  for (std::size_t i=0;i<ready_frames.size();++i) {
    assert(stored_checksum(ready_frames[i])==ready_checksums[i]);
    check_canonical(ready_frames[i]);
  }
  crossing.fields[22]=1;
  assert(!encode_gro2(crossing));
  crossing.fields[22]=0;
  crossing.fields[13]=0;
  assert(!encode_gro2(crossing));
  crossing.fields[13]=14;
  crossing.fields[46]=0;
  assert(!encode_gro2(crossing));
  crossing.fields[46]=4001;
  assert(encode_gro2(crossing));
  bound.version=kGro2LiveProofVersion;
  assert(!encode_gro2(bound));
  bound.fields[47]=0;
  auto corrupt=*encoded;
  corrupt[80]^=1;
  assert(!decode_gro2(corrupt));
  corrupt=*encoded;
  corrupt[403]^=1;
  assert(!decode_gro2(corrupt));
  corrupt=*encoded;
  corrupt[8]=0;
  corrupt[9]=2;
  assert(!decode_gro2(corrupt));
  assert(!decode_gro2(std::span(encoded->data(),encoded->size()-1)));
  ready.fields[46]=1;
  assert(!encode_gro2(ready));
  ready.fields[46]=0;
  ready.fields[11]=3;
  assert(!encode_gro2(ready));
  ready.fields[11]=1;
  ready.fields[26]=0; // the first GQD1 record has index zero
  assert(encode_gro2(ready));

  Gro2RecordV1 unknown;
  unknown.kind=Gro2KindV1::Unknown;
  unknown.fields[0]=42;
  constexpr std::array unknown_checksums{0xffbb51d2U,0xd2928eceU,0x7f5ac605U,0x88c130f6U,
      0x2509783dU,0x0820a721U,0xa5e8efeaU};
  for (std::size_t i=0;i<unknown_checksums.size();++i) {
    unknown.version=static_cast<std::uint16_t>(i+1);
    const auto frame=encode_gro2(unknown);
    assert(frame && stored_checksum(*frame)==unknown_checksums[i]);
    check_canonical(*frame);
    const auto recovered=decode_gro2(*frame);
    assert(recovered && recovered->kind==unknown.kind &&
           recovered->version==unknown.version && recovered->fields==unknown.fields);
  }
  unknown.fields[1]=1;
  assert(!encode_gro2(unknown));
  unknown.fields[1]=0;
  unknown.fields[0]=0;
  assert(!encode_gro2(unknown));
}
