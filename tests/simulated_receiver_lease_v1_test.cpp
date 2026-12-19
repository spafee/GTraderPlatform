#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/runtime/simulated_receiver_lease_v1.hpp>

#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>

namespace {
using namespace gtrader::runtime;
namespace fs=std::filesystem;
using Lease=SimulatedReceiverLeaseV1;
using Anchor=SimulatedLeaseAnchorV1;
using namespace std::string_view_literals;
constexpr auto binding="scope-1\0instance-1"sv;
static_assert(!std::is_copy_constructible_v<Lease> && !std::is_move_constructible_v<Lease>);

void binding_and_term(const fs::path& path) {
  Lease lease,other;
  assert(!Lease::provision("relative",binding) && !Lease::provision(path,""));
  assert(!Lease::provision(path,std::string(4097,'x')) && !fs::exists(path));
  {
    HotPathIoScopeV1 hot;
    assert(!Lease::provision(path,binding));
  }
  const auto id=Lease::provision(path,binding).value();
  assert(!Lease::provision(path,binding));
  assert(!lease.acquire(path,{},binding,0,1,0));
  assert(!lease.acquire(path,{id.device,id.inode+1},binding,0,1,0));
  assert(!lease.acquire(path,id,"scope-1\0instance-2"sv,0,1,0));
  assert(!lease.acquire(path,id,binding,0,0,0));
  assert(!lease.acquire(path,id,binding,UINT64_MAX,1,0));
  {
    HotPathIoScopeV1 hot;
    assert(!lease.acquire(path,id,binding,0,1,0));
  }
  assert(lease.acquire(path,id,binding,0,1,17));
  assert(!lease.acquire(path,id,binding,1,2,18));
  assert(!other.acquire(path,id,binding,1,2,18));
  lease.release();
  lease.release();
  assert(!other.acquire(path,id,binding,0,1,17));
  assert(!other.acquire(path,id,binding,1,2,16));
  assert(other.acquire(path,id,binding,1,2,17));
  other.release();
  SimulatedEpochFenceV1 legacy(path,{1,2,3},SimulatedFenceOpenV1::RecoverExisting);
  assert(!legacy.healthy() && lease.acquire(path,id,binding,2,1,18));
  const auto original=path.string()+".old";
  SimulatedEpochFenceV1 old(original,{1,2,3},SimulatedFenceOpenV1::CreateNew);
  struct stat st{};
  assert(old.healthy() && ::stat(original.c_str(),&st)==0);
  const Anchor old_id{static_cast<std::uint64_t>(st.st_dev),static_cast<std::uint64_t>(st.st_ino)};
  assert(!other.acquire(original,old_id,binding,0,1,0) && old.grant(1));
}

void two_processes(const fs::path& path) {
  const auto id=Lease::provision(path,binding).value();
  int ready[2]{},done[2]{};
  assert(::pipe(ready)==0 && ::pipe(done)==0);
  const auto child=::fork();
  assert(child>=0);
  Lease lease;
  char byte{};
  if (!child) {
    ::close(ready[1]);
    ::close(done[0]);
    assert(::read(ready[0],&byte,1)==1);
    byte=lease.acquire(path,id,binding,0,2,1);
    assert(::write(done[1],&byte,1)==1);
    ::pause();
    ::_exit(2);
  }
  ::close(ready[0]);
  ::close(done[1]);
  assert(::write(ready[1],"!",1)==1);
  const bool local=lease.acquire(path,id,binding,0,1,1);
  assert(::read(done[0],&byte,1)==1 && local!=bool(byte));
  ::close(done[0]);
  ::close(ready[1]);
  Lease next;
  assert(!next.acquire(path,id,binding,1,3,2));
  int status{};
  assert(::kill(child,SIGKILL)==0 && ::waitpid(child,&status,0)==child && WIFSIGNALED(status));
  lease.release();
  assert(!next.acquire(path,id,binding,0,3,2) && next.acquire(path,id,binding,1,3,2));
  const auto inherited=::fork();
  assert(inherited>=0);
  if (!inherited) {
    next.release(); // Closing this copy must not unlock the parent's description.
    ::_exit(lease.acquire(path,id,binding,2,4,3) ? 1 : 0);
  }
  assert(::waitpid(inherited,&status,0)==inherited && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(!lease.acquire(path,id,binding,2,4,3));
  next.release();
  assert(lease.acquire(path,id,binding,2,4,3));
}

void failed_grant(const fs::path& path) {
  const auto id=Lease::provision(path,binding).value();
  Lease lease;
  assert(!lease.acquire(path,id,binding,0,1,5,[](int fd) {
    assert((::fcntl(fd,F_GETFD)&FD_CLOEXEC)!=0);
    errno=EIO;
    return -1;
  }));
  assert(!lease.acquire(path,id,binding,0,1,5));
  assert(!lease.acquire(path,id,binding,1,2,4));
  assert(!lease.acquire(path,id,binding,1,2,6,[](int fd) {
    struct stat st{};
    assert(::fstat(fd,&st)==0);
    return S_ISDIR(st.st_mode) ? -1 : ::fsync(fd);
  }));
  assert(!lease.acquire(path,id,binding,1,2,6));
  const fs::path saved=path.string()+".saved";
  assert(!lease.acquire(path,id,binding,2,3,7,[&](int fd) {
    fs::rename(path,saved);
    fs::copy_file(saved,path);
    return ::fsync(fd);
  }));
  assert(!lease.acquire(path,id,binding,3,4,8));
  fs::rename(saved,path);
  assert(!lease.acquire(path,id,binding,3,4,8,[](int fd) {
    struct stat st{};
    assert(::fstat(fd,&st)==0);
    if (S_ISREG(st.st_mode)) assert(::pwrite(fd,"X",1,0)==1);
    return ::fsync(fd);
  }));
  assert(!lease.acquire(path,id,binding,4,5,9));
}

void damaged_log(const fs::path& path) {
  const auto id=Lease::provision(path,binding).value();
  const auto size=fs::file_size(path);
  Lease lease;
  const fs::path alias=path.string()+".alias";
  fs::create_hard_link(path,alias);
  assert(!lease.acquire(path,id,binding,0,1,0));
  fs::remove(alias);
  fs::create_symlink(path,alias);
  assert(!lease.acquire(alias,id,binding,0,1,0));
  std::ofstream(path,std::ios::app)<<"GFE1";
  assert(!lease.acquire(path,id,binding,0,1,0) && fs::file_size(path)==size+4);
  fs::resize_file(path,size);
  const fs::path other=path.string()+".other";
  const auto second=Lease::provision(other,binding).value();
  const auto offset=fs::file_size(other);
  assert(lease.acquire(other,second,binding,0,1,0));
  lease.release();
  std::ifstream input(other,std::ios::binary);
  input.seekg(static_cast<std::streamoff>(offset));
  std::ofstream(path,std::ios::app|std::ios::binary)<<input.rdbuf();
  assert(fs::file_size(path)>size && !lease.acquire(path,id,binding,1,2,1));
  fs::resize_file(path,16U*1024U*1024U+1);
  assert(!lease.acquire(path,id,binding,1,2,1));
}
} // namespace

int main() {
  ::alarm(20);
  char dir[]="/tmp/gtrader-lease-XXXXXX";
  assert(::mkdtemp(dir));
  const auto root=fs::canonical(dir);
  binding_and_term(root/"grant");
  two_processes(root/"concurrent");
  failed_grant(root/"uncertain");
  damaged_log(root/"damaged");
  fs::remove_all(root);
}
