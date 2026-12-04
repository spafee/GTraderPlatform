#include <gtrader/ems/gro2_frame_v1.hpp>

#include <cassert>

using namespace gtrader::ems;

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
  const auto unknown_frame=encode_gro2(unknown);
  assert(unknown_frame);
  const auto recovered_unknown=decode_gro2(*unknown_frame);
  assert(recovered_unknown &&
         recovered_unknown->kind==Gro2KindV1::Unknown &&
         recovered_unknown->fields==unknown.fields);
  unknown.version=2;
  const auto bound_unknown=encode_gro2(unknown);
  assert(bound_unknown && decode_gro2(*bound_unknown)->version==2);
  unknown.version=3;
  const auto causal_unknown=encode_gro2(unknown);
  assert(causal_unknown && decode_gro2(*causal_unknown)->version==3);
  unknown.version=kGro2LiveProofVersion;
  const auto live_unknown=encode_gro2(unknown);
  assert(live_unknown &&
         decode_gro2(*live_unknown)->version==kGro2LiveProofVersion);
  unknown.version=kGro2PromotedProofVersion;
  const auto promoted_unknown=encode_gro2(unknown);
  assert(promoted_unknown &&
         decode_gro2(*promoted_unknown)->version==kGro2PromotedProofVersion);
  unknown.version=kGro2CrossingProofVersion;
  assert(encode_gro2(unknown));
  unknown.fields[1]=1;
  assert(!encode_gro2(unknown));
  unknown.fields[1]=0;
  unknown.fields[0]=0;
  assert(!encode_gro2(unknown));
}
