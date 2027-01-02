#include <gtrader/runtime/owner_archive_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::runtime::detail {
namespace {
using U=std::uint64_t;
using Byte=std::uint8_t;
using Status=ArchiveStatusV1;
using Frame=JournalFrameStatusV1;
constexpr std::size_t fixed=owner_frame_header_and_trailer_v1;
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
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic) {
  return write_archive_v1(path,m,width,next,io,diagnostic,nullptr);
}
ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* worker) {
  return write_archive_v1(path,m,width,next,io,diagnostic,worker,ArchiveBatchV1::Standard);
}
ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* worker,ArchiveBatchV1 limit) {
  return write_archive_v1(path,m,width,next,io,diagnostic,worker,limit,0);
}
ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* worker,ArchiveBatchV1 limit,U snapshot_rows) {
  return write_archive_v1(path,m,width,next,io,diagnostic,worker,limit,snapshot_rows,ArchiveDrainV1::Fixed);
}
ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* worker,ArchiveBatchV1 limit,U snapshot_rows,
    ArchiveDrainV1 drain) {
  if (HotPathIoScopeV1::active()) return {Status::Forbidden};
  if (limit!=ArchiveBatchV1::Standard && limit!=ArchiveBatchV1::Burst &&
      limit!=ArchiveBatchV1::Snapshot) return {};
  if (!width || width>max_words || !m.valid() || path.empty() ||
      path.native().find('\0')!=std::string::npos) return {};
  std::vector<Byte> batch;
  // Large fixed prefixes otherwise repeatedly relocate already encoded rows
  // on every independent cold copy. Bound scratch to one batch, even if the
  // prefix spans many batches. No reservation on an open-ended live writer.
  if (limit==ArchiveBatchV1::Snapshot && snapshot_rows) {
    const auto rows=std::min<U>(snapshot_rows,static_cast<unsigned>(limit));
    batch.reserve(rows*(fixed+8*width));
  }
  File file{::open(path.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600)};
  if (file.fd<0) return {Status::Unavailable};
  ArchiveRowV1 row;
  JournalCrc32V1 crc;
  U count=0,bytes=0,last=0;
  ReplayCutV1 cut{};
  for (;;) {
    batch.clear();
    const auto confirmed=count;
    auto result=ArchivePollV1::Empty;
    // Sample stop only between commits. Never widen an in-flight batch or
    // change the callback framing of a relay or an existing snapshot.
    const bool local=(drain==ArchiveDrainV1::LocalReplica && !io.write) ||
        drain==ArchiveDrainV1::TimedLocalPrimary;
    const bool retired=local && worker && limit==ArchiveBatchV1::Standard &&
        !snapshot_rows && worker->closing();
    const auto rows=retired ? local_drain_rows_v1 : static_cast<unsigned>(limit);
    for (unsigned n=0;n<rows;++n) {
      result=next(row,cut);
      if (result!=ArchivePollV1::Row) break;
      std::string_view violation;
      if (!row.event.valid() || row.event.tenant_id!=m.scope.tenant ||
          row.event.partition_key!=m.scope.partition) violation="envelope";
      else if (row.payload.size()!=width) violation="payload";
      else if (row.ordinal!=count+1) violation="ordinal";
      else if (row.owner_ns<last) violation="owner_ns";
      if (!violation.empty()) {
        diagnostic.first={count+1,violation};
        return {};
      }
      ++count;
      last=row.owner_ns;
      if (retired && !n) batch.reserve(rows*(fixed+8*width));
      append(batch,m,row);
    }
    if (result==ArchivePollV1::Invalid) return {};
    if (!batch.empty()) {
      if (batch.size()>UINT64_MAX-bytes) return {Status::Unknown};
      const auto commit=journal_commit_bytes_v1(file.fd,batch,io);
      if (commit!=JournalCommitStatusV1::Durable) {
        if (commit==JournalCommitStatusV1::Unknown)
          diagnostic.uncertain=ArchiveDiagnosticV1::Range{confirmed+1,count};
        return {Status::Unknown};
      }
      diagnostic.confirmed_through=count;
      if (worker && !worker->confirm(confirmed,count)) return {Status::Unknown};
      crc.update(batch);
      bytes+=batch.size();
    }
    if (result==ArchivePollV1::Finished) break;
    if (batch.empty()) std::this_thread::sleep_for(std::chrono::microseconds{50});
  }
  if (cut.first_loss || count!=cut.attempted) {
    // Wrong-thread recording also latches first_loss=1. Only report a
    // missing suffix when the drained prefix agrees with the final cut.
    if (cut.scope==m.scope && count<cut.attempted && cut.first_loss==count+1) {
      diagnostic.first={cut.first_loss,"loss"};
      diagnostic.missing=ArchiveDiagnosticV1::Range{cut.first_loss,cut.attempted};
    }
    return {Status::Loss};
  }
  if (!count || cut.scope!=m.scope) return {};
  const auto verified=verified_file_cut_v1(path);
  if (!verified || !file.matches(*verified) || verified->length!=bytes ||
      verified->crc32!=crc.value()) return {Status::Unknown};
  if (::close(std::exchange(file.fd,-1))!=0) return {Status::Unknown};
  return {Status::Sealed,ReplaySealV1{m,cut,*verified}};
}

