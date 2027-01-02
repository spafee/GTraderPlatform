#pragma once

#include <gtrader/runtime/async_archive_worker_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/owner_replay_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <functional>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

namespace gtrader::runtime {

inline constexpr std::size_t owner_frame_header_and_trailer_v1=10+23*8+8;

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

// Inspect after the worker joins. Positions are one-based owner ordinals,
// ranges are inclusive. None of these observations authorizes partial replay.
struct ArchiveDiagnosticV1 {
  struct Range { std::uint64_t first,last; };
  // Last successful write + sync, including batches later rejected by the
  // cold check. A reader cannot attest to writes and leaves this at zero.
  std::uint64_t confirmed_through{};
  // First violation identified by the failing check. A failed sync or
  // whole-file checksum alone cannot identify a particular record.
  ReplayDifferenceV1 first{};
  // Only the batch whose commit outcome is unknown. Later records may
  // still be queued, and the owner need not have stopped yet.
  std::optional<Range> uncertain{};
  // Known absent or incomplete suffix from a final cut or independent seal.
  std::optional<Range> missing{};
};

// Compare independent observations from the same owner turn. These are
// evidence bounds, not a seal. File length cannot upgrade an uncertain row.
struct ArchiveExposureV1 {
  using Range=ArchiveDiagnosticV1::Range;
  std::uint64_t confirmed{},verified{};
  std::optional<Range> uncertain,queued,rejected;
  [[nodiscard]] static std::optional<ArchiveExposureV1> observe(
      ReplayCutV1 cut,AsyncArchiveWorkerV1::Progress writer,std::uint64_t pending) noexcept {
    using State=AsyncArchiveWorkerV1::State;
    if (!cut.scope.valid() || cut.first_loss>cut.attempted) return {};
    const auto accepted=cut.first_loss ? cut.first_loss-1 : cut.attempted;
    if (pending>accepted || writer.confirmed>accepted-pending ||
        (writer.state==State::Starting && writer.confirmed) ||
        (writer.state==State::Drained ?
          (writer.verified!=writer.confirmed || writer.confirmed!=cut.attempted) :
          writer.verified!=0)) return {};
    ArchiveExposureV1 result{writer.confirmed,writer.verified,{},{},{}};
    const auto taken=accepted-pending;
    if (writer.confirmed<taken) result.uncertain=Range{writer.confirmed+1,taken};
    if (pending) result.queued=Range{taken+1,accepted};
    if (cut.first_loss) result.rejected=Range{cut.first_loss,cut.attempted};
    return result;
  }
};

// Upper bounds only. An empty producer always triggers a short commit.
// A failed commit leaves the entire submitted range uncertain.
// Snapshot requires a fixed, already published prefix. The recorder's
// producer must have signalled its final stop before the worker binds.
enum class ArchiveBatchV1 : unsigned { Standard=64, Burst=512, Snapshot=8192 };

enum class ArchiveIdleV1 { Immediate, Coalesce };

namespace detail {
// Budget from the empty poll, including the commit it triggers. The next
// poll can drain a complete live batch immediately, even before expiry.
constexpr std::chrono::steady_clock::duration archive_wait_v1(
    std::chrono::steady_clock::duration elapsed,std::uint64_t pending,bool closing) noexcept {
  constexpr auto window=std::chrono::milliseconds{2};
  if (closing || pending>=static_cast<unsigned>(ArchiveBatchV1::Standard) ||
      elapsed>=window) return {};
  return window-elapsed;
}

struct ArchiveRowV1 {
  EventEnvelopeV1 event{};
  std::uint64_t ordinal{},source_ns{},owner_ns{};
  std::vector<std::uint64_t> payload;
};
enum class ArchivePollV1 { Row,Empty,Finished,Invalid };
using ArchiveNextV1=std::function<ArchivePollV1(ArchiveRowV1&,ReplayCutV1&)>;
using ArchiveReadV1=std::function<bool(const ArchiveRowV1&)>;
// Retain the two symbols referenced by previously compiled SDK templates.
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1);
bool read_archive_v1(const std::filesystem::path&,const ReplaySealV1&,
    std::size_t,const ArchiveReadV1&);
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1,ArchiveDiagnosticV1&);
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1,ArchiveDiagnosticV1&,AsyncArchiveWorkerV1*);
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1,ArchiveDiagnosticV1&,AsyncArchiveWorkerV1*,ArchiveBatchV1);
// A cold snapshot's known row count sizes scratch only. The actual producer
// and final cut still determine every byte, commit boundary and confirmation.
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1,ArchiveDiagnosticV1&,AsyncArchiveWorkerV1*,
    ArchiveBatchV1,std::uint64_t snapshot_rows);
