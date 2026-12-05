#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {
using Status=LegacyPairMigrationStatusV1;
using Frame=runtime::JournalFrameStatusV1;
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kHeader=10,kTrailer=8,kFixedPayload=46,kMaxPath=4096;
constexpr runtime::JournalReplayLayoutV1 kLayout{{'L','P','M','1'},8,
    kHeader,2*kMaxPath+1024,[](std::uint16_t version,std::uint32_t size) noexcept {
      if (version!=1) return Frame::UnsupportedVersion;
      return size>=kHeader+kFixedPayload+kTrailer ? Frame::Frame : Frame::Corrupt;
    }};

struct Descriptor {
  const int fd;
  explicit Descriptor(int value) : fd(value) {}
  ~Descriptor() { if (fd>=0) ::close(fd); }
  Descriptor(const Descriptor&)=delete;
  Descriptor& operator=(const Descriptor&)=delete;
};

bool normalized(const std::filesystem::path& value) {
  const auto& bytes=value.native();
  return value.is_absolute() && value.lexically_normal()==value &&
      bytes.size()<=kMaxPath && bytes.find('\0')==std::string::npos;
}

bool same_identity(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino;
}

bool directory_matches(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISDIR(named.st_mode) && same_identity(opened,named);
}

bool file_matches(int file,int directory,const std::string& name,std::size_t size) {
  struct stat opened{},named{};
  return ::fstat(file,&opened)==0 &&
      ::fstatat(directory,name.c_str(),&named,AT_SYMLINK_NOFOLLOW)==0 &&
      S_ISREG(named.st_mode) && same_identity(opened,named) &&
      opened.st_size==static_cast<off_t>(size) && named.st_size==opened.st_size;
}

std::string record_name(std::uint64_t tenant,std::uint64_t command) {
  return "pair-"+std::to_string(tenant)+"-"+std::to_string(command)+".lpm";
}

void append_number(Bytes& out,std::uint64_t value,std::size_t width) {
  for (std::size_t n=width;n>0;--n)
    out.push_back(static_cast<std::uint8_t>(value>>(8*(n-1))));
}

void append_path(Bytes& out,const std::filesystem::path& path) {
  const auto& bytes=path.native();
  append_number(out,bytes.size(),4);
  out.insert(out.end(),bytes.begin(),bytes.end());
}

Bytes encode(const LegacyPairMigrationRecordV1& record) {
  const auto route=pair_binding_v3_frame(record.archived_route);
  const auto& entry=record.source;
  Bytes out{'L','P','M','1'};
  const auto size=kHeader+kFixedPayload+kTrailer+8+record.inventory_path.native().size()+
      entry.original_path.native().size()+route.size();
  append_number(out,size,4);
  append_number(out,1,2);
  append_number(out,record.inventory_device,8);
  append_number(out,record.inventory_inode,8);
  append_number(out,entry.device,8);
  append_number(out,entry.inode,8);
  append_number(out,entry.byte_size,8);
  append_number(out,entry.crc32,4);
  append_number(out,entry.pair_version,2);
  append_path(out,record.inventory_path);
  append_path(out,entry.original_path);
  out.insert(out.end(),route.begin(),route.end());
  append_number(out,runtime::journal_crc32_v1(out),4);
  append_number(out,runtime::kJournalCommitMarkerV1,4);
  return out;
}

std::uint64_t read_number(const Bytes& data,std::size_t& offset,std::size_t width) {
  std::uint64_t result{};
  for (std::size_t i=0;i<width;++i) result=(result<<8U)|data[offset++];
  return result;
}

std::optional<std::filesystem::path> read_path(
    const Bytes& data,std::size_t& offset,std::size_t end) {
  if (end-offset<4) return std::nullopt;
  const auto size=read_number(data,offset,4);
  if (size==0 || size>kMaxPath || size>end-offset) return std::nullopt;
  std::filesystem::path path(std::string(data.begin()+offset,data.begin()+offset+size));
  offset+=size;
  if (!normalized(path)) return std::nullopt;
  return path;
}

