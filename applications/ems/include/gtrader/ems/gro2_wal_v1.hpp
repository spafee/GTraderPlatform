#pragma once

#include <gtrader/ems/gro2_frame_v1.hpp>

#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>

namespace gtrader::ems {

// Bind a private read buffer for the lifetime of one serialized storage
// worker. Construct and destroy on that worker, outside the trading loop.
// Nested scopes must be destroyed in reverse construction order.
// The buffer is scratch only. It never carries proof between observations.
namespace detail { class Gro2HistoryReaderV1; class HistoryVeto; }
class Gro2VerificationWorkspaceV1 final {
public:
  enum class ActiveReads { Serial, Parallel };
  // Per lane. Parallel active reads require four disjoint buffers.
  static constexpr std::size_t capacity=512*Gro2FrameV1{}.size();
  explicit Gro2VerificationWorkspaceV1(bool parallel_history=false);
  Gro2VerificationWorkspaceV1(bool parallel_history,ActiveReads active);
  ~Gro2VerificationWorkspaceV1();
  Gro2VerificationWorkspaceV1(const Gro2VerificationWorkspaceV1&)=delete;
  Gro2VerificationWorkspaceV1& operator=(const Gro2VerificationWorkspaceV1&)=delete;
private:
  std::vector<std::uint8_t> bytes_;
  std::span<std::uint8_t> previous_;
  std::unique_ptr<detail::Gro2HistoryReaderV1> reader_;
  detail::Gro2HistoryReaderV1* previous_reader_;
};

namespace detail {
enum class Gro2QuorumPhaseV1 : std::uint8_t { Observe,Prepare,Commit,Other,Count };
}
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
enum class Gro2RotationPhaseV1 : std::size_t {
  Seal,Release,Recover,Stage,Commit,Bind,Confirm,Count
};
void begin_gro2_rotation_timing_v1() noexcept;
void finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1 phase) noexcept;
struct Gro2QuorumTimingV1 {
  std::uint64_t calls{},ns{};
};
struct Gro2ReadMetricsV1 {
  std::uint64_t pread_calls{},bytes_returned{},archive_bytes_returned{},
      cut_store_bytes_returned{},archive_validation_ns{},archive_hash_ns{},
      cut_store_verify_ns{},archive_compare_bytes{},archive_compare_ns{};
  std::uint64_t manifest_commits{},manifest_precheck_ns{},manifest_encode_write_ns{},
      manifest_fsync_ns{},manifest_postcheck_ns{};
  std::uint64_t witness_checks{},witness_bytes_returned{},witness_syncs{};
  // Child reads are a subset of the two aggregate read counters.
  std::uint64_t process_requests{},process_ipc_bytes{},process_read_bytes{},process_cpu_ns{},quorum_transactions{};
  // Nested elapsed times for completed requests. CPU is a separate measure.
  std::uint64_t process_roundtrip_ns{},process_service_ns{},quorum_ns{};
  // Logical decisions, including retries. These count no physical bytes.
  std::uint64_t plan_misses{},token_misses{},active_ready_reads{},historical_ready_reads{};
  // Scheduled archive payload reads are accounted separately from request I/O.
  std::uint64_t tiered_checks{},audit_runs{},audit_payload_bytes{};
  // Disjoint subdivisions of quorum_ns, including readback after commit.
  std::array<Gro2QuorumTimingV1,static_cast<std::size_t>(
      detail::Gro2QuorumPhaseV1::Count)> quorum_phases{};
  // Disjoint elapsed times within a worker's Rotate RPC, including any
  // nested archive and quorum work. Never add them to those other timers.
  std::array<std::uint64_t,static_cast<std::size_t>(Gro2RotationPhaseV1::Count)> rotation_ns{};
};
struct Gro2WriteMetricsV1 {
  std::uint64_t write_calls{},bytes_written{},durable_syncs{},file_growth_bytes{},
      measurement_errors{};
  std::uint64_t ready_sync_ns{},unknown_sync_ns{};
};
void account_gro2_quorum_transport_v1(detail::Gro2QuorumPhaseV1 phase,std::uint64_t elapsed) noexcept;
// Storage-worker boundaries only. Unlike gro2_read_metrics_v1, this
// observation leaves the enclosing sample enabled.
struct Gro2ArchiveProgressV1 {
  std::uint64_t archive_bytes_returned{},archive_validation_ns{};
  std::uint64_t requests{},service_ns{},observe_ns{},prepare_ns{},commit_ns{},observations{};
};
[[nodiscard]] Gro2ArchiveProgressV1 gro2_archive_progress_v1() noexcept;
void reset_gro2_read_metrics_v1() noexcept;
[[nodiscard]] Gro2ReadMetricsV1 gro2_read_metrics_v1() noexcept;
void reset_gro2_write_metrics_v1() noexcept;
[[nodiscard]] Gro2WriteMetricsV1 gro2_write_metrics_v1() noexcept;
void account_gro2_process_io_v1(const Gro2ReadMetricsV1& reads,
                                const Gro2WriteMetricsV1& writes) noexcept;
