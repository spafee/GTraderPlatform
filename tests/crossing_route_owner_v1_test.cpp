#include <gtrader/ems/crossing_route_owner_v1.hpp>

#include <cassert>
#include <filesystem>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader::ems;
  const auto path=fs::temp_directory_path()/
      ("gtrader-crossing-owner-"+std::to_string(::getpid())+".cro1");
  fs::remove(path);
  {
    CrossingRouteOwnerV1 owner(path);
    assert(owner.healthy());
    CrossingRouteOwnerV1 second(path,
        CrossingRouteOwnerOpenModeV1::RecoverExisting);
    assert(second.status()==CrossingRouteOwnerStatusV1::WriterBusy);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Chosen);
    const auto witness=owner.capture(1,7001);
    assert(witness && owner.matches(*witness));
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Replay);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro2,9001)==
           CrossingRouteChoiceStatusV1::Conflict);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9002)==
           CrossingRouteChoiceStatusV1::Conflict);
    assert(owner.choose(1,7002,CrossingRouteKindV1::Gro2,9003)==
           CrossingRouteChoiceStatusV1::Chosen);
    assert(!owner.matches(*witness));
    assert(owner.matches_prefix(*witness));
  }
  {
    CrossingRouteOwnerV1 recovered(path,CrossingRouteOwnerOpenModeV1::RecoverExisting);
    assert(recovered.healthy());
    const auto witness=recovered.capture(1,7001);
    assert(witness && recovered.matches(*witness));
    assert(recovered.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Replay);
    const auto saved=path.string()+".saved";
    fs::rename(path,saved);
    fs::copy_file(saved,path);
    assert(!recovered.matches(*witness));
    fs::remove(path);
    fs::rename(saved,path);
    assert(recovered.matches(*witness));
  }
  fs::remove(path);
  const auto failed=path.string()+".failed";
  {
    CrossingRouteOwnerV1 owner(failed,
        CrossingRouteOwnerOpenModeV1::CreateIfMissing,
        [](int) { return -1; });
    assert(owner.healthy());
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro2,9001)==
           CrossingRouteChoiceStatusV1::Unavailable);
    assert(!owner.healthy());
  }
  {
    CrossingRouteOwnerV1 recovered(failed,
        CrossingRouteOwnerOpenModeV1::RecoverExisting);
    assert(recovered.status()==CrossingRouteOwnerStatusV1::Ready);
    assert(recovered.choose(1,7001,CrossingRouteKindV1::Gro1,9002)==
           CrossingRouteChoiceStatusV1::Conflict);
  }
  fs::remove(failed);
  const auto torn=path.string()+".torn";
  {
    CrossingRouteOwnerV1 owner(torn);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Chosen);
  }
  fs::resize_file(torn,fs::file_size(torn)-1);
  {
    CrossingRouteOwnerV1 recovered(torn,
        CrossingRouteOwnerOpenModeV1::RecoverExisting);
    assert(recovered.status()==CrossingRouteOwnerStatusV1::UncertainTail);
    assert(!recovered.capture(1,7001));
  }
  fs::remove(torn);
}
