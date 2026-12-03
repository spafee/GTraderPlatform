#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cassert>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace gtrader::oms;
namespace fs=std::filesystem;

namespace {
void internal_pair(DurableReservationLedger& oms) {
  assert(oms.add({1,101,1,10,7,99,10,Side::Buy})==Status::Ok);
  assert(oms.add({1,102,1,20,7,99,10,Side::Sell})==Status::Ok);
  assert(oms.reserve_pair(1,1,101,1,102,1,501,502,4)==Status::Ok);
}

void external_hold(DurableReservationLedger& oms) {
  assert(oms.add({1,103,1,30,7,99,10,Side::Buy})==Status::Ok);
  assert(oms.reserve_external(3,1,103,1,503,4)==Status::Ok);
}
}

int main() {
  // The process-local API follows the same V2 scope as the durable wrapper.
  {
    ReservationLedger direct;
    assert(direct.add({1,101,1,10,7,99,10,Side::Buy})==Status::Ok);
    assert(direct.add({1,102,1,20,7,99,10,Side::Sell})==Status::Ok);
    assert(direct.reserve_pair(1,1,101,1,102,1,501,502,4)==Status::Ok);
    assert(direct.apply_pair_fill(2,1,501,502,700,701,4)==Status::Ok);
    assert(direct.add({1,103,1,30,7,99,10,Side::Buy})==Status::Ok);
    assert(direct.reserve_external(3,1,103,1,503,4)==Status::Ok);
    assert(direct.apply_external_fill(4,1,503,700,4,7,4001)==Status::Ok);
  }
  char pattern[]="/tmp/gtrader-oms-scoped-identity-XXXXXX";
  assert(::mkdtemp(pattern));
  const fs::path dir(pattern);

  // Pinned OMJ1 V5 type-14 first rejection from the old 72bd733 writer.
  const auto old_path=dir/"old.omj";
  assert(fs::copy_file(GTRADER_OMJ_OLD_CONFLICT_FIXTURE,old_path));
  {
    DurableReservationLedger recovered(old_path);
    assert(recovered.healthy());
    assert(recovered.apply_external_fill_v2(4,1,7,4001,503,700,4)==
           Status::IdempotencyConflict);
    assert(recovered.snapshot(1,103)->external==4);
    // A new command ID may use the properly scoped identity.
    assert(recovered.apply_external_fill_v2(5,1,7,4001,503,700,4)==Status::Ok);
    assert(recovered.snapshot(1,103)->executed==4);
  }
  {
    DurableReservationLedger recovered(old_path);
    assert(recovered.healthy());
    assert(recovered.apply_external_fill_v2(4,1,7,4001,503,700,4)==
           Status::IdempotencyConflict);
    assert(recovered.apply_external_fill_v2(5,1,7,4001,503,700,4)==Status::Replay);
  }

  // Internal first, then a scoped external fill reusing the numeric execution ID.
  const auto internal_first=dir/"internal-first.omj";
  {
    DurableReservationLedger oms(internal_first);
    internal_pair(oms);
    assert(oms.apply_pair_fill(2,1,501,502,700,701,4)==Status::Ok);
    external_hold(oms);
    assert(oms.apply_external_fill_v2(4,1,7,4001,503,700,4)==Status::Ok);
    assert(oms.snapshot(1,101)->executed==4);
    assert(oms.snapshot(1,103)->executed==4);
  }
  {
    std::ifstream input(internal_first,std::ios::binary|std::ios::ate);
    assert(input && input.tellg()>=std::streamoff{100});
    input.seekg(-100,std::ios::end);
    std::array<unsigned char,12> header{};
    input.read(reinterpret_cast<char*>(header.data()),header.size());
    assert(input && header[0]=='O' && header[1]=='M' && header[2]=='J' &&
           header[3]=='1' && header[8]==0 && header[9]==8 &&
           header[10]==18 && header[11]==static_cast<unsigned char>(Status::Ok));
  }
  {
    DurableReservationLedger recovered(internal_first);
    assert(recovered.healthy());
    assert(recovered.apply_external_fill_v2(4,1,7,4001,503,700,4)==Status::Replay);
  }

  // Scoped external first, then an internal pair reusing the numeric ID.
  const auto external_first=dir/"external-first.omj";
  {
    DurableReservationLedger oms(external_first);
    internal_pair(oms);
    external_hold(oms);
    assert(oms.apply_external_fill_v2(4,1,7,4001,503,700,4)==Status::Ok);
    assert(oms.apply_pair_fill(2,1,501,502,700,701,4)==Status::Ok);
  }
  {
    DurableReservationLedger recovered(external_first);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,101)->executed==4);
    assert(recovered.snapshot(1,103)->executed==4);
  }

  // The unscoped V1 key remains shared with internal IDs in both orders.
  const auto legacy_after=dir/"legacy-after.omj";
  {
    DurableReservationLedger oms(legacy_after);
    internal_pair(oms);
    assert(oms.apply_pair_fill(2,1,501,502,700,701,4)==Status::Ok);
    external_hold(oms);
    assert(oms.apply_external_fill(4,1,503,700,4)==Status::IdempotencyConflict);
  }
  const auto legacy_before=dir/"legacy-before.omj";
  {
    DurableReservationLedger oms(legacy_before);
    internal_pair(oms);
    external_hold(oms);
    assert(oms.apply_external_fill(4,1,503,700,4)==Status::Ok);
    assert(oms.apply_pair_fill(2,1,501,502,700,701,4)==Status::IdempotencyConflict);
  }
  fs::remove_all(dir);
}
