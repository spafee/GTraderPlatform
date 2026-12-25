#include <gtrader/legacy_archive/crossing_route_owner_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader::ems;
  const auto path=fs::temp_directory_path()/
      ("gtrader-crossing-owner-"+std::to_string(::getpid())+".cro1");
  fs::remove(path);
  // 9eca44f4, tenant 1, reservation 6002, route 1, plan 9001.
  constexpr unsigned char route1[]={
    0x43,0x52,0x4f,0x31,0x00,0x01,0x00,0x01,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x72,
    0x00,0x00,0x00,0x00,0x00,0x00,0x23,0x29,0x54,0xfe,0x55,0x1f,
    0x43,0x4d,0x49,0x54,
  };
  // 2429cd91, tenant 1, reservation 6002, route 2, plan 9001.
  constexpr unsigned char route2[]={
    0x43,0x52,0x4f,0x31,0x00,0x01,0x00,0x02,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x72,
    0x00,0x00,0x00,0x00,0x00,0x00,0x23,0x29,0x61,0x13,0xe3,0x4c,
    0x43,0x4d,0x49,0x54,
  };
  static_assert(sizeof route1==sizeof route2);
  {
    CrossingRouteOwnerV1 missing(path);
    assert(missing.status()==CrossingRouteOwnerStatusV1::Missing && !fs::exists(path));
  }
  for (auto kind:{CrossingRouteKindV1::Gro1,CrossingRouteKindV1::Gro2}) {
    const auto bytes=kind==CrossingRouteKindV1::Gro1 ? route1 : route2;
    const auto write=[&](std::size_t size,bool duplicate=false) {
      std::ofstream out(path,std::ios::binary);
      out.write(reinterpret_cast<const char*>(bytes),size);
      if (duplicate) out.write(reinterpret_cast<const char*>(bytes),size);
      out.close();
      assert(out);
    };
    write(sizeof route1);
    fs::permissions(path,fs::perms::owner_read);
    {
      CrossingRouteOwnerV1 archive(path);
      const auto witness=archive.capture(1,6002);
      assert(witness && witness->kind==kind && witness->plan_id==9001);
      assert(archive.matches(*witness) && archive.matches_prefix(*witness));
      assert(!archive.capture(1,6003));
      const auto saved=path.string()+".saved";
      fs::rename(path,saved);
      fs::copy_file(saved,path);
      assert(!archive.matches(*witness));
      CrossingRouteOwnerV1 replacement(path,
          CrossingRouteRegistryIdentityV1{witness->device,witness->inode});
      assert(!replacement.healthy());
      fs::remove(path);
      fs::rename(saved,path);
      assert(archive.matches(*witness));
    }
    fs::remove(path);
    write(sizeof route1-1);
    assert(CrossingRouteOwnerV1(path).status()==CrossingRouteOwnerStatusV1::UncertainTail);
    assert(fs::file_size(path)==sizeof route1-1);
    write(sizeof route1,true);
    assert(CrossingRouteOwnerV1(path).status()==CrossingRouteOwnerStatusV1::Corrupt);
    fs::remove(path);
  }
}