std::optional<LegacyPairMigrationRecordV1> decode(const Bytes& bytes) {
  LegacyPairMigrationRecordV1 record;
  std::size_t offset=kHeader;
  record.inventory_device=read_number(bytes,offset,8);
  record.inventory_inode=read_number(bytes,offset,8);
  record.source.device=read_number(bytes,offset,8);
  record.source.inode=read_number(bytes,offset,8);
  record.source.byte_size=read_number(bytes,offset,8);
  record.source.crc32=static_cast<std::uint32_t>(read_number(bytes,offset,4));
  record.source.pair_version=static_cast<std::uint16_t>(read_number(bytes,offset,2));
  if (record.source.pair_version!=1 && record.source.pair_version!=2)
    return std::nullopt;
  const auto end=bytes.size()-kTrailer;
  const auto inventory=read_path(bytes,offset,end);
  if (!inventory) return std::nullopt;
  const auto source=read_path(bytes,offset,end);
  if (!source) return std::nullopt;
  const auto route=parse_pair_binding_v3_frame(Bytes(bytes.begin()+offset,bytes.begin()+end));
  if (!route) return std::nullopt;
  record.inventory_path=*inventory;
  record.source.original_path=*source;
  record.archived_route=*route;
  return record;
}

bool same_entry(const LegacyPairQuarantineEntryV1& a,
    const LegacyPairQuarantineEntryV1& b) {
  return a.original_path==b.original_path && a.device==b.device && a.inode==b.inode &&
      a.byte_size==b.byte_size && a.crc32==b.crc32 &&
      a.pair_version==b.pair_version && a.disposition==b.disposition;
}