// A retiring local writer can drain an immutable tail in bounded bursts.
// The live batch and all earlier SDK overloads retain their original limits.
// TimedLocalPrimary is for the internal timer around the default file write only.
// Divide the existing burst allowance equally between concurrent writers.
inline constexpr unsigned local_drain_rows_v1=static_cast<unsigned>(ArchiveBatchV1::Burst)/2;
enum class ArchiveDrainV1 { Fixed, LocalReplica, TimedLocalPrimary };
ArchiveResultV1 write_archive_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,const ArchiveNextV1&,JournalCommitIoV1,ArchiveDiagnosticV1&,AsyncArchiveWorkerV1*,
    ArchiveBatchV1,std::uint64_t snapshot_rows,ArchiveDrainV1);
bool read_archive_v1(const std::filesystem::path&,const ReplaySealV1&,
    std::size_t,const ArchiveReadV1&,ArchiveDiagnosticV1&);
bool read_archive_range_v1(const std::filesystem::path&,const ReplaySealV1&,
    std::size_t,const ArchiveReadV1&,ArchiveDiagnosticV1&,std::uint64_t preceding);
bool read_confirmed_range_v1(const std::filesystem::path&,ReplayManifestV1,
    std::size_t,std::uint64_t after,std::uint64_t end,const ArchiveReadV1&,
    ArchiveDiagnosticV1&,JournalCrc32V1&,VerifiedFileCutV1&);

template<class Input,class Observation,class Codec,class Stage,class Scan>
bool scan_ordinal_rows_v1(ReplayManifestV1 requested,Codec& codec,Stage& stage,
    ArchiveDiagnosticV1& diagnostic,std::uint64_t boundary,Scan scan) noexcept {
  std::uint64_t last=0;
  ReplayDifferenceV1 problem{};
  try {
    const bool ok=scan([&](const ArchiveRowV1& r) {
      const auto& e=r.event;
      const auto reject=[&](std::string_view name) { problem={r.ordinal,name};return false; };
      if (!e.valid() || e.tenant_id!=requested.scope.tenant ||
          e.partition_key!=requested.scope.partition) return reject("envelope");
      if (e.event_id!=r.ordinal || e.producer_sequence!=r.ordinal) return reject("identity");
      if (r.owner_ns<last) return reject("owner_ns");
      last=r.owner_ns;
      // A growing file supplies the preceding frame only to check the join.
      if (r.ordinal==boundary) return true;
      OwnerRecordV1<Input,Observation> row{requested.scope,e,r.ordinal,r.source_ns,r.owner_ns,{},{}};
      if (!codec.decode(r.payload,row.input,row.expected) ||
          !std::ranges::equal(codec.encode(row.input,row.expected),r.payload)) return reject("payload");
      if constexpr (requires {row.input.matches_source(e,r.source_ns);})
        if (!row.input.matches_source(e,r.source_ns)) return reject("source");
      return stage(std::as_const(row)) || reject("transition");
    });
    if (problem) diagnostic.first=problem;
    return ok;
  } catch (...) { return false; }
}
} // namespace detail

// A stronger contract for logs that assign one new identity and source
// slot per delivery. The one-based physical ordinal proves both globally,
// including across batch boundaries. Use the indexed loader for redeliveries.
// Stage into an isolated candidate only. A false return discards that entire
// candidate, even when the final stability check failed after the last row.
// For an independently pinned suffix, seal.file identifies the suffix alone,
// cut.attempted is still the original absolute end, and preceding must come
// from the independently verified checkpoint, never the first readable row.
template<class Input,class Observation,class Codec,class Stage>
[[nodiscard]] bool scan_ordinal_archive_v1(const std::filesystem::path& path,
    ReplayManifestV1 requested,const ReplaySealV1& seal,Codec codec,
    std::uint64_t max_records,Stage&& stage,ArchiveDiagnosticV1& diagnostic,
    std::uint64_t preceding=0) noexcept {
  diagnostic={};
  if (HotPathIoScopeV1::active() || !requested.valid() || requested!=seal.manifest ||
      requested.domain!=Codec::domain || requested.schema!=Codec::schema ||
      seal.cut.attempted>max_records) return false;
  return detail::scan_ordinal_rows_v1<Input,Observation>(requested,codec,stage,diagnostic,0,
      [&](const detail::ArchiveReadV1& read) {
        return detail::read_archive_range_v1(path,seal,Codec::width,read,diagnostic,preceding);
      });
}

