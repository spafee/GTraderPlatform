#ifdef NDEBUG
#undef NDEBUG
#endif
#include "trader_preferences.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <future>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader::execution_projection::counter;
namespace fs=std::filesystem;
using Store=TapTraderPreferencesV1;
using Mode=TapTraderModeV1::Mode;

int main() {
  char tmp[]="/tmp/tap-mode-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path dir(tmp),root=dir/"traders";
  const Id alice("A/01"),bob("A_01");
  assert(!Store(root,0,alice).load() && !Store(root,1,Id{}).load());
  Store a(root,1,alice);
  assert(!a.save(Mode::Net));
  {
    gtrader::runtime::HotPathIoScopeV1 hot;
    assert(!a.load() && !a.save(Mode::Net));
  }
  assert(!fs::exists(root));
  assert(a.load() && a.error().empty());
  auto choice=a.choice();
  assert(choice->mode()==Mode::FollowProduct && a.save(Mode::Net));
  assert(a.choice()==choice && choice->mode()==Mode::Net);
  assert(!a.save(Mode(99)) && choice->mode()==Mode::Net && !a.error().empty());
  const auto path=fs::directory_iterator(root)->path();
  struct stat st{};
  assert(::stat(path.c_str(),&st)==0 && (st.st_mode&0777)==0600);
  assert(::stat(root.c_str(),&st)==0 && (st.st_mode&0777)==0700);
  Store next(root,1,alice),other(root,1,bob),tenant(root,2,alice);
  assert(next.load() && next.choice()->mode()==Mode::Net);
  assert(other.load() && other.choice()->mode()==Mode::FollowProduct);
  assert(tenant.load() && tenant.choice()->mode()==Mode::FollowProduct);
  assert(tenant.save(Mode::OpenClose) && other.save(Mode::FollowProduct));
  assert(next.load() && next.choice()->mode()==Mode::Net);
  assert(tenant.load() && tenant.choice()->mode()==Mode::OpenClose);

  // Simultaneous writers cannot silently overwrite an intervening revision.
  auto first=std::async(std::launch::async,[&]{return a.save(Mode::OpenClose);});
  bool second=next.save(Mode::FollowProduct);
  assert(first.get()!=second);
  const auto winner=second ? Mode::FollowProduct : Mode::OpenClose;
  assert((second ? choice : next.choice())->mode()==Mode::Net);
  assert(next.load() && next.choice()->mode()==winner);
  assert(next.save(Mode::FollowProduct));
  assert(a.load() && choice->mode()==Mode::FollowProduct);

  // Switching back to the same value is still a newer preference.
  assert(a.save(Mode::Net) && a.save(Mode::FollowProduct));
  assert(!next.save(Mode::OpenClose) && next.load());
  assert(next.choice()->mode()==Mode::FollowProduct);
  // Substitution, unknown formats and unsafe permissions keep the active choice.
  assert(a.save(Mode::OpenClose));
  const auto copy=dir/"saved";
  fs::rename(path,copy);
  assert(!a.save(Mode::Net) && !a.load());
  fs::create_symlink(copy,path);
  assert(!a.load() && !a.save(Mode::Net));
  fs::remove(path);
  fs::copy_file(fs::directory_iterator(root)->path(),path);
  assert(!a.load() && !a.save(Mode::Net));
  std::string saved;
  assert(std::getline(std::ifstream(copy),saved));
  saved.replace(saved.find_last_of(' ')+1,std::string::npos,"unknown");
  std::ofstream(path)<<saved<<"\n";
  assert(!a.load() && !a.save(Mode::Net));
  std::ofstream(path)<<"unknown\n";
  assert(!a.load() && !a.save(Mode::Net));
  assert(a.choice()->mode()==Mode::OpenClose);
  fs::rename(copy,path);
  assert(::chmod(path.c_str(),0644)==0 && !a.load());
  assert(::chmod(path.c_str(),0600)==0 && a.load());
  assert(::chmod(root.c_str(),0755)==0 && !a.save(Mode::Net));
  assert(a.choice()->mode()==Mode::OpenClose && !a.error().empty());
  assert(::chmod(root.c_str(),0700)==0 && a.load() && a.error().empty());
  fs::create_directory_symlink(root,dir/"alias");
  assert(!Store(dir/"alias",1,alice).load());
  assert(!Store(path,1,alice).load());
  fs::remove_all(dir);
}