#endif

enum class Gro2WalOpenModeV1 : std::uint8_t {
  CreateIfMissing,RecoverExisting,CreateNew
};
enum class Gro2WalStatusV1 : std::uint8_t {
  Ready,Missing,WriterBusy,Corrupt,UncertainTail,IoError,Retired
};
enum class Gro2ReadyStatusV1 : std::uint8_t {
  Appended,Replay,AlreadyUnknown,Conflict,Unavailable,IoError,SegmentFull
};
enum class Gro2UnknownStatusV1 : std::uint8_t {
  Appended,AlreadyUnknown,Missing,Unavailable,IoError,SegmentFull
};

enum class Gro2PlanStatusV1 : std::uint8_t {
  Unavailable,Missing,Ready,Unknown
};

struct Gro2UnknownEvidenceV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},ready_offset{},unknown_offset{};
  Gro2RecordV1 ready{},unknown{};
};

struct Gro2ReadStatsV1 {
  std::uint64_t pread_calls{};
  std::uint64_t bytes_read{};
  std::uint64_t complete_frames_read{};
};

// Byte cut on a retained local GRO2 file. Device and inode identify a live
// filesystem object and are subject to reuse after removal.
struct Gro2PrefixCutV1 {
  std::uint64_t device{},inode{},byte_cut{};
  std::array<std::uint8_t,32> sha256{};
};

// Receipt from successful publication. Retain it independently of the
// sidecar: reopening the sidecar alone cannot establish a trusted receipt.
struct Gro2PrefixCheckpointV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{};
  Gro2PrefixCutV1 cut{};
};

struct Gro2ArchiveFileIdV1 {
  std::uint64_t device{},inode{};
};

struct Gro2ArchiveSegmentV1 {
  Gro2ArchiveFileIdV1 file{};
  std::array<std::uint8_t,32> sha256{};
};

// Independently retained receipt for one locally published archive.
struct Gro2SegmentArchiveV1 {
  std::filesystem::path path;
  Gro2ArchiveFileIdV1 directory{},catalog{};
  Gro2PrefixCutV1 source{};
  std::size_t segment_frames{};
  std::vector<Gro2ArchiveSegmentV1> segments;
  // Nonzero only for a G2A2 packed genesis. One physical segment stores
  // the complete logical prefix. source.byte_cut always uses frame offsets.
  std::uint64_t packed_bytes{};
};

// Offline loopback etcd endpoint, expected cluster and unique namespace.
// The all-zero configuration preserves the original packed format.
struct Gro2QuorumConfigV1 {
  std::uint64_t cluster_id{},port{};
  std::array<std::uint8_t,32> nonce{};
  // Zero keeps G2W4. Only the five-second G2W5 offline experiment is defined.
  std::uint64_t archive_window_ms{};
  // Fresh G2W6 offline namespaces only. Full verification is mandatory.
  bool reserved_append{};
  bool operator==(const Gro2QuorumConfigV1&) const = default;
};

// Independently retained receipt for a sealed prefix and a bounded snapshot
// of the following frames. The source path and identity are logical proof
// coordinates. The continuation file has its own local identity.
struct Gro2SplitSnapshotV1 {
  std::filesystem::path source_path,continuation_path;
  Gro2SegmentArchiveV1 archive;
  Gro2ArchiveSegmentV1 continuation{};
  std::uint64_t continuation_bytes{};
  // Capacity of each new writable segment. Zero inherits archive.segment_frames
  // and retains the legacy retirement binding.
  std::size_t active_segment_frames{};
  // G2W3 binds the mandatory witness location at immutable genesis.
  // An unbound opener can audit these records but cannot append or seal.
  std::filesystem::path witness_path{};
  Gro2QuorumConfigV1 quorum{}; // G2W4 requires an independent commit record.
};

// Independently retained receipt for a completed retirement. The marker is
// stored at the original WAL name with a .g2w suffix.
struct Gro2WriterRetirementV1 {
  Gro2SplitSnapshotV1 snapshot;
  Gro2ArchiveFileIdV1 marker{};
};

// A synced prefix on a specific active segment and its activation marker.
// Keep the latest cut independently for verified recovery. An empty active
// prefix uses a zero digest.
struct Gro2ContinuationCutV1 {
  Gro2ArchiveFileIdV1 activation_marker{};
  std::uint64_t logical_base{};
  Gro2PrefixCutV1 active{};
};

// Seal for a full former active segment. The marker binds the exact cut.
struct Gro2SealedContinuationV1 {
  Gro2ContinuationCutV1 cut{};
  Gro2ArchiveFileIdV1 marker{};
};

// Retain externally in generation order. The empty chain selects the
// first active continuation.
struct Gro2ContinuationChainV1 {
  Gro2WriterRetirementV1 retirement;
  std::vector<Gro2SealedContinuationV1> sealed;
};