// Speculative, cold scan of an append-only stream. The caller independently
// confirms end before entry. Stage only (after,end] into private state and
// discard it on failure. On the first call both accumulators must be empty.
// A prefix describes bytes consumed so far, not a seal. Bind the accumulated
// checksum, identity and extent to a trusted final seal before any recovery.
template<class Input,class Observation,class Codec,class Stage>
[[nodiscard]] bool scan_confirmed_ordinal_range_v1(const std::filesystem::path& path,
    ReplayManifestV1 requested,Codec codec,std::uint64_t max_records,
    std::uint64_t after,std::uint64_t end,Stage&& stage,ArchiveDiagnosticV1& diagnostic,
    JournalCrc32V1& cumulative,VerifiedFileCutV1& prefix) noexcept {
  diagnostic={};
  if (HotPathIoScopeV1::active() || !requested.valid() || requested.domain!=Codec::domain ||
      requested.schema!=Codec::schema || after>=end || end>max_records) return false;
  return detail::scan_ordinal_rows_v1<Input,Observation>(requested,codec,stage,diagnostic,after,
      [&](const detail::ArchiveReadV1& read) {
        return detail::read_confirmed_range_v1(path,requested,Codec::width,after,end,
                                               read,diagnostic,cumulative,prefix);
      });
}

// The seal must come from the independent completed run. Never infer the
// end of an archive from the last readable frame. No partial rows escape.
template<class Input,class Observation,class Codec>
[[nodiscard]] std::optional<std::vector<OwnerRecordV1<Input,Observation>>>
load_owner_archive_v1(const std::filesystem::path& path,ReplayManifestV1 requested,
    const ReplaySealV1& seal,Codec&& codec,ArchiveDiagnosticV1& diagnostic) noexcept {
  using Layout=std::remove_cvref_t<Codec>;
  diagnostic={};
  if (HotPathIoScopeV1::active() || !requested.valid() || requested!=seal.manifest ||
      requested.domain!=Layout::domain || requested.schema!=Layout::schema) return {};
  try {
    std::vector<OwnerRecordV1<Input,Observation>> rows;
    if (!detail::read_archive_v1(path,seal,Layout::width,[&](const detail::ArchiveRowV1& r) {
      auto& out=rows.emplace_back();
      out.scope=requested.scope;
      out.event=r.event;
      out.ordinal=r.ordinal;
      out.source_ns=r.source_ns;
      out.owner_ns=r.owner_ns;
      if (!codec.decode(r.payload,out.input,out.expected)) return false;
      return std::ranges::equal(codec.encode(out.input,out.expected),r.payload);
    },diagnostic)) return {};
    OwnerReplayV1<Input,Observation> check(requested.scope,seal.cut,rows);
    diagnostic.first=check.difference();
    if (diagnostic.first) return {};
    return rows;
  } catch (...) { return {}; }
}

template<class Input,class Observation,class Codec>
[[nodiscard]] std::optional<std::vector<OwnerRecordV1<Input,Observation>>>
load_owner_archive_v1(const std::filesystem::path& path,ReplayManifestV1 requested,
    const ReplaySealV1& seal,Codec codec) noexcept {
  ArchiveDiagnosticV1 ignored;
  return load_owner_archive_v1<Input,Observation>(path,requested,seal,codec,ignored);
}

