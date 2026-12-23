#include "gro2_history_reader_v1.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <array>
#include <mutex>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Reader=gtrader::ems::detail::Gro2HistoryReaderV1;
namespace runtime=gtrader::runtime;

bool check(int fd,std::size_t offset,Reader::Bytes bytes,std::span<std::uint8_t> buffer) noexcept {
  return runtime::journal_compare_range_v1(fd,offset,bytes,buffer).status==
         runtime::JournalCompareStatusV1::Equal;
}

// Audit the actual callback ranges, independent of worker scheduling.
std::mutex audit_mutex;
std::vector<unsigned char> visits;
bool audit(int fd,std::size_t offset,Reader::Bytes bytes,std::span<std::uint8_t> buffer) noexcept {
  if (!check(fd,offset,bytes,buffer)) return false;
  std::lock_guard lock(audit_mutex);
  assert(!bytes.empty() && offset<visits.size() && bytes.size()<=visits.size()-offset);
  for (auto& n:std::span(visits).subspan(offset,bytes.size())) {
    assert(!n);
    ++n;
  }
  return true;
}

int main() {
  char root[]="/tmp/gro2-reader-XXXXXX";
  assert(::mkdtemp(root));
  std::vector<std::uint8_t> reference(1024*1024+3);
  for (std::size_t i=0;i<reference.size();++i) reference[i]=(i*13+i/257)%251;
  const auto create=[&](const char* name) {
    const int fd=::open((std::filesystem::path(root)/name).c_str(),
                        O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC,0600);
    assert(fd>=0 && runtime::journal_write_exact_v1(fd,reference.data(),reference.size()));
    return fd;
  };
  const int source=create("source"),replica=create("replica");
  {
    Reader reader;
    assert(!reader.pair(source,source,reference,check));
    assert(!reader.pair(source,replica,reference,nullptr));
    assert(!reader.seal(replica,{}));
    {
      runtime::HotPathIoScopeV1 scope;
      assert(!reader.pair(source,replica,reference,check));
    }
    std::thread other([&] { assert(!reader.seal(replica,reference)); });
    other.join();
    const auto child=::fork();
    assert(child>=0);
    if (!child) ::_exit(reader.seal(replica,reference) ? 1 : 0);
    int status{};
    assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    for (const std::size_t size:{4U,5U,192U*1024-1,192U*1024,192U*1024+1,1024U*1024+3}) {
      visits.assign(size,0);
      assert(reader.pair(source,replica,std::span(reference).first(size),audit));
      for (const auto n:visits) assert(n==1);
    }
    // Stress phase reuse with different descriptor roles and short batches.
    // Close each transient descriptor as soon as its synchronous call returns.
    for (unsigned i=0;i<1024;++i) {
      const auto tiny=std::span(reference).first(4+i%17);
      const int borrowed=::dup(i%2 ? source : replica);
      assert(borrowed>=0);
      std::chrono::nanoseconds comparison{-1};
      assert(reader.pair(borrowed,i%2 ? replica : source,tiny,check,&comparison));
      assert(comparison.count()>=0);
      assert(::close(borrowed)==0);
      assert(reader.seal(i%3 ? replica : source,tiny));
    }
    for (unsigned i=0;i<32;++i) {
      assert(reader.pair(source,replica,reference,check));
      assert(reader.seal(replica,reference));
    }
  }
  for (const int fd:{source,replica}) {
    for (const auto pos:{std::size_t{},std::size_t{192*1024-1},std::size_t{192*1024},
                         reference.size()/4,reference.size()/2,
                         3*(reference.size()/4),reference.size()-1}) {
      const auto changed=static_cast<std::uint8_t>(reference[pos]^1);
      assert(::pwrite(fd,&changed,1,pos)==1);
      Reader pair,seal;
      assert(!pair.pair(source,replica,reference,check));
      assert(!seal.seal(fd,reference));
      assert(::pwrite(fd,&reference[pos],1,pos)==1);
      assert(!pair.pair(source,replica,reference,check) && !seal.seal(fd,reference));
    }
  }
  assert(::ftruncate(replica,reference.size()-1)==0);
  {
    Reader reader;
    assert(!reader.pair(source,replica,reference,check));
  }
  assert(::close(source)==0 && ::close(replica)==0);
  std::filesystem::remove_all(root);
}
