#include <gtrader/runtime/durable_plugin_approval_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>
#include <gtrader/runtime/plugin_operator_owned_path_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::runtime {
namespace {
using Bytes=std::vector<std::uint8_t>;
class Descriptor {
  int fd_{-1};
public:
  explicit Descriptor(int fd) noexcept :fd_(fd) {}
  ~Descriptor() { if (fd_>=0) ::close(fd_); }
  Descriptor(const Descriptor&)=delete;
  Descriptor& operator=(const Descriptor&)=delete;
  [[nodiscard]] int get() const noexcept { return fd_; }
};
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.native().find('\0')==std::string::npos;
}
bool same_file(int fd,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 && S_ISREG(opened.st_mode) &&
      S_ISREG(named.st_mode) && opened.st_dev==named.st_dev &&
      opened.st_ino==named.st_ino &&
      (opened.st_uid==::geteuid() || opened.st_uid==0) &&
      (opened.st_mode&0222)==0 &&
      opened.st_size==static_cast<off_t>(kPluginApprovalRecordSizeV1);
}
bool sync_parent(const std::filesystem::path& path) {
  const Descriptor directory(::open(path.parent_path().c_str(),
      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  return directory.get()>=0 && ::fsync(directory.get())==0;
}
struct Snapshot {
  std::filesystem::path path;
  Bytes bytes;
  std::array<std::uint8_t,32> digest{};
  std::uint64_t device{},inode{};
};
std::optional<Snapshot> read_file(const std::filesystem::path& path) {
  if (!valid_path(path)) return {};
  const Descriptor fd(::open(path.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  if (!same_file(fd.get(),path)) return {};
  struct stat info{};
  if (::fstat(fd.get(),&info)!=0) return {};
  Snapshot result{path,Bytes(kPluginApprovalRecordSizeV1),{},
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino)};
  if (!journal_read_exact_v1(fd.get(),0,result.bytes.data(),result.bytes.size()) ||
      !plugin_sha256_fd_v1(fd.get(),result.digest) ||
      !same_file(fd.get(),path)) return {};
  Bytes again(result.bytes.size());
  if (!journal_read_exact_v1(fd.get(),0,again.data(),again.size()) ||
      again!=result.bytes || ::fsync(fd.get())!=0 ||
      !sync_parent(path)) return {};
  return result;
}
bool still_current(const Snapshot& snapshot) {
  const Descriptor fd(::open(snapshot.path.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  struct stat info{};
  if (!same_file(fd.get(),snapshot.path) || ::fstat(fd.get(),&info)!=0 ||
      static_cast<std::uint64_t>(info.st_dev)!=snapshot.device ||
      static_cast<std::uint64_t>(info.st_ino)!=snapshot.inode) return false;
  Bytes observed(snapshot.bytes.size());
  return journal_read_exact_v1(fd.get(),0,observed.data(),observed.size()) &&
      observed==snapshot.bytes && same_file(fd.get(),snapshot.path);
}
std::optional<std::vector<PluginApprovalTipV1>> recover_chain(
    std::span<const std::filesystem::path> ordered_paths,
    const std::array<std::uint8_t,32>& expected_scope,
    PluginCapabilityV1 expected_capability) {
  if (HotPathIoScopeV1::active() || ordered_paths.empty() ||
      ordered_paths.size()>4096) return {};
  std::vector<Snapshot> snapshots;
  snapshots.reserve(ordered_paths.size());
  std::vector<PluginApprovalTipV1> history;
  history.reserve(ordered_paths.size());
  std::optional<PluginRolloutManifestV1> previous;
  std::array<std::uint8_t,32> prior_digest{};
  for (const auto& path:ordered_paths) {
    auto snapshot=read_file(path);
    if (!snapshot) return {};
    const auto record=decode_plugin_approval_record_v1(snapshot->bytes);
    if (!record || record->prior_approval_digest!=prior_digest ||
        record->manifest.scope_digest!=expected_scope ||
        !(record->manifest.capability==expected_capability) ||
        !valid_plugin_rollout_next_v1(record->manifest,previous)) return {};
    previous=record->manifest;
    prior_digest=snapshot->digest;
    history.push_back({*previous,prior_digest});
    snapshots.push_back(std::move(*snapshot));
  }
  for (const auto& snapshot:snapshots)
    if (!still_current(snapshot)) return {};
  return history;
}
}

std::optional<PluginApprovalTipV1> DurablePluginApprovalV1::recover(
    std::span<const std::filesystem::path> ordered_paths,
    const std::array<std::uint8_t,32>& expected_scope,
    PluginCapabilityV1 expected_capability) {
  try {
    const auto history=recover_chain(
        ordered_paths,expected_scope,expected_capability);
    return history ? std::optional(history->back()) : std::nullopt;
  } catch (...) { return {}; }
}

std::optional<PluginPromotionSelectionV1>
DurablePluginApprovalV1::select_promotion_history(
    std::span<const std::filesystem::path> ordered_paths,
    const std::array<std::uint8_t,32>& expected_scope,
    PluginCapabilityV1 expected_capability,
    std::uint64_t source_sequence) {
  try {
    if (!source_sequence) return {};
    for (const auto& path:ordered_paths)
      if (!detail::plugin_operator_owned_path_v1(path)) return {};
    const auto history=recover_chain(
        ordered_paths,expected_scope,expected_capability);
    if (!history) return {};
    for (const auto& path:ordered_paths)
      if (!detail::plugin_operator_owned_path_v1(path)) return {};
    for (auto it=history->rbegin();it!=history->rend();++it) {
      if (source_sequence<it->manifest.effective_sequence) continue;
      if (it->manifest.stage!=PluginRolloutStageV1::PromotionCandidate ||
          !plugin_rollout_selects_v1(it->manifest,source_sequence)) return {};
      return PluginPromotionSelectionV1{*it,history->back()};
    }
    return {};
  } catch (...) { return {}; }
}

bool DurablePluginApprovalV1::publish(
    const std::filesystem::path& new_path,
    const PluginApprovalRecordV1& record,
    std::span<const std::filesystem::path> prior_paths) {
  try {
    if (HotPathIoScopeV1::active() || !valid_path(new_path) ||
        prior_paths.size()>=4096 ||
        std::find(prior_paths.begin(),prior_paths.end(),new_path)!=
            prior_paths.end()) return false;
    std::optional<PluginRolloutManifestV1> previous;
    std::array<std::uint8_t,32> prior_digest{};
    if (!prior_paths.empty()) {
      auto tip=recover(prior_paths,record.manifest.scope_digest,
          record.manifest.capability);
      if (!tip) return false;
      previous=tip->manifest;
      prior_digest=tip->approval_digest;
    }
    if (record.prior_approval_digest!=prior_digest ||
        !valid_plugin_rollout_next_v1(record.manifest,previous)) return false;
    const auto bytes=encode_plugin_approval_record_v1(record);
    const Descriptor fd(::open(new_path.c_str(),
        O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
    if (fd.get()<0 ||
        !journal_write_exact_v1(fd.get(),bytes.data(),bytes.size()) ||
        ::fchmod(fd.get(),0400)!=0 || ::fsync(fd.get())!=0 ||
        !sync_parent(new_path) || !same_file(fd.get(),new_path)) return false;
    auto paths=std::vector<std::filesystem::path>(
        prior_paths.begin(),prior_paths.end());
    paths.push_back(new_path);
    const auto tip=recover(paths,record.manifest.scope_digest,
        record.manifest.capability);
    return tip && tip->manifest==record.manifest;
  } catch (...) { return false; }
}

} // namespace gtrader::runtime
