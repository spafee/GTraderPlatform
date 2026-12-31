#include "../applications/continuous_sim/storage_v1.hpp"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
namespace fs=std::filesystem;
using Path=fs::path;
using U=std::uint64_t;
using Storage=gtrader::continuous_sim::StorageV1;

void check(bool ok,const char* detail) {
  if (!ok) throw std::runtime_error(detail);
}

struct Temp {
  char name[64]="/tmp/continuous-storage-XXXXXX";
  Temp() { check(::mkdtemp(name)!=nullptr,"private test directory"); }
  ~Temp() { std::error_code ec; fs::remove_all(name,ec); }
};

U segment(const Path& root,U term) {
  const auto name=std::to_string(term);
  const auto dir=root/name;
  check(fs::create_directory(dir),"fresh segment");
  const auto archive=std::string(9000,'a')+name;
  for (const auto& file:{dir/"local",dir/"origin",root/("primary-"+name)})
    std::ofstream(file,std::ios::binary)<<archive;
  const std::string mark="settlement-v1-18-1-99-"+name+"-2-10";
  std::ofstream(dir/mark)<<mark;
  std::array<U,1034> words{18,1,99,term,2,10,100,500};
  words.back()=term+1;
  std::ofstream(dir/"pending",std::ios::binary).write(
      reinterpret_cast<const char*>(words.data()),sizeof(words));
  fs::create_hard_link(dir/"pending",dir/"committed");
  return Storage::stamp(words);
}

void archive_boundaries() {
  Temp tmp;
  const Path root=tmp.name;
  const auto stamp=segment(root,1);
  const auto dir=root/"1",origin=dir/"origin";
  constexpr U block=64*1024;
  const std::string archive(2*block+17,'a');
  for (const auto& path:{dir/"local",origin})
    std::ofstream(path,std::ios::binary)<<archive;
  U pairs=99;
  check(Storage::verify_receipt(dir,stamp,&pairs) && pairs==3,"three archive block pairs");
  const auto replace=[&](U offset,char byte) {
    std::fstream(origin,std::ios::binary|std::ios::in|std::ios::out).seekp(offset).put(byte);
  };
  for (auto offset:{block-1,block,block+1,2*block,2*block+16}) {
    replace(offset,'b');
    check(!Storage::verify_receipt(dir,stamp,&pairs) && pairs==1+offset/block,
          "mismatch at or beyond archive boundary");
    replace(offset,'a');
  }
  check(Storage::verify_receipt(dir,stamp),"repaired archive");
  fs::resize_file(origin,archive.size()-1);
  check(!Storage::verify_receipt(dir,stamp,&pairs) && !pairs,"archive size mismatch");
  fs::remove(origin);
  fs::create_hard_link(dir/"local",origin);
  check(!Storage::verify_receipt(dir,stamp,&pairs) && !pairs,"aliased archive copies");
}

void budgets() {
  Temp tmp;
  Storage s(tmp.name,{100,15,1,2});
  check(s.sample(40,30,2) && s.stats().bytes==100,"exact capacity");
  check(!s.sample(40,30,3) && s.stats().pressure && s.stats().bytes==115,"aggregate workers");
  check(s.sample(40,0,0) && s.stats().peak_bytes==115 && !s.stats().pressure,"worker release");
  check(!s.sample(UINT64_MAX,1,0) && !s.sample(1,1,UINT64_MAX),"overflow");
  Temp full;
  Storage disk(full.name,{100,15,UINT64_MAX,2});
  check(!disk.sample(1,1,1) && disk.stats().available>0,"reserve disk floor");
}

void rotation() {
  Temp tmp;
  const Path root=tmp.name;
  Storage s(root);
  for (U i=1;i<=40;++i) {
    const U stamp=segment(root,i);
    std::thread observer([&] {
      for (int j=0;j<8;++j)
        check(s.sample(100,200,3) && s.stats().warm<=2,"concurrent sample");
    });
    const auto moved=s.retire(i,stamp);
    observer.join();
    check(moved,"rotate history");
    const auto state=s.stats();
    check(state.warm==std::min<U>(2,i) && state.cold==i-state.warm,"bounded warm set");
    if (!(i%7)) check(s.finish(),"intermediate drain");
  }
  (void)segment(root,41);
  check(s.finish() && s.finish() && s.stats().primaries==40,"incremental final drain");
  check(fs::exists(root/"primary-41") && fs::exists(root/"41"/"local"),"active retained");
  for (U i=1;i<=40;++i) {
    const auto dir=root/(i<=38 ? "cold" : "warm")/std::to_string(i);
    check(fs::equivalent(dir/"committed",dir/"pending") && fs::exists(dir/"primary") &&
          fs::exists(dir/"local") && fs::exists(dir/"origin"),"closed evidence intact");
  }
}

void faults() {
  for (int i=0;i<7;++i) {
    Temp tmp;
    const Path root=tmp.name;
    Storage s(root);
    auto tag=segment(root,1);
    const auto dir=root/"1";
    if (i==0) fs::remove(dir/"committed");
    if (i==1) std::ofstream(dir/"origin")<<std::string(9000,'b')<<"1";
    if (i==2) std::ofstream(dir/"settlement-v1-18-1-99-1-2-10")<<"broken";
    if (i==3) ++tag;
    if (i==4) fs::create_directory(root/"warm"/"1");
    if (i==5) {
      fs::remove(dir/"origin");
      fs::create_symlink(dir/"local",dir/"origin");
    }
    if (i==6) std::ofstream(dir/"settlement-v1-18-1-99-1-2-11")<<"unresolved";
    check(!s.retire(1,tag) && !s.sample(1,1,1) && s.stats().failed,"fault latched");
    check(fs::exists(dir/"pending") && fs::exists(dir/"local") &&
          fs::exists(root/"primary-1"),"unresolved evidence retained");
  }
  Temp tmp;
  const Path root=tmp.name;
  Storage s(root,{100,10,1,1});
  check(s.retire(1,segment(root,1)),"first warm");
  std::fstream(root/"warm"/"1"/"committed",std::ios::binary|std::ios::in|std::ios::out)
      .seekp(8192).put('X');
  check(!s.retire(2,segment(root,2)) && fs::exists(root/"warm"/"1"/"committed") &&
        fs::exists(root/"2"/"committed"),"payload damage before cold transition");
  Temp bad;
  const Path other=bad.name;
  Storage direct(other,{100,10,1,0});
  check(direct.retire(1,segment(other,1)) && direct.stats().cold==1,"immediate cold");
  std::ofstream(other/"primary-1")<<"short";
  check(!direct.finish() && fs::exists(other/"primary-1") &&
        fs::exists(other/"cold"/"1"/"committed"),"failed writer retained");
}
}

int main() try {
  archive_boundaries();
  budgets();
  rotation();
  faults();
  return 0;
} catch (const std::exception& e) {
  std::cerr<<e.what()<<'\n';
  return 1;
}
