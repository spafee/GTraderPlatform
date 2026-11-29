#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <cassert>
#include <filesystem>
#include <string>
#include <unistd.h>

using namespace gtrader::runtime;

int main() {
  char directory[]="/tmp/gtrader-fence-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"authority.log";
  const SimulatedFenceScopeV1 scope{17,23,31};
  SimulatedEpochFenceV1 first(path,scope,SimulatedFenceOpenV1::CreateNew);
  assert(first.healthy());
  const auto a=first.grant(41);
  assert(a && a->term==1 && a->owner_id==41 && a->scope==scope);
  assert(first.submit(*a,7,"fill:19")==SimulatedFenceSubmitV1::Applied);
  assert(first.submit(*a,7,"fill:19")==SimulatedFenceSubmitV1::Replay);
  assert(first.submit(*a,7,"fill:20")==SimulatedFenceSubmitV1::Conflict);
  const auto b=first.grant(43);
  assert(b && b->term==2 && b->owner_id==43);
  assert(first.submit(*a,8,"fill:21")==SimulatedFenceSubmitV1::Fenced);
  assert(first.submit(*b,7,"fill:19")==SimulatedFenceSubmitV1::Replay);
  assert(first.submit(*b,8,"fill:21")==SimulatedFenceSubmitV1::Applied);
  const auto current=first.snapshot();
  assert(current && current->term==2 && current->owner_id==43 &&
         current->effect_count==2);

  SimulatedEpochFenceV1 recovered(path,scope,
                                  SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy());
  const auto after=recovered.snapshot();
  assert(after && after->term==2 && after->owner_id==43 &&
         after->effect_count==2);
  assert(recovered.submit(*a,7,"fill:19")==
         SimulatedFenceSubmitV1::Fenced);
  assert(recovered.submit(*b,8,"fill:21")==
         SimulatedFenceSubmitV1::Replay);
}
