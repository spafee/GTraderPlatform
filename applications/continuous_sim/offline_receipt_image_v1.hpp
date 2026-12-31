#pragma once
#include <gtrader/execution_projection/memory_settlement_delivery_v1.hpp>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
namespace gtrader::execution_projection {
// Only the cold worker owns this descriptor pair. No network consumer,
// delivery marker or committed name exists at preparation.
class OfflineReceiptImageV1 final {
  using D=MemorySettlementDeliveryV1;
  int directory=-1,fd=-1;
  std::weak_ptr<const D::Receipt> staged;
  // Pin both the original inode and its private directory through publication.
  // An unresolved stage is retained for inspection, never reused or retried.
  bool bound(const std::filesystem::path& dir,const char* name,int links,size_t length) const {
    struct stat file{},entry{},parent{},current{};
    return !::fstat(directory,&parent) && !::lstat(dir.c_str(),&current) &&
        parent.st_dev==current.st_dev && parent.st_ino==current.st_ino &&
        !::fstat(fd,&file) && S_ISREG(file.st_mode) && file.st_nlink==nlink_t(links) &&
        file.st_size==off_t(length) && !::fstatat(directory,name,&entry,AT_SYMLINK_NOFOLLOW) &&
        file.st_dev==entry.st_dev && file.st_ino==entry.st_ino;
  }
public:
  using U=std::uint64_t;
  using Header=std::array<U,6>;
  static Header header(const D::Key& k) {
    return {k.consumer,k.scope.tenant,k.scope.partition,k.scope.generation,k.scope.revision,k.ordinal};
  }
  static std::vector<U> encode(const D::Receipt& r) {
    const auto key=header(r.key);
    std::vector<U> data;
    data.reserve(key.size()+r.committed.size());
    for (const auto word:key) data.push_back(word);
    data.insert(data.end(),r.committed.begin(),r.committed.end());
    return data;
  }
  OfflineReceiptImageV1()=default;
  OfflineReceiptImageV1(const OfflineReceiptImageV1&)=delete;
  ~OfflineReceiptImageV1() {
    if (fd>=0) ::close(fd);
    if (directory>=0) ::close(directory);
  }
  bool stage(const D& d,const std::filesystem::path& dir,std::uint64_t limit) {
    if (directory>=0 || d.busy_ || d.inspection_only_ || d.prior_ ||
       d.status()!=D::Status::Ready || runtime::HotPathIoScopeV1::active() ||
       d.payload_bytes()>limit) return false;
    directory=::open(dir.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if (directory<0) return false;
    fd=::openat(directory,".stage",O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) return false;
    const auto words=encode(*d.candidate_);
    const auto size=words.size()*sizeof(words[0]);
    const auto data=std::span{reinterpret_cast<const std::uint8_t*>(words.data()),size};
    if (runtime::journal_commit_bytes_v1(fd,data)!=runtime::JournalCommitStatusV1::Durable ||
        !bound(dir,".stage",1,size)) return false;
    staged=d.candidate_;
    return true;
  }
  template<class Times>
  bool publish(const std::filesystem::path& dir,const D::Receipt& receipt,
               std::span<const std::uint8_t> data,Times& timing,U (*now)()) {
    // Only submit_once supplies this exact snapshot after durable intent.
    const auto expected=staged.lock();
    staged.reset();
    if (expected.get()!=&receipt || fd<0 || runtime::HotPathIoScopeV1::active()) return false;
    const auto size=data.size();
    // The pending payload phase is a full readback of the earlier write.
    if (!bound(dir,".stage",1,size)) return false;
    timing.opened=now();
    std::array<std::uint8_t,16384> scratch{};
    if (runtime::journal_compare_range_v1(fd,0,data,scratch).status!=
        runtime::JournalCompareStatusV1::Equal) return false;
    timing.written=timing.synced=now();
    // Link both names independently to the pinned stage. Chaining them
    // would let a changed pending path become the source of both names.
    // The third name blocks recovery until the pair has been checked.
    if (::linkat(directory,".stage",directory,"pending",0)) return false;
    if (!bound(dir,"pending",2,size) || !bound(dir,".stage",2,size)) return false;
    // No payload sync or close here. Final descriptor close is part of link.
    timing.closed=timing.synced;
    if (::linkat(directory,".stage",directory,"committed",0)) return false;
    if (!bound(dir,"pending",3,size) || !bound(dir,"committed",3,size) ||
       !bound(dir,".stage",3,size) || ::unlinkat(directory,".stage",0) ||
       !bound(dir,"pending",2,size) || !bound(dir,"committed",2,size)) return false;
    const int rc=::close(fd);
    fd=-1;
    return !rc;
  }
};
}