// Run on a dedicated worker. The owner release-stores true to stopped
// exactly once after its last call to record(). Stop and join before
// destroying the recorder. No archive ACK is needed on the owner thread.
// A codec owns the canonical fixed-width word layout for its domain/schema.
// No padding, pointer, native enum representation or borrowed data is stored.
template<class Input,class Observation,class Codec>
[[nodiscard]] ArchiveResultV1 archive_owner_v1(const std::filesystem::path& path,
    ReplayManifestV1 manifest,OwnerRecorderV1<Input,Observation>& recorder,
    const std::atomic<bool>& stopped,Codec&& codec,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* progress,ArchiveBatchV1 batch,
    ArchiveIdleV1 idle) noexcept {
  using Layout=std::remove_cvref_t<Codec>;
  using Poll=detail::ArchivePollV1;
  diagnostic={};
  if (HotPathIoScopeV1::active() || recorder.on_owner_thread())
    return {ArchiveStatusV1::Forbidden};
  // A rejected batch policy must leave the single consumer slot unclaimed.
  if (batch==ArchiveBatchV1::Snapshot) {
    if (!stopped.load(std::memory_order_acquire)) return {};
  } else if (batch!=ArchiveBatchV1::Standard && batch!=ArchiveBatchV1::Burst) return {};
  if (manifest.domain!=Layout::domain || manifest.schema!=Layout::schema ||
      !manifest.valid() || manifest.scope!=recorder.scope() || !recorder.bind_archive()) return {};
  try {
    using Clock=std::chrono::steady_clock;
    std::optional<Clock::time_point> idle_since;
    auto result=detail::write_archive_v1(path,manifest,Layout::width,
        [&](detail::ArchiveRowV1& out,ReplayCutV1& cut) {
          // An Empty poll flushes any partial batch first. Only the next
          // poll may coalesce sparse arrivals, never a full batch or backlog.
          if (idle_since) {
            const auto queued=recorder.pending();
            const auto delay=detail::archive_wait_v1(Clock::now()-*idle_since,queued,
                                                      stopped.load(std::memory_order_acquire));
            if (delay>Clock::duration::zero()) std::this_thread::sleep_for(delay);
            idle_since.reset();
          }
          // Observe stop BEFORE checking for empty to include the last publish.
          const bool done=stopped.load(std::memory_order_acquire);
          const auto taken=recorder.take();
          if (taken.status==QueueStatusV1::Empty) {
            if (!done) {
              if (idle==ArchiveIdleV1::Coalesce && batch==ArchiveBatchV1::Burst)
                idle_since=Clock::now();
              return Poll::Empty;
            }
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
          const auto checked=[&](auto& words) {
            Input input{};
            Observation expected{};
            return words.size()==Layout::width && codec.decode(words,input,expected) &&
                   input==r.input && expected==r.expected;
          };
          // Opt-in codecs overwrite the writer's entire reusable row.
          // Existing codecs keep their original return type and decode path.
          if constexpr (requires(std::span<std::uint64_t,Layout::width> words) {
            { codec.encode_into(words,r.input,r.expected) } -> std::same_as<void>;
          }) {
            out.payload.resize(Layout::width);
            std::span<std::uint64_t,Layout::width> words(out.payload);
            codec.encode_into(words,r.input,r.expected);
            if (checked(words)) return Poll::Row;
          } else {
            auto words=codec.encode(r.input,r.expected);
            if (checked(words)) {
              out.payload.assign(words.begin(),words.end());
              return Poll::Row;
            }
          }
          diagnostic.first={r.ordinal,"payload"};
          return Poll::Invalid;
        },io,diagnostic,progress,batch,
        batch==ArchiveBatchV1::Snapshot ? recorder.cut().attempted : 0);
    // After quiescence, validate the complete cold stream, including
    // duplicate identities and source slots, before releasing any seal.
    ArchiveDiagnosticV1 cold;
    const auto valid=[&] {
      if constexpr (requires {requires Layout::ordinal_envelope;}) {
        return scan_ordinal_archive_v1<Input,Observation>(path,manifest,*result.seal,
            Layout(codec),UINT64_MAX,[](const auto&){return true;},cold);
      } else {
        return bool(load_owner_archive_v1<Input,Observation>(
            path,manifest,*result.seal,Layout(codec),cold));
      }
    };
    if (result.seal && !valid()) {
      diagnostic.first=cold.first;
      diagnostic.missing=cold.missing;
      return {};
    }
    return result;
  } catch (...) { return {ArchiveStatusV1::Unknown}; }
}

// Preserve the original batch callback type for SDK consumers.
template<class Input,class Observation,class Codec>
[[nodiscard]] ArchiveResultV1 archive_owner_v1(const std::filesystem::path& path,
    ReplayManifestV1 manifest,OwnerRecorderV1<Input,Observation>& recorder,
    const std::atomic<bool>& stopped,Codec&& codec,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* progress,ArchiveBatchV1 batch) noexcept {
  return archive_owner_v1(path,manifest,recorder,stopped,std::forward<Codec>(codec),
                          io,diagnostic,progress,batch,ArchiveIdleV1::Immediate);
}

template<class Input,class Observation,class Codec>
[[nodiscard]] ArchiveResultV1 archive_owner_v1(const std::filesystem::path& path,
    ReplayManifestV1 manifest,OwnerRecorderV1<Input,Observation>& recorder,
    const std::atomic<bool>& stopped,Codec&& codec,JournalCommitIoV1 io,
    ArchiveDiagnosticV1& diagnostic,AsyncArchiveWorkerV1* progress=nullptr) noexcept {
  return archive_owner_v1(path,manifest,recorder,stopped,std::forward<Codec>(codec),
                          io,diagnostic,progress,ArchiveBatchV1::Standard);
}

template<class Input,class Observation,class Codec>
[[nodiscard]] ArchiveResultV1 archive_owner_v1(const std::filesystem::path& path,
    ReplayManifestV1 manifest,OwnerRecorderV1<Input,Observation>& recorder,
    const std::atomic<bool>& stopped,Codec codec,JournalCommitIoV1 io={}) noexcept {
  ArchiveDiagnosticV1 ignored;
  return archive_owner_v1(path,manifest,recorder,stopped,codec,io,ignored);
}

} // namespace gtrader::runtime