// Deterministic path for a zero-based active generation.
[[nodiscard]] std::filesystem::path gro2_continuation_path_v1(
    std::filesystem::path source,std::size_t generation);

class Gro2StorageWitnessV1;

// The non-reentrant retention callback returns success only after durably
// retaining the cut independently of the active segment. Its store must
// enforce monotonicity, accept a repeat of the current cut and provide
// the latest cut at the next startup.
struct Gro2ContinuationWriterV1 {
  Gro2WriterRetirementV1 retirement;
  Gro2ContinuationCutV1 committed;
  std::function<bool(const Gro2ContinuationCutV1&)> retain;
  std::vector<Gro2SealedContinuationV1> sealed{};
  // Bound by the manifest on its serialized owner. Never grants a read exemption.
  std::shared_ptr<Gro2StorageWitnessV1> witness{};
};

class Gro2ContinuationCutStoreV1;

// Exclusive local lock on the original WAL. Each lease belongs to the
// acquiring process. A forked child cannot use the lease, but its inherited
// descriptor can keep the lock until it closes the descriptor or exits.
class Gro2SplitWriterLeaseV1 {
  std::filesystem::path source_path_;
  int descriptor_{-1};
  pid_t owner_pid_{};

  Gro2SplitWriterLeaseV1(std::filesystem::path source_path,int descriptor);
  friend class Gro2WalV1;
  friend class Gro2ContinuationManifestV1;
  static std::optional<Gro2SplitWriterLeaseV1> acquire(
      const Gro2WriterRetirementV1&,std::span<const std::uint8_t>,bool rehash=false);
  friend std::optional<Gro2SplitWriterLeaseV1> acquire_gro2_split_writer_v1(
      const Gro2WriterRetirementV1&);
  friend std::optional<Gro2SealedContinuationV1> recover_gro2_continuation_seal_v1(
      const Gro2ContinuationChainV1&,const Gro2ContinuationCutStoreV1&);
public:
  ~Gro2SplitWriterLeaseV1();
  Gro2SplitWriterLeaseV1(const Gro2SplitWriterLeaseV1&)=delete;
  Gro2SplitWriterLeaseV1& operator=(const Gro2SplitWriterLeaseV1&)=delete;
  Gro2SplitWriterLeaseV1(Gro2SplitWriterLeaseV1&& other) noexcept;
  Gro2SplitWriterLeaseV1& operator=(Gro2SplitWriterLeaseV1&&)=delete;

  [[nodiscard]] bool owns_writer_lock() const noexcept;
};

// Storage mechanism only. Raw GRO2 records and state() carry no send
// authority; the typed Outbox adapter must validate all external evidence.
namespace detail { struct Gro2StorageWorkerV1; }

