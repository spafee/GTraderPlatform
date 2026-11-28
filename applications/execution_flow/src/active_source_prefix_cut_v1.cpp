#include <gtrader/execution_flow/active_source_prefix_cut_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {

bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return a.tenant_id==b.tenant_id && a.producer_id==b.producer_id &&
         a.partition_key==b.partition_key && a.epoch==b.epoch;
}

const RegisteredIngressSourceV1* registered(
    const DurableIngressSourceRegistry& registry,
    const SourceRegistryCutV1& registry_cut,
    const execution::ExecutionIngressJournal& ingress) {
  if (!registry.healthy() ||
      !registry.verify_cut(registry_cut,SourceCutMatchMode::Exact) ||
      !ingress.healthy() || !ingress.path_identity_matches())
    return nullptr;
  const auto identity=ingress.file_identity();
  if (!identity) return nullptr;
  const auto& sources=registry_cut.sources;
  const auto found=std::find_if(sources.begin(),sources.end(),
      [&](const RegisteredIngressSourceV1& source) {
        return same_stream(source.stream,ingress.stream()) &&
               source.path==ingress.path() &&
               source.device==identity->device &&
               source.inode==identity->inode;
      });
  return found==sources.end() ? nullptr : &*found;
}

bool same_stat(const struct stat& a,const struct stat& b) {
#ifdef __APPLE__
  const auto& am=a.st_mtimespec;
  const auto& bm=b.st_mtimespec;
  const auto& ac=a.st_ctimespec;
  const auto& bc=b.st_ctimespec;
#else
  const auto& am=a.st_mtim;
  const auto& bm=b.st_mtim;
  const auto& ac=a.st_ctim;
  const auto& bc=b.st_ctim;
#endif
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
         a.st_size==b.st_size &&
         am.tv_sec==bm.tv_sec && am.tv_nsec==bm.tv_nsec &&
         ac.tv_sec==bc.tv_sec && ac.tv_nsec==bc.tv_nsec;
}

std::optional<std::uint32_t> prefix_crc(
    const ActiveSourcePrefixCutV1& cut) {
  if (!cut.path.is_absolute() ||
      cut.byte_size>static_cast<std::uint64_t>(LLONG_MAX))
    return std::nullopt;
  const int fd=::open(cut.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{},named{};
  bool okay=::fstat(fd,&before)==0 && S_ISREG(before.st_mode) &&
      static_cast<std::uint64_t>(before.st_dev)==cut.device &&
      static_cast<std::uint64_t>(before.st_ino)==cut.inode &&
      before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_size)>=cut.byte_size;
  std::uint32_t crc=0xffffffffU;
  std::array<std::uint8_t,4096> buffer{};
  std::uint64_t offset{};
  while (okay && offset<cut.byte_size) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),cut.byte_size-offset));
    const auto read=::pread(fd,buffer.data(),count,
                            static_cast<off_t>(offset));
    if (read<0 && errno==EINTR) continue;
    if (read<=0) { okay=false; break; }
    for (ssize_t i=0;i<read;++i) {
      crc^=buffer[static_cast<std::size_t>(i)];
      for (int bit=0;bit<8;++bit) {
        const auto mask=0U-(crc&1U);
        crc=(crc>>1U)^(0xedb88320U&mask);
      }
    }
    offset+=static_cast<std::uint64_t>(read);
  }
  okay=okay && ::fstat(fd,&after)==0 && same_stat(before,after) &&
      ::lstat(cut.path.c_str(),&named)==0 && S_ISREG(named.st_mode) &&
      named.st_dev==after.st_dev && named.st_ino==after.st_ino;
  ::close(fd);
  if (!okay) return std::nullopt;
  return ~crc;
}

} // namespace

std::optional<ActiveSourcePrefixCutV1> capture_active_source_prefix_v1(
    const DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& ingress) {
  const auto registry_cut=registry.capture_cut();
  if (!registry_cut) return std::nullopt;
  const auto* source=registered(registry,*registry_cut,ingress);
  if (!source) return std::nullopt;
  const auto boundary=ingress.validated_complete_prefix_cut();
  const auto empty=ingress.last_durable_sequence()==0 &&
                   ingress.last_classified_sequence()==0 &&
                   ingress.validated_wal_cut()==
                       std::optional(std::pair<std::uint64_t,
                                               std::uint32_t>{0,0});
  if (!boundary && !empty) return std::nullopt;
  ActiveSourcePrefixCutV1 cut{
      source->stream,source->path,source->device,source->inode,
      boundary ? boundary->byte_size : 0,
      boundary ? boundary->crc32 : 0,
      boundary ? boundary->sequence : 0};
  const auto actual=prefix_crc(cut);
  const auto after=ingress.validated_complete_prefix_cut();
  return actual && *actual==cut.crc32 &&
         registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) &&
         (empty ? ingress.validated_wal_cut()==
                      std::optional(std::pair<std::uint64_t,
                                              std::uint32_t>{0,0}) :
                  after && after->sequence==boundary->sequence &&
                  after->byte_size==boundary->byte_size &&
                  after->crc32==boundary->crc32)
      ? std::optional<ActiveSourcePrefixCutV1>(std::move(cut))
      : std::nullopt;
}

bool verify_active_source_prefix_v1(
    const DurableIngressSourceRegistry& registry,
    const ActiveSourcePrefixCutV1& cut,
    const execution::ExecutionIngressJournal& ingress) {
  const auto registry_cut=registry.capture_cut();
  if (!registry_cut) return false;
  const auto* source=registered(registry,*registry_cut,ingress);
  if (!source || !same_stream(cut.stream,source->stream) ||
      cut.path!=source->path || cut.device!=source->device ||
      cut.inode!=source->inode ||
      (cut.classified_sequence==0 ?
          cut.byte_size!=0 || cut.crc32!=0 ||
          !ingress.validated_wal_cut() :
          !ingress.validates_complete_prefix_cut(
              {cut.classified_sequence,cut.byte_size,cut.crc32})))
    return false;
  const auto actual=prefix_crc(cut);
  return actual && *actual==cut.crc32 &&
         registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) &&
         (cut.classified_sequence==0 ?
              ingress.validated_wal_cut().has_value() :
              ingress.validates_complete_prefix_cut(
                  {cut.classified_sequence,cut.byte_size,cut.crc32}));
}

} // namespace gtrader::execution_flow