LegacyPairMigrationRecoveryV1 recover_record(
    int directory,const std::string& name,
    const std::function<Status(const Bytes&)>& verify={}) {
  const Descriptor file(::openat(directory,name.c_str(),
      O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
  if (file.fd<0)
    return {errno==ENOENT ? Status::Missing : Status::IoError,{}};
  struct stat info{};
  if (::fstat(file.fd,&info)!=0) return {};
  if (!S_ISREG(info.st_mode)) return {Status::Corrupt,{}};
  const auto size=static_cast<std::uint64_t>(info.st_size);
  const auto frame=runtime::read_journal_frame_v1(file.fd,0,size,kLayout);
  if (frame.status==Frame::IoError) return {};
  if (frame.status!=Frame::Frame || frame.bytes.size()!=size)
    return {Status::Corrupt,{}};
  auto record=decode(frame.bytes);
  if (!record || record_name(record->archived_route.scoped.pair.admitted.proposal.tenant_id,
      record->archived_route.scoped.pair.command_id)!=name)
    return {Status::Corrupt,{}};
  if (::fsync(file.fd)!=0 || ::fsync(directory)!=0) return {};
  if (verify) {
    const auto verdict=verify(frame.bytes);
    if (verdict!=Status::Replay) return {verdict,{}};
  }
  Bytes confirmed(frame.bytes.size());
  if (!runtime::journal_read_exact_v1(file.fd,0,confirmed.data(),confirmed.size()) ||
      confirmed!=frame.bytes || !file_matches(file.fd,directory,name,confirmed.size()))
    return {};
  return {Status::Replay,std::move(record)};
}

struct StagedFile {
  int directory;
  std::string name;
  int fd{-1};
  explicit StagedFile(int directory_fd) : directory(directory_fd) {
    static std::atomic<std::uint64_t> sequence{};
    for (unsigned attempt=0;attempt<8;++attempt) {
      name=".lpm-pending-"+std::to_string(::getpid())+"-"+
          std::to_string(sequence.fetch_add(1,std::memory_order_relaxed));
      fd=::openat(directory,name.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
      if (fd>=0 || errno!=EEXIST) break;
    }
  }
  ~StagedFile() {
    if (fd>=0) {
      if (file_matches(fd,directory,name,file_size()))
        (void)::unlinkat(directory,name.c_str(),0);
      ::close(fd);
    }
  }
  StagedFile(const StagedFile&)=delete;
  StagedFile& operator=(const StagedFile&)=delete;

  std::size_t file_size() const {
    struct stat info{};
    return ::fstat(fd,&info)==0 ? static_cast<std::size_t>(info.st_size) : 0;
  }
};
} // namespace

std::filesystem::path legacy_pair_migration_record_path(
    const std::filesystem::path& directory,std::uint64_t tenant,
    std::uint64_t command) {
  return directory/record_name(tenant,command);
}

LegacyPairMigrationRecoveryV1 recover_legacy_pair_migration(
    const std::filesystem::path& path,std::uint64_t tenant,std::uint64_t command) {
  if (runtime::HotPathIoScopeV1::active() || !normalized(path) || !tenant || !command)
    return {};
  const Descriptor directory(::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW));
  if (directory.fd<0 || !directory_matches(directory.fd,path)) return {};
  auto result=recover_record(directory.fd,record_name(tenant,command));
  if (!directory_matches(directory.fd,path)) return {};
  return result;
}

bool verifies_legacy_pair_migration(
    const LegacyPairMigrationRecordV1& record,
    const DurablePairRecovery& pair,const LegacyPairQuarantineReaderV1& inventory,
    const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,const DurableInternalPairRouteV1& route) {
  if (runtime::HotPathIoScopeV1::active() || !inventory.healthy() || !inventory.file_cut() ||
      inventory.path()!=record.inventory_path || record.source.original_path!=pair.path() ||
      pair.version()!=record.source.pair_version) return false;
  const auto& cut=*inventory.file_cut();
  if (cut.device!=record.inventory_device || cut.inode!=record.inventory_inode ||
      std::count_if(inventory.entries().begin(),inventory.entries().end(),[&](const auto& entry) {
        return same_entry(entry,record.source);
      })!=1) return false;
  return inventory.still_valid() && pair.verifies_legacy_checkpoint(
      record.archived_route,oms,buy_ingress,sell_ingress,registry,route) &&
      inventory.still_valid();
}

LegacyPairMigrationStatusV1 persist_legacy_pair_migration(
    const std::filesystem::path& path,
    const DurablePairRecovery& pair,const LegacyPairQuarantineReaderV1& inventory,
    const PairBindingV3& archived_route,const oms::DurableReservationLedger& oms,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const DurableIngressSourceRegistry& registry,const DurableInternalPairRouteV1& route,
    std::function<int(int)> sync) {
  if (runtime::HotPathIoScopeV1::active() || !normalized(path)) return Status::IoError;
  const auto found=std::find_if(inventory.entries().begin(),inventory.entries().end(),
      [&](const auto& entry) { return entry.original_path==pair.path(); });
  if (!inventory.file_cut() || found==inventory.entries().end() ||
      !normalized(inventory.path()) || !normalized(found->original_path))
    return Status::InvalidEvidence;
  const auto& cut=*inventory.file_cut();
  const LegacyPairMigrationRecordV1 requested{
      inventory.path(),cut.device,cut.inode,*found,archived_route};
  const auto verifies=[&] {
    return verifies_legacy_pair_migration(
        requested,pair,inventory,oms,buy_ingress,sell_ingress,registry,route);
  };
  if (!verifies()) return Status::InvalidEvidence;
  const auto& binding=archived_route.scoped.pair;
  const auto name=record_name(binding.admitted.proposal.tenant_id,binding.command_id);
  const auto bytes=encode(requested);
  if (!decode(bytes)) return Status::InvalidEvidence;
  const Descriptor directory(::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW));
  if (directory.fd<0 || !directory_matches(directory.fd,path)) return Status::IoError;
  const auto read_existing=[&] {
    const auto existing=recover_record(directory.fd,name,[&](const auto& retained) {
      if (retained!=bytes) return Status::Conflict;
      return verifies() ? Status::Replay : Status::InvalidEvidence;
    });
    if (!directory_matches(directory.fd,path)) return Status::IoError;
    return existing.status;
  };
  if (const auto previous=read_existing();previous!=Status::Missing) return previous;
  if (!sync) sync=[](int fd) { return ::fsync(fd); };
  const StagedFile staged(directory.fd);
  if (staged.fd<0 ||
      !runtime::journal_write_exact_v1(staged.fd,bytes.data(),bytes.size()) ||
      sync(staged.fd)!=0) return Status::IoError;
  if (!verifies()) return Status::InvalidEvidence;
  Bytes confirmed(bytes.size());
  if (!directory_matches(directory.fd,path) ||
      !runtime::journal_read_exact_v1(staged.fd,0,confirmed.data(),confirmed.size()) ||
      confirmed!=bytes ||
      !file_matches(staged.fd,directory.fd,staged.name,bytes.size()))
    return Status::IoError;
  if (::linkat(directory.fd,staged.name.c_str(),directory.fd,name.c_str(),0)!=0)
    return errno==EEXIST ? read_existing() : Status::IoError;
  if (sync(directory.fd)!=0) return Status::IoError;
  const auto published=read_existing();
  if (published==Status::Missing) return Status::IoError;
  return published==Status::Replay ? Status::Published : published;
}

} // namespace gtrader::execution_flow