class Gro2WalV1 {
  struct ActiveContinuation;
  struct RotationIndex;
  struct HistoricalFrameCapture;
  struct Entry {
    // Keep only replay coordinates. Materialize Ready from the same exact
    // read that validates the plan. Offsets remain logical across rotation.
    std::uint16_t ready_version{};
    std::uint64_t ready_offset{};
    std::optional<std::uint64_t> unknown_offset{};
  };
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  Gro2WalStatusV1 status_{Gro2WalStatusV1::IoError};
  std::map<std::uint64_t,Entry> entries_;
  // Unknown retains its Ready proof. Versions only accumulate as the WAL grows.
  std::bitset<kGro2CrossingProofVersion+1> ready_versions_;
  // Freeze the sorted replay prefix. Late tokens can precede any prefix
  // token, so index new Ready records separately without shifting history.
  // Both indexes retain tokens after a route reaches Unknown.
  std::vector<std::uint64_t> ready_risk_tokens_;
  std::set<std::uint64_t> appended_risk_tokens_;
  std::vector<std::uint8_t> journal_bytes_;
  mutable Gro2ReadStatsV1 read_stats_{};
  mutable bool verification_failed_{};
  std::function<int(int)> sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  std::function<bool(const Gro2ContinuationCutV1&)> retain_cut_;
  std::unique_ptr<ActiveContinuation> continuation_;
  std::shared_ptr<Gro2StorageWitnessV1> witness_;
  Gro2WalV1(const Gro2WriterRetirementV1& retirement,
      std::span<const Gro2SealedContinuationV1> sealed,Gro2WalOpenModeV1 mode,
      const Gro2ContinuationCutV1* cutoff,std::function<int(int)> sync,
      std::function<ssize_t(int,const void*,std::size_t)> write,RotationIndex* index=nullptr);
  void open_continuation(const Gro2WriterRetirementV1& retirement,
      std::span<const Gro2SealedContinuationV1> sealed,
      Gro2WalOpenModeV1 mode,const Gro2ContinuationCutV1* cutoff,RotationIndex* index);
  [[nodiscard]] bool matches_continuation_cut(const Gro2ContinuationCutV1& cutoff,
      const Gro2ArchiveFileIdV1& file) const noexcept;
  [[nodiscard]] std::uint64_t logical_base() const noexcept;
  [[nodiscard]] bool segment_full() const noexcept;
  [[nodiscard]] std::optional<Gro2ContinuationCutV1> continuation_cut_image() const noexcept;
  struct ActiveAppend;
  // The caller has just synced and verified the bytes in journal_bytes_.
  [[nodiscard]] bool retain_current_cut(ActiveAppend* closing=nullptr) noexcept;
  [[nodiscard]] Gro2ReadyStatusV1 append_ready_impl(
      const Gro2RecordV1& record,ActiveAppend* closing);
  [[nodiscard]] static bool index_recovered_record(const Gro2RecordV1& record,
      std::uint64_t offset,std::map<std::uint64_t,Entry>& entries,
      std::vector<std::uint64_t>& ready_risk_tokens);
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown_impl(
      std::uint64_t plan_id,const Gro2RecordV1* expected,ActiveAppend* closing=nullptr);
  void recover(const Gro2ContinuationCutV1* cutoff=nullptr,RotationIndex* index=nullptr);
  [[nodiscard]] bool writer_context_current() const noexcept;
  [[nodiscard]] bool observation_allowed() const noexcept;
  [[nodiscard]] std::optional<Gro2RecordV1> verified_frame_at(std::uint64_t offset) const;
  [[nodiscard]] Gro2PlanStatusV1 read_plan_status(std::uint64_t plan_id,
                                                Gro2RecordV1* ready) const;
  // Revoke the shared storage head on any indeterminate append.
  void fail_append() noexcept;
  // Called immediately after a successful full-prefix health check.
  [[nodiscard]] bool append_verified_frame(const Gro2FrameV1& frame);
  [[nodiscard]] bool verify_bytes(const Gro2FrameV1* appended,bool sealing,
                                  HistoricalFrameCapture* historical) const noexcept;
  [[nodiscard]] bool bytes_match(
      const Gro2FrameV1* appended=nullptr,bool sealing=false,
      HistoricalFrameCapture* historical=nullptr) const noexcept;
  [[nodiscard]] std::optional<Gro2PrefixCutV1> capture_prefix_cut() const;
  [[nodiscard]] bool matches_prefix_cut(const Gro2PrefixCutV1& cut) const;
  friend std::optional<Gro2PrefixCheckpointV1> publish_gro2_prefix_checkpoint_v1(
      const std::filesystem::path&,const Gro2WalV1&);
  friend bool verify_gro2_prefix_checkpoint_v1(
      const Gro2PrefixCheckpointV1&,const Gro2WalV1&);
  friend std::optional<Gro2SegmentArchiveV1> publish_gro2_segment_archive_v1(
      const std::filesystem::path&,std::size_t,const Gro2PrefixCheckpointV1&,
      const Gro2WalV1&);
  friend std::optional<Gro2SplitSnapshotV1> publish_gro2_split_snapshot_v1(
      const std::filesystem::path&,const Gro2SegmentArchiveV1&,const Gro2WalV1&,std::size_t);
  friend std::optional<Gro2UnknownEvidenceV1> recover_gro2_split_unknown_v1(
      const Gro2SplitSnapshotV1&,std::uint64_t);
  friend std::optional<Gro2WriterRetirementV1> retire_gro2_writer_v1(
      const Gro2SplitSnapshotV1&,Gro2WalV1&);
  friend std::optional<Gro2SealedContinuationV1> seal_gro2_continuation_v1(
      const Gro2ContinuationCutStoreV1&,Gro2WalV1&);
  friend std::optional<Gro2WriterRetirementV1> publish_gro2_packed_genesis_v1(
    const std::filesystem::path& source,std::span<const std::uint8_t> frames,
    const std::array<std::uint8_t,32>& trusted_digest,std::size_t active_frames,
    const std::filesystem::path& witness_path,Gro2QuorumConfigV1 quorum);
  // Offline assertions inspect replayed entries without changing the read API.
  friend struct Gro2SoakRecoveryAuditV1;
  friend std::array<std::size_t,3> gro2_image_capacities_for_test(const Gro2WalV1&) noexcept;
  // Only the serialized child can open a bounded observation on its own
  // recovered writer. Cold readers and raw WAL calls always verify everything.
  friend struct detail::Gro2StorageWorkerV1;
  [[nodiscard]] bool audit_archive(std::uint64_t generation,std::uint64_t& payload,
      std::chrono::steady_clock::time_point deadline);
  [[nodiscard]] bool select_archive_check(std::uint64_t generation,
      std::uint64_t plan,bool allow_tiered) noexcept;
  // Request-local custody only. These stamps can invalidate a complete WAL
  // observation, never replace its byte comparisons or authorize another RPC.
  struct ActiveRead {
    std::uint64_t generation{};
    Gro2ContinuationCutV1 cut{};
    struct stat wal{},store{};
    [[nodiscard]] bool matches(const ActiveRead& other) const noexcept;
  };
  // Borrow the serialized worker's reply slot for one append only.
  struct ActiveAppend {
    Gro2ContinuationCutStoreV1& store;
    std::uint64_t generation;
    std::optional<ActiveRead>& observation;
  };
  [[nodiscard]] bool archive_audit_unchanged() const noexcept;
  [[nodiscard]] bool active_read_selected() const noexcept;
  [[nodiscard]] std::optional<ActiveRead> active_read_custody(
      const Gro2ContinuationCutStoreV1& store,std::uint64_t generation) const noexcept;
  [[nodiscard]] int archive_notification_fd() const noexcept;
  void block_archive_reopen() noexcept;
  void quarantine_archive() noexcept;
  friend class Gro2ContinuationManifestV1;
public:
  explicit Gro2WalV1(std::filesystem::path path,
      Gro2WalOpenModeV1 mode=Gro2WalOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  // Open the bounded local successor at the original WAL's .g2s sibling.
  // Use CreateNew to publish or RecoverExisting to reopen. Keep the
  // independently held retirement receipt and reserved names in trusted custody.
  explicit Gro2WalV1(const Gro2WriterRetirementV1& retirement,
      Gro2WalOpenModeV1 mode,std::function<int(int)> sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  // Recover under the original writer lease and verify the independently
  // retained active cut before admitting the writer. Canonical later frames
  // may extend the cut.
  explicit Gro2WalV1(const Gro2WriterRetirementV1& retirement,
      const Gro2ContinuationCutV1& cutoff,std::function<int(int)> sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  // Only the manifest can supply the private, single-use index.
  explicit Gro2WalV1(const Gro2ContinuationChainV1& chain,Gro2WalOpenModeV1 mode,
                     RotationIndex& index);
  // Select the next generation after all sealed segments in the chain.
  explicit Gro2WalV1(const Gro2ContinuationChainV1& chain,Gro2WalOpenModeV1 mode);
  explicit Gro2WalV1(const Gro2ContinuationChainV1& chain,
      const Gro2ContinuationCutV1& cutoff);
  // Require durable retention of the current active cut before admission
  // and before returning success from an append.
  explicit Gro2WalV1(Gro2ContinuationWriterV1 continuation,
      std::function<int(int)> sync={});
  ~Gro2WalV1();
  Gro2WalV1(const Gro2WalV1&)=delete;
  Gro2WalV1& operator=(const Gro2WalV1&)=delete;
  // Sticky on this serialized WAL. A retry must not mask the first failure
  // when the partition owner decides whether to publish a completion.
  [[nodiscard]] bool verification_failed() const noexcept { return verification_failed_; }
  [[nodiscard]] Gro2WalStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] Gro2ReadStatsV1 read_stats() const noexcept {
    return read_stats_;
  }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Gro2WalStatusV1::Ready && bytes_match();
  }
  // Sync and capture a cut on a healthy active continuation. Call on its
  // serialized owner outside the hot path.
  [[nodiscard]] std::optional<Gro2ContinuationCutV1> capture_continuation_cut() const;
  [[nodiscard]] Gro2ReadyStatusV1 append_ready(
      const Gro2RecordV1& record);
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown(std::uint64_t plan_id);
  // Compare the complete expected Ready at the pre-append disk check.
  // Appended also witnesses the resulting Unknown at the post-retention
  // check. Only the serialized caller can use that observation immediately.
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown_if_ready(
      const Gro2RecordV1& expected);
  // Check the complete journal and distinguish a missing plan from a failed read.
  [[nodiscard]] Gro2PlanStatusV1 plan_status(std::uint64_t plan_id) const;
  // Observe the Ready record and its state from one complete journal check.
  // Missing and Unavailable leave the output unchanged.
  [[nodiscard]] Gro2PlanStatusV1 read_plan(std::uint64_t plan_id,
                                         Gro2RecordV1& ready) const;
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t plan_id) const;
  // Confirm the exact records and their offsets on the locked descriptor.
  [[nodiscard]] std::optional<Gro2UnknownEvidenceV1> capture_unknown(
      std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<Gro2RecordV1> ready(
      std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<bool> has_ready_version(
      std::uint16_t version) const;
};

// Keep this publication receipt outside the cut store. The store must
// live in a pre-existing durable directory under independent custody.
struct Gro2ContinuationCutStoreReceiptV1 {
  std::filesystem::path path;
  Gro2ArchiveFileIdV1 file{};
  Gro2ContinuationCutV1 initial{};
  // G2C2 is an opt-in fixed head. Its identity and format must be pinned
  // by a witnessed manifest. Never infer the format from file size.
  bool witnessed_tip{};
};

// Create a fresh, synced active-cut store from the serialized WAL owner.
[[nodiscard]] std::optional<Gro2ContinuationCutStoreReceiptV1>
publish_gro2_continuation_cut_store_v1(const std::filesystem::path& path,
    const Gro2WalV1& wal);

// Offline fresh genesis only. No conversion or truncation of G2C1 files.
[[nodiscard]] std::optional<Gro2ContinuationCutStoreReceiptV1>
publish_gro2_witnessed_tip_v1(const std::filesystem::path&,const Gro2WalV1&);

// Exclusive, process-bound access to the local cut store. Default is append-only.
// Open, read, and retain on the serialized owner outside the hot path.
// Supply latest() and retain() to Gro2ContinuationWriterV1. A failed append
// can leave an incomplete record. Recovery refuses an incomplete store.
class Gro2ContinuationCutStoreV1 {
  Gro2ContinuationCutStoreReceiptV1 receipt_;
  mutable std::weak_ptr<Gro2StorageWitnessV1> tip_guard_;
  bool retain_tip(const Gro2ContinuationCutV1&);
  // The optional witness guards against destruction or replacement of this
  // exact store slot between a retention callback and its closing check.
  mutable std::shared_ptr<const int> lifetime_{};
  Gro2ContinuationCutV1 latest_;
  std::vector<std::uint8_t> bytes_;
  int descriptor_{-1};
  pid_t owner_pid_{};
  bool failed_{};
  [[nodiscard]] bool bytes_match(std::span<const std::uint8_t> pending={}) const noexcept;
  // Only the serialized worker can supply a post-sync binding check.
  template<class Check>
  bool retain_checked(const Gro2ContinuationCutV1& cut,Check check);
  friend class Gro2StorageWitnessV1;
  friend class Gro2ContinuationManifestV1;
  friend class Gro2WalV1;
public:
  explicit Gro2ContinuationCutStoreV1(Gro2ContinuationCutStoreReceiptV1 receipt);
  ~Gro2ContinuationCutStoreV1();
  Gro2ContinuationCutStoreV1(const Gro2ContinuationCutStoreV1&)=delete;
  Gro2ContinuationCutStoreV1& operator=(const Gro2ContinuationCutStoreV1&)=delete;
  [[nodiscard]] std::optional<Gro2ContinuationCutV1> latest() const noexcept;
  [[nodiscard]] bool retain(const Gro2ContinuationCutV1& cut);
};

// Seal a full continuation after its exact cut has been independently retained.
// Once a seal is reserved, this writer can no longer publish new frames.
[[nodiscard]] std::optional<Gro2SealedContinuationV1> seal_gro2_continuation_v1(
    const Gro2ContinuationCutStoreV1& store,Gro2WalV1& wal);

// Recover a completed seal for the generation following the chain. A short
// or missing seal cannot confer admission to a successor.
[[nodiscard]] std::optional<Gro2SealedContinuationV1> recover_gro2_continuation_seal_v1(
    const Gro2ContinuationChainV1& chain,const Gro2ContinuationCutStoreV1& store);

// Pin this object separately from the route directory. A local witness
// detects a rollback of route storage only while its own custody holds.
struct Gro2StorageWitnessReceiptV1 {
  std::filesystem::path path;
  Gro2ArchiveFileIdV1 file{};
};

// Independently retain this publication receipt and the original retirement.
struct Gro2ContinuationManifestReceiptV1 {
  std::filesystem::path path;
  Gro2ArchiveFileIdV1 file{};
  Gro2ContinuationCutStoreReceiptV1 initial;
  std::optional<Gro2StorageWitnessReceiptV1> witness{};
  std::uint64_t quorum_genesis{}; // Pinned creation revision, independent of route files.
};

struct Gro2ContinuationManifestSelectionV1 {
  Gro2ContinuationChainV1 chain;
  Gro2ContinuationCutStoreReceiptV1 store;
};

// Derive the cut store name for one generation in the manifest's directory.
[[nodiscard]] std::filesystem::path gro2_manifest_cut_path_v1(
    std::filesystem::path manifest_path,std::size_t generation);

// Publish a durable selector for the verified initial continuation. Close
// the continuation writer and cut store before publication. A nonempty
// witness_path requires a fresh packed genesis and a different directory.
// Keep the returned receipt and that file under independent custody.
[[nodiscard]] std::optional<Gro2ContinuationManifestReceiptV1>
publish_gro2_continuation_manifest_v1(const std::filesystem::path& path,
    const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationCutStoreReceiptV1& initial,
    const std::filesystem::path& witness_path={});

// Exclusive cold-path access. A torn manifest denies selection.
class Gro2ContinuationManifestV1 {
  // Only the dedicated storage child may adopt an inherited description.
  // It rechecks the pinned identity and takes the same exclusive flock.
  friend int run_gro2_storage_child_v1() noexcept;
  Gro2ContinuationManifestV1(Gro2ContinuationManifestReceiptV1 receipt,
                            Gro2WriterRetirementV1 retirement,int inherited,bool audit=false);
  Gro2ContinuationManifestReceiptV1 receipt_;
  Gro2ContinuationManifestSelectionV1 selection_;
  std::shared_ptr<Gro2StorageWitnessV1> witness_;
  std::array<std::uint8_t,32> root_binding_{};
  std::vector<std::uint8_t> bytes_;
  int descriptor_{-1};
  pid_t owner_pid_{};
  bool failed_{};
  [[nodiscard]] bool bind_store(const Gro2ContinuationCutStoreV1& store) const;
  [[nodiscard]] bool can_advance(const Gro2SealedContinuationV1& sealed,
      const Gro2ContinuationCutStoreReceiptV1& next) const;
  // Only prepares an empty WAL and cut under the caller's leases. Cannot
  // select the new generation or advance the witness.
  [[nodiscard]] std::optional<Gro2ContinuationManifestSelectionV1> stage_successor(
      const Gro2SealedContinuationV1& sealed,
      std::optional<Gro2ContinuationCutStoreV1>& next_store,
      std::optional<Gro2WalV1>& next_wal,Gro2WalV1::RotationIndex* reuse) const;
  // The caller holds both cut-store leases and has verified the seal and successor WAL.
  [[nodiscard]] bool commit_successor(Gro2ContinuationManifestSelectionV1 updated,
      const Gro2ContinuationCutStoreV1& previous_store,
      const Gro2ContinuationCutStoreV1& next_store,const Gro2WalV1& next_wal,
      const detail::HistoryVeto* veto=nullptr);
  friend std::optional<Gro2SealedContinuationV1> recover_gro2_continuation_seal_v1(
      const Gro2ContinuationChainV1&,const Gro2ContinuationCutStoreV1&);
  static std::optional<Gro2SealedContinuationV1> recover_seal(
      const Gro2ContinuationChainV1&,const Gro2ContinuationCutStoreV1&,
      Gro2WalV1::RotationIndex*);
  [[nodiscard]] bool recover_rotation(
      const std::function<bool(std::size_t)>& allow_successor,
      std::optional<Gro2ContinuationCutStoreV1>& next_store,
      std::optional<Gro2WalV1>& next_wal,Gro2WalV1::RotationIndex* reuse=nullptr);
public:
  Gro2ContinuationManifestV1(Gro2ContinuationManifestReceiptV1 receipt,
                            Gro2WriterRetirementV1 retirement);
  ~Gro2ContinuationManifestV1();
  Gro2ContinuationManifestV1(const Gro2ContinuationManifestV1&)=delete;
  Gro2ContinuationManifestV1& operator=(const Gro2ContinuationManifestV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept;
  // Only the worker can acquire a G2W4 writer term. Audit opens no writer.
  [[nodiscard]] static std::optional<Gro2ContinuationManifestSelectionV1> audit_quorum_v1(
      const Gro2ContinuationManifestReceiptV1& receipt,const Gro2WriterRetirementV1& retirement);
  [[nodiscard]] bool quorum_current() const noexcept;
  [[nodiscard]] std::uint64_t quorum_transactions() const noexcept;
  // Verify the exact independently stored head. Absent witnesses return false.
  [[nodiscard]] bool witness_matches(const Gro2ContinuationCutV1& cut) const noexcept;
  // Attach the matching current witness before admitting a retained writer.
  // The manifest must outlive that writer. Legacy manifests need no binding.
  [[nodiscard]] bool bind_writer(Gro2ContinuationWriterV1& writer,
                                 const Gro2ContinuationCutStoreV1& store) const;
  // The selected writer still verifies the original snapshot, sealed
  // history, and active cut before recovering business records.
  [[nodiscard]] std::optional<Gro2ContinuationManifestSelectionV1> latest() const;
  // Complete a rotation whose predecessor has a durable seal. If the
  // selected generation remains active, leave it alone. A staged successor
  // may be recovered only with an exact empty WAL and cut store. The
  // caller may reject a successor index reserved by another authority.
  [[nodiscard]] bool recover_interrupted_rotation(
      const std::function<bool(std::size_t)>& allow_successor={});
  // Complete a pending rotation and continue using the verified successor.
  // The slots must both be empty, or both belong to the just-sealed writer
  // identified by live_seal. Only a verified, retired packed writer can
  // transfer indexes to an empty successor. A successful handoff keeps both
  // leases held, and each subsequent append retains its cut in the store.
  // Keep the store slot at a stable address until the WAL is closed. The
  // binding is to the manifest-selected store receipt. The optional sync
  // hook applies to subsequent writer operations. The caller may reject a
  // successor index reserved by another authority.
  [[nodiscard]] bool recover_rotated_writer(
      std::optional<Gro2ContinuationCutStoreV1>& store,std::optional<Gro2WalV1>& wal,
      std::function<int(int)> sync={},
      const std::function<bool(std::size_t)>& allow_successor={},
      const Gro2SealedContinuationV1* live_seal=nullptr);
  // Publish a verified sealed predecessor and fresh empty successor.
  // Close both cut stores and the WAL before advancing. Repeating the current
  // record confirms publication. A new writer must verify its active cut.
  [[nodiscard]] bool advance(const Gro2SealedContinuationV1& sealed,
      const Gro2ContinuationCutStoreReceiptV1& next);
};

// Cold-path operations on the serialized WAL owner. Publish requires a new
// absolute, normalized sidecar path. The source name and the sidecar's
// directory path must already be durable and kept stable by the caller.
// Publication uses local fsync semantics. A failed write can leave a sidecar
// without a receipt. A receipt records bytes and carries no route authority.
[[nodiscard]] std::optional<Gro2PrefixCheckpointV1> publish_gro2_prefix_checkpoint_v1(
    const std::filesystem::path& path,const Gro2WalV1& wal);

// Check a retained receipt against the named sidecar and the exact live WAL.
// A later contiguous append can extend the WAL beyond the recorded cut.
[[nodiscard]] bool verify_gro2_prefix_checkpoint_v1(
    const Gro2PrefixCheckpointV1& expected,const Gro2WalV1& wal);

// Export the verified prefix into a new directory. Each segment holds at
// most segment_frames frames, with limits 1 to 16,384. Serialize calls on
// the WAL owner, use an absolute path under a durable, stable parent and
// control the target entry exclusively through publication. Partial files
// can survive a failed publication. The original WAL stays in place.
[[nodiscard]] std::optional<Gro2SegmentArchiveV1> publish_gro2_segment_archive_v1(
    const std::filesystem::path& path,std::size_t segment_frames,
    const Gro2PrefixCheckpointV1& checkpoint,const Gro2WalV1& wal);

// Verify the catalog and all ordered segments against a trusted receipt.
// Cold-path operation. A verified archive records the historical cut.
[[nodiscard]] bool verify_gro2_segment_archive_v1(const Gro2SegmentArchiveV1& expected);

// Snapshot the suffix after a verified archive cut into a fresh file, using
// the archive's segment size as its upper bound. Use a pre-existing durable
// destination directory with stable ancestors. Serialize the WAL owner and
// control the destination entry through publication. Failure after creation
// can leave an unreceipted file, so retry with a fresh name.
[[nodiscard]] std::optional<Gro2SplitSnapshotV1> publish_gro2_split_snapshot_v1(
    const std::filesystem::path& path,const Gro2SegmentArchiveV1& archive,
    const Gro2WalV1& wal);

// Independently limit writable continuation segments to 1 through 16384
// frames. Zero uses the archive geometry. The frozen suffix keeps the bound
// described above. The retirement marker binds the explicit active limit.
[[nodiscard]] std::optional<Gro2SplitSnapshotV1> publish_gro2_split_snapshot_v1(
    const std::filesystem::path& path,const Gro2SegmentArchiveV1& archive,
    const Gro2WalV1& wal,std::size_t active_segment_frames);

// Read every archived and continuation frame under an independently held
// receipt. Return raw Ready/Unknown evidence at the original WAL coordinates.
[[nodiscard]] std::optional<Gro2UnknownEvidenceV1> recover_gro2_split_unknown_v1(
    const Gro2SplitSnapshotV1& snapshot,std::uint64_t plan_id);

// Persist retirement on the serialized old owner at its exact split cut.
// The original file has one stable name in a pre-existing durable directory.
// A visible intent denies standard admission. Retirement intent is durable
// after syncing the empty marker and its parent. A sync failure can leave
// an indeterminate on-disk intent and yields no receipt.
[[nodiscard]] std::optional<Gro2WriterRetirementV1> retire_gro2_writer_v1(
    const Gro2SplitSnapshotV1& snapshot,Gro2WalV1& wal);

// New offline namespace only. The serialized owner provides complete
// canonical history and an independently trusted SHA-256. The source parent
// directory must be absent and reserved for this fresh publication. Never
// repoint a live writer or reuse an incomplete publication. Preserve the
// returned receipt separately. This function grants no send authority.
[[nodiscard]] std::optional<Gro2WriterRetirementV1> publish_gro2_packed_genesis_v1(
    const std::filesystem::path& source,std::span<const std::uint8_t> frames,
    const std::array<std::uint8_t,32>& trusted_digest,std::size_t active_frames,
    const std::filesystem::path& witness_path={},Gro2QuorumConfigV1 quorum={});

// Irreversible veto for the entire namespace, including already sealed data.
// Success requires a committed quorum acknowledgement. No recovery by reset.
[[nodiscard]] bool report_gro2_range_fault_v1(
    const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationManifestReceiptV1& receipt) noexcept;

// Reconstruct a completed marker receipt from a trusted split snapshot.
// The original source and the fully matching marker are verified and synced.
[[nodiscard]] std::optional<Gro2WriterRetirementV1> recover_gro2_writer_retirement_v1(
    const Gro2SplitSnapshotV1& snapshot);

// Lock the original WAL and verify its complete history plus the retirement
// marker and split receipt. Keep the receipt and reserved marker in trusted
// custody. The lease covers local cooperating writers.
[[nodiscard]] std::optional<Gro2SplitWriterLeaseV1> acquire_gro2_split_writer_v1(
    const Gro2WriterRetirementV1& receipt);

} // namespace gtrader::ems
