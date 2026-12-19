#include <gtrader/runtime/owner_archive_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::runtime::detail {
namespace {
using U=std::uint64_t;
using Byte=std::uint8_t;
using Status=ArchiveStatusV1;
using Frame=JournalFrameStatusV1;
constexpr std::size_t fixed=10+23*8+8;
constexpr std::size_t max_words=256;
constexpr JournalReplayLayoutV1 layout{{'G','O','A','1'},8,10,fixed+max_words*8,
    [](std::uint16_t version,std::uint32_t) noexcept {
      return version==1 ? Frame::Frame : Frame::UnsupportedVersion;
    }};

struct File {
  int fd;
  ~File() { if (fd>=0) ::close(fd); }
  bool matches(const VerifiedFileCutV1& cut) const {
    struct stat st{};
    return fd>=0 && ::fstat(fd,&st)==0 && S_ISREG(st.st_mode) &&
        static_cast<U>(st.st_dev)==cut.device && static_cast<U>(st.st_ino)==cut.inode &&
        st.st_size>=0 && static_cast<U>(st.st_size)==cut.file_size;
  }
};

std::array<U,12> pins(const ReplayManifestV1& m) {
  return {m.scope.tenant,m.scope.partition,m.scope.generation,m.scope.revision,
          m.domain,m.schema,m.code,m.configuration,m.initial,m.references,m.seed,m.experiment};
}

void append(std::vector<Byte>& batch,const ReplayManifestV1& m,const ArchiveRowV1& row) {
  const auto start=batch.size();
  const auto size=fixed+8*row.payload.size();
  batch.resize(start+size);
  auto frame=std::span{batch}.subspan(start);
  std::ranges::copy(layout.magic,frame.begin());
  auto out=frame.subspan(4);
  put_be(out,static_cast<std::uint32_t>(size));
  put_be(out,std::uint16_t{1});
  for (auto v:pins(m)) put_be(out,v);
  const auto& e=row.event;
  for (auto v:std::array<U,11>{e.event_id,e.tenant_id,e.partition_key,e.producer_id,
           e.producer_sequence,e.correlation_id,e.causation_id,e.schema_version,
           row.ordinal,row.source_ns,row.owner_ns}) put_be(out,v);
  for (auto v:row.payload) put_be(out,v);
  put_be(out,journal_crc32_v1(frame.first(size-8)));
  put_be(out,kJournalCommitMarkerV1);
}

bool unpack(std::span<const Byte> frame,const ReplayManifestV1& m,ArchiveRowV1& row) {
  auto in=frame.subspan(10,frame.size()-18);
  for (auto v:pins(m)) if (take_be<U>(in)!=v) return false;
  auto& e=row.event;
  for (auto* v:{&e.event_id,&e.tenant_id,&e.partition_key,&e.producer_id,
                &e.producer_sequence,&e.correlation_id,&e.causation_id})
    *v=take_be<U>(in);
  if (take_be<U>(in)!=1) return false;
  row.ordinal=take_be<U>(in);
  row.source_ns=take_be<U>(in);
  row.owner_ns=take_be<U>(in);
  for (auto& v:row.payload) v=take_be<U>(in);
  return in.empty();
}
} // namespace

ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io) {
  if (HotPathIoScopeV1::active()) return {Status::Forbidden};
  if (!width || width>max_words || !m.valid() || path.empty() ||
      path.native().find('\0')!=std::string::npos) return {};
  File file{::open(path.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600)};
  if (file.fd<0) return {Status::Unavailable};
  ArchiveRowV1 row;
  std::vector<Byte> batch;
  JournalCrc32V1 crc;
  U count=0,bytes=0,last=0;
  ReplayCutV1 cut{};
  for (;;) {
    batch.clear();
    auto result=ArchivePollV1::Empty;
    for (unsigned n=0;n<64;++n) {
      result=next(row,cut);
      if (result!=ArchivePollV1::Row) break;
      if (!row.event.valid() || row.event.tenant_id!=m.scope.tenant ||
          row.event.partition_key!=m.scope.partition || row.payload.size()!=width ||
          row.ordinal!=count+1 || row.owner_ns<last) return {};
      ++count;
      last=row.owner_ns;
      append(batch,m,row);
    }
    if (result==ArchivePollV1::Invalid) return {};
    if (!batch.empty()) {
      if (batch.size()>UINT64_MAX-bytes ||
          journal_commit_bytes_v1(file.fd,batch,io)!=JournalCommitStatusV1::Durable)
        return {Status::Unknown};
      crc.update(batch);
      bytes+=batch.size();
    }
    if (result==ArchivePollV1::Finished) break;
    if (batch.empty()) std::this_thread::sleep_for(std::chrono::microseconds{50});
  }
  if (cut.first_loss || count!=cut.attempted) return {Status::Loss};
  if (!count || cut.scope!=m.scope) return {};
  const auto verified=verified_file_cut_v1(path);
  if (!verified || !file.matches(*verified) || verified->length!=bytes ||
      verified->crc32!=crc.value()) return {Status::Unknown};
  if (::close(std::exchange(file.fd,-1))!=0) return {Status::Unknown};
  return {Status::Sealed,ReplaySealV1{m,cut,*verified}};
}

bool read_archive_v1(const std::filesystem::path& path,const ReplaySealV1& seal,
    std::size_t width,const ArchiveReadV1& read) {
  const auto& cut=seal.cut;
  const auto& file=seal.file;
  if (HotPathIoScopeV1::active() || !width || width>max_words || !cut.attempted ||
      cut.scope!=seal.manifest.scope || cut.first_loss || file.length!=file.file_size)
    return false;
  const auto size=fixed+width*8;
  if (file.length%size || file.length/size!=cut.attempted ||
      verified_file_cut_v1(path)!=file) return false;
  File input{::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
  if (!input.matches(file)) return false;
  JournalCrc32V1 consumed;
  ArchiveRowV1 row;
  row.payload.resize(width);
  for (U offset=0;offset<file.length;offset+=size) {
    const auto frame=read_journal_frame_v1(input.fd,offset,file.length,layout);
    if (frame.status!=Frame::Frame || frame.bytes.size()!=size ||
        !unpack(frame.bytes,seal.manifest,row) || !read(row)) return false;
    consumed.update(frame.bytes);
  }
  return consumed.value()==file.crc32 && input.matches(file) &&
      verified_file_cut_v1(path)==file;
}

} // namespace gtrader::runtime::detail