bool read_archive_v1(const std::filesystem::path& path,const ReplaySealV1& seal,
    std::size_t width,const ArchiveReadV1& read,ArchiveDiagnosticV1& diagnostic) {
  return read_archive_range_v1(path,seal,width,read,diagnostic,0);
}

namespace {
// A sealed suffix starts at byte zero with an absolute ordinal. A growing
// input starts at its physical offset and may include one prior clock sample.
struct FrameRange {
  U offset,preceding,complete;
  bool boundary;
};

bool read_frames(const File& input,const ReplayManifestV1& manifest,std::size_t width,
                 FrameRange range,const ArchiveReadV1& read,ReplayDifferenceV1& first,
                 JournalCrc32V1* consumed) {
  const auto complete=range.complete;
  ArchiveRowV1 row;
  row.payload.resize(width);
  const auto size=fixed+width*8;
  // GOA1 has exactly one fixed, schema-pinned frame width. Read a
  // bounded batch without allocating or issuing two preads per record.
  // Check each individual header, commit marker and checksum before use.
  constexpr U batch_rows=64;
  std::vector<Byte> buffer(std::min(batch_rows,complete)*size);
  for (U i=0;i<complete;++i) {
    const auto ordinal=range.preceding+i+1;
    if (i%batch_rows==0 && !journal_read_exact_v1(input.fd,(range.offset+i)*size,buffer.data(),
        std::min(batch_rows,complete-i)*size)) return false;
    const auto frame=std::span<const Byte>{buffer}.subspan((i%batch_rows)*size,size);
    auto header=frame.subspan(4,6);
    auto trailer=frame.last(8);
    if (!std::ranges::equal(frame.first(4),layout.magic) ||
        take_be<std::uint32_t>(header)!=size || take_be<std::uint16_t>(header)!=1 ||
        take_be<std::uint32_t>(trailer)!=journal_crc32_v1(frame.first(size-8)) ||
        take_be<std::uint32_t>(trailer)!=kJournalCommitMarkerV1 ||
        !unpack(frame,manifest,row)) {
      first={ordinal,"frame"};
      break;
    }
    // A shorter file may have lost a middle frame. Verify physical
    // positions before interpreting the remaining length as a suffix.
    if (row.ordinal!=ordinal) {
      first={ordinal,"ordinal"};
      break;
    }
    if (!consumed) continue;
    if (!read(row)) {
      first={ordinal,"payload"};
      break;
    }
    // Fold the verified bytes once per read. An incremental scan also
    // validates the previous final row, already in its cumulative CRC.
    const auto rows=i%batch_rows+1;
    if (rows==batch_rows || i+1==complete) {
      auto batch=std::span<const Byte>{buffer}.first(rows*size);
      if (range.boundary && i<batch_rows) batch=batch.subspan(size);
      consumed->update(batch);
    }
  }
  return true;
}

// The path and descriptor must still name this regular file. Additional
// unconfirmed tail bytes are permitted, including incomplete frames.
bool growing(const struct stat& prior,const struct stat& next) {
  return S_ISREG(next.st_mode) && prior.st_dev==next.st_dev && prior.st_ino==next.st_ino &&
      next.st_size>=prior.st_size;
}
} // namespace

