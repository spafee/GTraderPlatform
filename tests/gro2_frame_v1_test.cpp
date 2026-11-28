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
  unknown.fields[1]=1;
  assert(!encode_gro2(unknown));
  unknown.fields[1]=0;
  unknown.fields[0]=0;
  assert(!encode_gro2(unknown));
}
