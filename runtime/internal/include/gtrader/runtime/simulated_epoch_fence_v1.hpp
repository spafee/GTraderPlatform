#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string_view>
#include <string>
#include <sys/types.h>
#include <utility>
#include <variant>
#include <vector>

namespace gtrader::runtime {

// Offline protocol model only. These tokens do not authorize live writes.
struct SimulatedFenceScopeV1 {
  std::uint64_t tenant_id{},producer_id{},partition_key{};
  bool operator==(const SimulatedFenceScopeV1&) const=default;
};

struct SimulatedFenceTokenV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{},owner_id{};
};

struct SimulatedWriterFenceTokenV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{},writer_id{};
};

struct SimulatedFenceSnapshotV1 {
  std::uint64_t term{},owner_id{};
  std::size_t effect_count{};
};

struct SimulatedFenceExactSnapshotV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t term{},owner_id{};
  std::uint64_t writer_term{},writer_id{};
  std::vector<std::pair<std::uint64_t,std::string>> effects;
};

// Fixed offline source identity; never authorizes a production Gateway action.
struct SimulatedFenceSourceBindingV1 {
  SimulatedFenceScopeV1 scope;
  std::uint64_t tenant_id{},producer_id{},partition_key{},source_epoch{};
  std::filesystem::path wal_path;
  std::uint64_t wal_device{},wal_inode{},first_producer_sequence{};
  bool operator==(const SimulatedFenceSourceBindingV1&) const=default;
};

enum class SimulatedFenceOpenV1 {
  CreateNew,RecoverExisting,
  // Synchronize the recovered log and its directory before using the state.
  RecoverExistingDurably,
  // The generation issuer cannot discard even a partial term change.
  // Leave ambiguous evidence intact and refuse all access.
  CreateNewStrict,RecoverExistingStrict
};
enum class SimulatedFenceGrantFailureV1 { TermMismatch,Unavailable };
using SimulatedFenceGrantResultV1 =
    std::variant<SimulatedFenceTokenV1, SimulatedFenceGrantFailureV1>;
using SimulatedWriterGrantResultV1 =
    std::variant<SimulatedWriterFenceTokenV1, SimulatedFenceGrantFailureV1>;
enum class SimulatedFenceSubmitV1 {
  Applied,Replay,Fenced,Conflict,Unavailable
};

class SimulatedEpochFenceV1 {
  std::filesystem::path path_;
  SimulatedFenceScopeV1 scope_;
  std::function<int(int)> sync_;
  std::function<ssize_t(int,const void*,std::size_t,off_t)> write_;
  std::uint64_t device_{},inode_{};
  pid_t owner_pid_{};
  const bool confirm_recovered_state_,strict_tail_;
  std::mutex operation_mutex_;
  std::atomic<bool> healthy_{false};

  [[nodiscard]] SimulatedFenceGrantResultV1 grant_impl(
      std::uint64_t owner_id, std::optional<std::uint64_t> expected_term,
      const std::filesystem::path* candidate_prefix_path=nullptr);

public:
  // Test-only hooks must not reenter this object. Durable recovery operations
  // call the sync hook for the log and then for its directory.
  SimulatedEpochFenceV1(std::filesystem::path path,
                        SimulatedFenceScopeV1 scope,
                        SimulatedFenceOpenV1 mode,
                        std::function<int(int)> sync_hook={},
                        std::function<ssize_t(int,const void*,std::size_t,
                                              off_t)> write_hook={});
  SimulatedEpochFenceV1(const SimulatedEpochFenceV1&)=delete;
  SimulatedEpochFenceV1& operator=(const SimulatedEpochFenceV1&)=delete;

  // Object readiness only. RecoverExistingDurably confirms durability under
  // the log lock when an operation reads or changes the recovered state.
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] std::optional<SimulatedFenceTokenV1>
  grant(std::uint64_t owner_id);
  // A new owner starts only if the durable term still matches the caller's cut.
  [[nodiscard]] SimulatedFenceGrantResultV1 compare_and_grant(
      std::uint64_t expected_term, std::uint64_t owner_id);
  // Candidate GRP1 content is checked under the same durable log lock as the
  // term change. The candidate is local immutable offline evidence only.
  [[nodiscard]] SimulatedFenceGrantResultV1 compare_and_grant_with_prefix(
      std::uint64_t expected_term,std::uint64_t owner_id,
      const std::filesystem::path& candidate_prefix_path);
  [[nodiscard]] SimulatedWriterGrantResultV1 compare_and_grant_writer(
      std::uint64_t expected_term,std::uint64_t writer_id);
  [[nodiscard]] bool bind_source(const SimulatedFenceSourceBindingV1& source);
  [[nodiscard]] SimulatedFenceSubmitV1
  submit(const SimulatedFenceTokenV1& token,std::uint64_t operation_id,
         std::string_view payload);
  [[nodiscard]] SimulatedFenceSubmitV1 submit_dual(
      const SimulatedFenceTokenV1& receiver,
      const SimulatedWriterFenceTokenV1& writer,
      std::uint64_t operation_id,std::string_view payload);
  [[nodiscard]] SimulatedFenceSubmitV1 submit_durable(
      const SimulatedFenceSourceBindingV1& expected_source,
      const SimulatedFenceTokenV1& token,std::uint64_t operation_id,
      std::string_view payload,const std::function<bool()>& durable_effect,
      const std::function<void()>& after_effect_hook={});
  [[nodiscard]] std::optional<SimulatedFenceSnapshotV1> snapshot();
  [[nodiscard]] std::optional<SimulatedFenceExactSnapshotV1> exact_snapshot();
};

} // namespace gtrader::runtime
