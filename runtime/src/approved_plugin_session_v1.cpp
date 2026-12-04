#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>
#include <gtrader/runtime/plugin_operator_owned_path_v1.hpp>
#include <gtrader/runtime/plugin_operator_deployment_v1.hpp>

#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.native().find('\0')==std::string::npos;
}

bool matches_artifact(const std::filesystem::path& path,
    const std::array<std::uint8_t,32>& expected,bool executable) noexcept {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat opened{},named{};
  std::array<std::uint8_t,32> observed{};
  const bool matches=::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 && S_ISREG(opened.st_mode) &&
      S_ISREG(named.st_mode) && opened.st_dev==named.st_dev &&
      opened.st_ino==named.st_ino &&
      (opened.st_uid==::geteuid() || opened.st_uid==0) &&
      (opened.st_mode&022)==0 &&
      (!executable || (opened.st_mode&S_IXUSR)!=0) &&
      plugin_sha256_fd_v1(fd,observed) && observed==expected;
  ::close(fd);
  return matches;
}
} // namespace

namespace detail {
bool plugin_operator_owned_path_v1(const std::filesystem::path& path) noexcept {
  try {
    if (::geteuid()==0 || ::getuid()!=::geteuid() ||
        path.lexically_normal()!=path) return false;
    std::filesystem::path prefix;
    for (const auto& part : path) {
      if (part=="/") { prefix=part; continue; }
      if (part.empty() || part=="." || part=="..") return false;
      prefix/=part;
      struct stat info{};
      if (::lstat(prefix.c_str(),&info)!=0 || info.st_uid!=0 ||
          (info.st_mode&022)!=0 ||
          (!S_ISDIR(info.st_mode) && prefix!=path) ||
          (prefix==path && !S_ISREG(info.st_mode)) ||
          ::access(prefix.c_str(),W_OK)==0 ||
          (errno!=EACCES && errno!=EPERM && errno!=EROFS)) return false;
    }
    return prefix==path;
  } catch (...) { return false; }
}
} // namespace detail

bool plugin_operator_owned_deployment_path_v1(
    const std::filesystem::path& path) noexcept {
  return detail::plugin_operator_owned_path_v1(path);
}

std::unique_ptr<ApprovedPluginSessionV1> ApprovedPluginSessionV1::load(
    const std::filesystem::path& module,const std::filesystem::path& helper,
    std::span<const std::filesystem::path> approval_paths,
    const PluginApprovalExpectationV1& expected) noexcept {
  if (HotPathIoScopeV1::active()) return {};
  try {
    if (!valid_path(module) || !valid_path(helper)) return {};
    auto tip=DurablePluginApprovalV1::recover(approval_paths,
        expected.scope_digest,expected.capability);
    if (!tip) return {};
    const auto& m=tip->manifest;
    if (m.abi_version!=GTRADER_PLUGIN_ABI_V1 ||
        m.configuration_digest!=expected.configuration_digest ||
        m.input_schema_version!=expected.input_schema_version ||
        m.output_schema_version!=expected.output_schema_version ||
        m.input_bytes!=expected.input_bytes ||
        m.output_bytes!=expected.output_bytes) return {};
    if (!matches_artifact(helper,m.helper_digest,true) ||
        !matches_artifact(module,m.module_digest,false)) return {};
    if (m.stage==PluginRolloutStageV1::PromotionCandidate) {
      if (!detail::plugin_operator_owned_path_v1(helper) ||
          !detail::plugin_operator_owned_path_v1(module)) return {};
      for (const auto& path : approval_paths)
        if (!detail::plugin_operator_owned_path_v1(path)) return {};
    }
    return std::unique_ptr<ApprovedPluginSessionV1>(
        new ApprovedPluginSessionV1(module,helper,
            {approval_paths.begin(),approval_paths.end()},std::move(*tip)));
  } catch (...) { return {}; }
}

std::optional<std::vector<std::uint8_t>> ApprovedPluginSessionV1::evaluate(
    std::uint64_t source_sequence,std::span<const std::uint8_t> input,
    std::chrono::milliseconds timeout) noexcept {
  auto evidence=evaluate_with_evidence(source_sequence,input,timeout);
  if (!evidence) return {};
  return std::move(evidence->payload);
}

std::optional<ApprovedPluginEvaluationV1>
ApprovedPluginSessionV1::evaluate_with_evidence(
    std::uint64_t source_sequence,std::span<const std::uint8_t> input,
    std::chrono::milliseconds timeout) noexcept {
  if (HotPathIoScopeV1::active() ||
      !plugin_rollout_selects_v1(tip_.manifest,source_sequence) ||
      input.size()!=tip_.manifest.input_bytes) return {};
  const auto check=[&] {
    if (tip_.manifest.stage==PluginRolloutStageV1::PromotionCandidate) {
      if (!detail::plugin_operator_owned_path_v1(helper_) ||
          !detail::plugin_operator_owned_path_v1(module_)) return false;
      for (const auto& path : approval_paths_)
        if (!detail::plugin_operator_owned_path_v1(path)) return false;
    }
    return DurablePluginApprovalV1::recover(approval_paths_,
        tip_.manifest.scope_digest,tip_.manifest.capability)==
        std::optional<PluginApprovalTipV1>(tip_);
  };
  if (!check()) return {};
  const auto result=process_.run_pinned(helper_.c_str(),module_.c_str(),
      tip_.manifest.capability,tip_.manifest.helper_digest,
      tip_.manifest.module_digest,input,tip_.manifest.output_bytes,timeout);
  if (!result || !check()) return {};
  return ApprovedPluginEvaluationV1{tip_,source_sequence,std::move(*result)};
}

} // namespace gtrader::runtime
