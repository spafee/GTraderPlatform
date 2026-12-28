#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_resources_v1.hpp>
#include <array>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <future>
#include <string>

namespace {
using namespace gtrader::execution_projection::counter;
using Resources=CounterResourcesV1;
using Path=std::filesystem::path;
namespace rt=gtrader::runtime;
constexpr Resources::Plan plan{3,8192,64,4096,384,{128,16384,64}};
constexpr U room=1ULL<<30;

auto write_file(const Path& name,std::string text) {
  std::ofstream out(name,std::ios::binary|std::ios::trunc);
  out<<text;
  out.close();
  assert(out);
  return rt::verified_file_cut_v1(name).value();
}

void admission(const Path& dir) {
  Resources resources(room,room);
  Resources::Observation observed{};
  assert(!Resources::observe(dir/"absent"));
  assert(!Resources::observe(dir.string()+std::string("\0x",2)));
  const Resources::Limits limits{UINT64_MAX,0};
  assert(!resources.admit(plan,dir/"absent",limits,observed) && !observed.rss_bytes);
  assert(!resources.admit(plan,dir,{1,0},observed));
  assert(observed.rss_bytes>1 && observed.disk_available>0);
  assert(!resources.admit(plan,dir,{UINT64_MAX,UINT64_MAX},observed));
  assert(resources.storage_left()==room && resources.readers().available()==room);
  {
    // The shared reader reservation has not faulted in any physical pages.
    Resources process(2*room,room);
    const auto reader=process.readers().reserve(room);
    auto peer=process;
    assert(reader && !peer.admit(plan,dir,{room,0},observed));
    const auto bytes=Resources(room,room).admit(plan).memory_bytes;
    assert(bytes && !peer.admit(plan,dir,{room+bytes,0},observed));
    assert(peer.readers().available()==room && peer.storage_left()==room);
  }
  {
    auto held=resources.admit(plan,dir,limits,observed);
    assert(held && observed.disk_available>=held.disk_bytes);
    assert(resources.storage_left()==room-held.disk_bytes);
    assert(resources.readers().available()==room-held.memory_bytes);
    rt::HotPathIoScopeV1 hot;
    assert(!Resources::observe(dir));
    assert(!resources.admit(plan,dir,limits,observed));
    assert(!observed.rss_bytes && !observed.disk_available && !resources.admit(plan));
  }
  assert(resources.storage_left()==room && resources.readers().available()==room);
}

void transfer(const Path& dir) {
  const auto original=dir/"native",alias=dir/"link",moved=dir/"moved";
  const auto file=write_file(original,"immutable archive");
  const auto sizing=Resources(room,room).admit(plan);
  const auto bytes=sizing.disk_bytes;
  Resources pool(sizing.memory_bytes,bytes),other(room,room);
  auto copy=pool;
  auto lease=pool.admit(plan);
  auto second=lease;
  assert(lease && !copy.storage_left());
  assert(!other.retain(lease,original,file));
  assert(!copy.retain(original,file));
  const auto large=dir/"too-large";
  const auto oversized=write_file(large,std::string(bytes,'x'));
  assert(!copy.retain(second,large,oversized));
  auto wrong=file;
  ++wrong.crc32;
  assert(!copy.retain(second,original,wrong));
  wrong=file;
  --wrong.length;
  assert(!copy.retain(second,original,wrong));
  {
    rt::HotPathIoScopeV1 hot;
    assert(!pool.retain(lease,original,file) && !pool.retain(original,file));
  }
  const auto receipt=copy.retain(second,original,file);
  assert(receipt && !other.release(receipt));
  const auto different=dir/"different";
  auto more=write_file(different,"another file");
  assert(!pool.retain(lease,different,more));
  lease={};
  assert(!pool.storage_left());
  second={};
  assert(copy.storage_left()==bytes-file.file_size && !pool.admit(plan));
  assert(pool.readers().available()==sizing.memory_bytes);
  assert(!copy.release(receipt));
  std::filesystem::create_hard_link(original,alias);
  assert(!pool.retain(alias,file));
  std::filesystem::rename(original,moved);
  write_file(original,"replacement");
  assert(!pool.release(receipt) && !pool.retain(original,file));
  std::filesystem::remove(moved);
  assert(!copy.release(receipt));
  std::filesystem::remove(alias);
  {
    rt::HotPathIoScopeV1 hot;
    assert(!pool.release(receipt));
  }
  assert(copy.release(receipt));
  assert(!receipt && !pool.release(receipt) && pool.storage_left()==bytes);
  assert(pool.admit(plan));
  assert(std::filesystem::exists(original));
}

void inventory(const Path& dir) {
  const auto path=dir/"prior";
  const auto file=write_file(path,"retained");
  Resources pool(room,file.file_size);
  assert(!Resources(room,file.file_size-1).retain(path,file));
  std::filesystem::create_symlink(path,dir/"symlink");
  assert(!pool.retain(dir/"symlink",file));
  assert(!pool.retain(path.string()+std::string("\0extra",6),file));
  if (::geteuid()!=0) {
    assert(::chmod(path.c_str(),0)==0);
    assert(!pool.retain(path,file));
    assert(::chmod(path.c_str(),0600)==0);
  }
  // A shared registry admits one inventory entry even across controllers.
  std::array<std::future<Resources::Custody>,4> jobs;
  for (auto& job:jobs) job=std::async(std::launch::async,[=]{return pool.retain(path,file);});
  Resources::Custody owner;
  for (auto& job:jobs) if (auto result=job.get()) {
    assert(!owner);
    owner=result;
  }
  assert(owner && !pool.storage_left());
  std::filesystem::remove(path);
  assert(!pool.retain(path,file) && !Resources(room,room).retain(path,file));
  auto other=std::async(std::launch::async,[=]{return pool.release(owner);});
  const bool released=pool.release(owner);
  assert(released!=other.get());
  assert(pool.storage_left()==file.file_size);
  const auto after=write_file(path,"retained");
  assert(pool.retain(path,after)); // dropping the receipt cannot free capacity
  assert(!pool.release(owner) && !pool.storage_left());
}
}

int main() {
  char tmp[]="/tmp/gtrader-counter-budget-XXXXXX";
  assert(::mkdtemp(tmp));
  const Path root(tmp);
  admission(root);
  transfer(root);
  inventory(root);
  std::filesystem::remove_all(root);
}