bool read_archive_range_v1(const std::filesystem::path& path,const ReplaySealV1& seal,
    std::size_t width,const ArchiveReadV1& read,ArchiveDiagnosticV1& diagnostic,U preceding) {
  const auto& cut=seal.cut;
  const auto& file=seal.file;
  if (HotPathIoScopeV1::active() || !width || width>max_words || !cut.attempted ||
      cut.scope!=seal.manifest.scope || cut.first_loss || file.length!=file.file_size)
    return false;
  const auto size=fixed+width*8;
  if (preceding>=cut.attempted || file.length%size || file.length/size!=cut.attempted-preceding) return false;
  const auto observed=verified_file_cut_v1(path);
  if (!observed || observed->device!=file.device || observed->inode!=file.inode ||
      observed->length>file.length) return false;
  // With a different checksum or shorter cut, inspect only the physical
  // frames. Never invoke a domain codec or accept rows from such a file.
  const bool sealed=*observed==file;
  File input{::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
  if (!input.matches(*observed)) return false;
  JournalCrc32V1 consumed;
  ReplayDifferenceV1 first;
  const auto complete=observed->length/size;
  if (!read_frames(input,seal.manifest,width,{0,preceding,complete,false},
                   read,first,sealed ? &consumed : nullptr)) return false;
  if (!input.matches(*observed) || verified_file_cut_v1(path)!=observed) return false;
  if (!first && complete<cut.attempted-preceding) {
    diagnostic.missing=ArchiveDiagnosticV1::Range{preceding+complete+1,cut.attempted};
    first={preceding+complete+1,"coverage"};
  }
  diagnostic.first=first;
  return sealed && !first && consumed.value()==file.crc32;
}

bool read_confirmed_range_v1(const std::filesystem::path& path,ReplayManifestV1 manifest,
    std::size_t width,U after,U end,const ArchiveReadV1& read,ArchiveDiagnosticV1& diagnostic,
    JournalCrc32V1& cumulative,VerifiedFileCutV1& prefix) {
  if (HotPathIoScopeV1::active() || !width || width>max_words || after>=end ||
      path.empty() || path.native().find('\0')!=std::string::npos) return false;
  const U size=fixed+width*8;
  if (end>U(std::numeric_limits<off_t>::max())/size ||
      (!after && prefix!=VerifiedFileCutV1{}) || prefix.length!=after*size ||
      prefix.length>prefix.file_size || cumulative.value()!=prefix.crc32) return false;
  struct stat named{},before{},last{};
  if (::lstat(path.c_str(),&named) || !S_ISREG(named.st_mode) || named.st_size<0 ||
      (after && (U(named.st_dev)!=prefix.device || U(named.st_ino)!=prefix.inode ||
                 U(named.st_size)<prefix.file_size))) return false;
  File input{::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY)};
  if (input.fd<0 || ::fstat(input.fd,&before) || !growing(named,before)) return false;
  if (U(before.st_size)<end*size) {
    const auto missing=U(before.st_size)/size+1;
    diagnostic.missing=ArchiveDiagnosticV1::Range{missing,end};
    diagnostic.first={missing,"coverage"};
    return false;
  }
  auto next=cumulative;
  const U start=after ? after-1 : 0;
  if (!read_frames(input,manifest,width,{start,start,end-start,after!=0},read,
                   diagnostic.first,&next) || diagnostic.first) return false;
  if (::fstat(input.fd,&last) || !growing(before,last) ||
      ::lstat(path.c_str(),&named) || !growing(last,named)) return false;
  prefix={U(last.st_dev),U(last.st_ino),end*size,next.value(),U(named.st_size)};
  cumulative=next;
  return true;
}

ArchiveResultV1 write_archive_v1(const std::filesystem::path& path,ReplayManifestV1 m,
    std::size_t width,const ArchiveNextV1& next,JournalCommitIoV1 io) {
  ArchiveDiagnosticV1 ignored;
  return write_archive_v1(path,m,width,next,io,ignored);
}

bool read_archive_v1(const std::filesystem::path& path,const ReplaySealV1& seal,
    std::size_t width,const ArchiveReadV1& read) {
  ArchiveDiagnosticV1 ignored;
  return read_archive_v1(path,seal,width,read,ignored);
}

} // namespace gtrader::runtime::detail
