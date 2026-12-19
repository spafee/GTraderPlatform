#pragma once

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/owner_replay_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#include <array>
#include <functional>
#include <optional>

namespace gtrader::runtime {

struct ReplaySealV1 {
  ReplayManifestV1 manifest;
  ReplayCutV1 cut;
  VerifiedFileCutV1 file;
};

enum class ArchiveStatusV1 {
  Invalid,Forbidden,Unavailable,Loss,Unknown,Sealed
};
struct ArchiveResultV1 {
  ArchiveStatusV1 status{};
  std::optional<ReplaySealV1> seal{};
};

namespace detail {
struct ArchiveRowV1 {
  EventEnvelopeV1 event{};
  std::uint64_t ordinal{},source_ns{},owner_ns{};
  std::vector<std::uint64_t> payload;
};
enum class ArchivePollV1 { Row,Empty,Finished,Invalid };
using ArchiveNextV1=std::function<ArchivePollV1(ArchiveRowV1&,ReplayCutV1&)>;
using ArchiveReadV1=std::function<bool(const ArchiveRowV1&)>;
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1);
bool read_archive_v1(const std::filesystem::path&,const ReplaySealV1&,
    std::size_t,const ArchiveReadV1&);
} // namespace detail

// The seal must come from the independent completed run. Never infer the
// end of an archive from the last readable frame. No partial rows escape.
template<class Input,class Observation,class Codec>
[[nodiscard]] std::optional<std::vector<OwnerRecordV1<Input,Observation>>>
load_owner_archive_v1(const std::filesystem::path& path,ReplayManifestV1 requested,
    const ReplaySealV1& seal,Codec codec) noexcept {
  if (HotPathIoScopeV1::active() || !requested.valid() || requested!=seal.manifest ||
      requested.domain!=Codec::domain || requested.schema!=Codec::schema) return {};
  try {
    std::vector<OwnerRecordV1<Input,Observation>> rows;
    if (!detail::read_archive_v1(path,seal,Codec::width,[&](const detail::ArchiveRowV1& r) {
      auto& out=rows.emplace_back();
      out.scope=requested.scope;
      out.event=r.event;
      out.ordinal=r.ordinal;
      out.source_ns=r.source_ns;
      out.owner_ns=r.owner_ns;
      if (!codec.decode(r.payload,out.input,out.expected)) return false;
      return std::ranges::equal(codec.encode(out.input,out.expected),r.payload);
    })) return {};
    OwnerReplayV1<Input,Observation> check(requested.scope,seal.cut,rows);
    if (check.difference()) return {};
    return rows;
  } catch (...) { return {}; }
}

// Run on a dedicated worker. The owner release-stores true to stopped
// exactly once after its last call to record(). Stop and join before
// destroying the recorder. No archive ACK is needed on the owner thread.
// A codec owns the canonical fixed-width word layout for its domain/schema.
// No padding, pointer, native enum representation or borrowed data is stored.
template<class Input,class Observation,class Codec>
[[nodiscard]] ArchiveResultV1 archive_owner_v1(const std::filesystem::path& path,
    ReplayManifestV1 manifest,OwnerRecorderV1<Input,Observation>& recorder,
    const std::atomic<bool>& stopped,Codec codec,JournalCommitIoV1 io={}) noexcept {
  using Poll=detail::ArchivePollV1;
  if (HotPathIoScopeV1::active() || recorder.on_owner_thread())
    return {ArchiveStatusV1::Forbidden};
  if (manifest.domain!=Codec::domain || manifest.schema!=Codec::schema ||
      !manifest.valid() || !recorder.bind_archive()) return {};
  try {
    auto result=detail::write_archive_v1(path,manifest,Codec::width,
        [&](detail::ArchiveRowV1& out,ReplayCutV1& cut) {
          // Observe stop BEFORE checking for empty to include the last publish.
          const bool done=stopped.load(std::memory_order_acquire);
          const auto taken=recorder.take();
          if (taken.status==QueueStatusV1::Empty) {
            if (!done) return Poll::Empty;
            cut=recorder.cut();
            return Poll::Finished;
          }
          if (!taken.value) return Poll::Invalid;
          const auto& r=*taken.value;
          if (r.version!=1 || r.scope!=manifest.scope) return Poll::Invalid;
          out.event=r.event;
          out.ordinal=r.ordinal;
          out.source_ns=r.source_ns;
          out.owner_ns=r.owner_ns;
          auto words=codec.encode(r.input,r.expected);
          Input input{};
          Observation expected{};
          if (words.size()!=Codec::width || !codec.decode(words,input,expected) ||
              !(input==r.input) || !(expected==r.expected)) return Poll::Invalid;
          out.payload.assign(words.begin(),words.end());
          return Poll::Row;
        },io);
    // After quiescence, validate the complete cold stream, including
    // duplicate identities and source slots, before releasing any seal.
    if (result.seal && !load_owner_archive_v1<Input,Observation>(
            path,manifest,*result.seal,codec)) return {};
    return result;
  } catch (...) { return {ArchiveStatusV1::Unknown}; }
}

} // namespace gtrader::runtime
