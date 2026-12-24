#include <gtrader/ems/crossing_route_owner_v1.hpp>

#include <cassert>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader::ems;
  const auto path=fs::temp_directory_path()/
      ("gtrader-crossing-owner-"+std::to_string(::getpid())+".cro1");
  fs::remove(path);
  {
    // Written by 2429cd91 for tenant 1, reservation 6002, route 2, plan 9001.
    constexpr unsigned char legacy[]={
      0x43,0x52,0x4f,0x31,0x00,0x01,0x00,0x02,0x00,0x00,0x00,0x00,
      0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x72,
      0x00,0x00,0x00,0x00,0x00,0x00,0x23,0x29,0x61,0x13,0xe3,0x4c,
      0x43,0x4d,0x49,0x54,
    };
    std::ofstream out(path,std::ios::binary);
    out.write(reinterpret_cast<const char*>(legacy),sizeof legacy);
    out.close();
    assert(out);
  }
  {
    CrossingRouteOwnerV1 recovered(path,CrossingRouteOwnerOpenModeV1::RecoverExisting);
    assert(recovered.healthy());
    const auto witness=recovered.capture(1,6002);
    assert(witness && witness->kind==CrossingRouteKindV1::Gro2 && witness->plan_id==9001);
    assert(recovered.choose(1,6002,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Conflict);
    assert(recovered.matches(*witness));
  }
  fs::remove(path);
  std::optional<CrossingRouteWitnessV1> original_witness;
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
    original_witness=witness;
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
           CrossingRouteChoiceStatusV1::Replay);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro2,9001)==
           CrossingRouteChoiceStatusV1::Unavailable);
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9002)==
           CrossingRouteChoiceStatusV1::Conflict);
    assert(owner.choose(1,7002,CrossingRouteKindV1::Gro1,9003)==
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
  {
    const auto saved=path.string()+".anchor";
    fs::rename(path,saved);
    CrossingRouteOwnerV1 replacement(path);
    assert(replacement.healthy());
    CrossingRouteOwnerV1 anchored(path,
        CrossingRouteOwnerOpenModeV1::RecoverExisting,{},
        CrossingRouteRegistryIdentityV1{
            original_witness->device,original_witness->inode});
    assert(!anchored.healthy());
    fs::remove(path);
    fs::rename(saved,path);
  }
  fs::remove(path);
  const auto concurrent=path.string()+".concurrent";
  {
    CrossingRouteOwnerV1 owner(concurrent);
    std::atomic<bool> go{false};
    CrossingRouteChoiceStatusV1 a{},b{};
    std::thread first([&] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      a=owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001);
    });
    std::thread second([&] {
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      b=owner.choose(1,7001,CrossingRouteKindV1::Gro1,9002);
    });
    go.store(true,std::memory_order_release);
    first.join();
    second.join();
    assert((a==CrossingRouteChoiceStatusV1::Chosen &&
            b==CrossingRouteChoiceStatusV1::Conflict) ||
           (b==CrossingRouteChoiceStatusV1::Chosen &&
            a==CrossingRouteChoiceStatusV1::Conflict));
  }
  fs::remove(concurrent);
  const auto absent=path.string()+".absent";
  fs::remove(absent);
  {
    CrossingRouteOwnerV1 anchored(absent,
        CrossingRouteOwnerOpenModeV1::CreateIfMissing,{},
        CrossingRouteRegistryIdentityV1{
            original_witness->device,original_witness->inode});
    assert(anchored.status()==CrossingRouteOwnerStatusV1::Missing);
    assert(!fs::exists(absent));
  }
  const auto failed=path.string()+".failed";
  {
    CrossingRouteOwnerV1 owner(failed,
        CrossingRouteOwnerOpenModeV1::CreateIfMissing,
        [](int) { return -1; });
    assert(owner.healthy());
    assert(owner.choose(1,7001,CrossingRouteKindV1::Gro1,9001)==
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
