#include <gtrader/ems/crossing_hold_handoff_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader::ems;
  std::string pattern="/tmp/gtrader-crossing-handoff-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const auto path=crossing_hold_handoff_path_v1(
      std::filesystem::path(pattern)/"route.gro",70);
  const auto source=std::filesystem::path(pattern)/"source.gtw";
  {
    std::ofstream file(source,std::ios::binary);
    file<<"original-prefix";
  }
  const auto source_cut=CrossingHoldHandoffV1::capture_file_cut(source);
  assert(source_cut &&
         CrossingHoldHandoffV1::verify_file_prefix(source,*source_cut));
  {
    std::ofstream file(source,std::ios::binary|std::ios::app);
    file<<"-later";
  }
  assert(CrossingHoldHandoffV1::verify_file_prefix(source,*source_cut));
  const auto saved_source=std::filesystem::path(pattern)/"saved-source.gtw";
  std::filesystem::rename(source,saved_source);
  std::filesystem::copy_file(saved_source,source);
  assert(!CrossingHoldHandoffV1::verify_file_prefix(source,*source_cut));
  std::filesystem::remove(source);
  std::filesystem::rename(saved_source,source);
  assert(CrossingHoldHandoffV1::verify_file_prefix(source,*source_cut));
  CrossingHoldHandoffPayloadV1 payload{};
  payload.plan_id=70; payload.tenant=1; payload.reservation=6002;
  payload.route_kind=1; payload.risk_token=3103;
  payload.order_id=1001; payload.order_revision=1;
  payload.lots=20; payload.side=1; payload.price_ticks=110;
  payload.venue_session=4001; payload.account=10;
  payload.venue=7; payload.instrument=99;
  payload.external_stream={1,91,7,43};
  payload.route_owner={1,2,3,4,1,6};
  for (std::size_t i=0;i<payload.cuts.size();++i)
    payload.cuts[i]={10+i,20+i,30+i,40+i,50+i};
  const auto witness=CrossingHoldHandoffV1::publish(path,payload);
  assert(witness && CrossingHoldHandoffV1::read(path,*witness)==payload);
  assert(CrossingHoldHandoffV1::publish(path,payload)==witness);
  auto changed=payload; changed.reservation=6003;
  assert(!CrossingHoldHandoffV1::publish(path,changed));
  const auto saved=std::filesystem::path(pattern)/"saved.chh1";
  std::filesystem::rename(path,saved);
  std::filesystem::copy_file(saved,path);
  assert(!CrossingHoldHandoffV1::read(path,*witness));
  std::filesystem::remove(path);
  std::filesystem::rename(saved,path);
  assert(CrossingHoldHandoffV1::read(path,*witness)==payload);
  {
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    assert(file);
    file.seekg(20);
    char value{}; file.get(value);
    assert(file);
    file.seekp(20);
    file.put(static_cast<char>(static_cast<unsigned char>(value)^1U));
    file.flush(); assert(file);
  }
  assert(!CrossingHoldHandoffV1::read(path,*witness));
  return 0;
}
