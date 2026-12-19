#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <thread>

namespace gtrader::execution_projection {

class InMemoryExecutionV1;
class SimulatedCounterV1;
enum class MemoryRecoveryV1 : std::uint8_t;
enum class MemorySidecarStepV1 : std::uint8_t { Empty,Stored,Failed,Unavailable };
enum class MemorySidecarOpenModeV1 : std::uint8_t { CreateNew,RecoverExisting };

// Local evidence only. Each instance belongs to its constructing thread.
// No recovered fact authorizes sending a route or admitting a new order.
class MemorySidecarV1 {
  struct Impl;
  const std::thread::id thread_{std::this_thread::get_id()};
  std::unique_ptr<Impl> impl_;
  [[nodiscard]] bool append_batch(std::span<const MemoryRouteFactV1> facts) noexcept;
public:
  MemorySidecarV1(std::filesystem::path path,MemoryScopeV1 scope,
      MemorySidecarOpenModeV1 mode,runtime::JournalCommitIoV1 io={});
  ~MemorySidecarV1();
  MemorySidecarV1(const MemorySidecarV1&)=delete;
  MemorySidecarV1& operator=(const MemorySidecarV1&)=delete;

  // A failed file check on the bound storage thread closes new risk even
  // while idle. An empty poll itself does not check the filesystem.
  [[nodiscard]] bool healthy() const noexcept;
  // Direct append is for unbound writers only. After joining a queue, even
  // while idle, only consume_one or consume_batch may advance the prefix.
  // An uncertain write stops this writer. Reopen and reconcile before retry.
  [[nodiscard]] bool append(const MemoryRouteFactV1& fact) noexcept;
  // The first successful binding reserves the queue for this writer for
  // the session, including when empty. Destroying the bound writer closes
  // new risk but preserves in-flight protection until cold recovery.
  [[nodiscard]] MemorySidecarStepV1 consume_one(InMemoryExecutionV1& owner) noexcept;
  // Drain only the published prefix, without waiting to fill a group.
  // Stored means that every selected frame was verified before the first
  // acknowledgement. The consumer can observe the count via delivered().
  static constexpr std::size_t max_batch=32;
  [[nodiscard]] MemorySidecarStepV1 consume_batch(InMemoryExecutionV1& owner,
                                                   std::size_t limit) noexcept;
  // On the owner during cold startup only. A failed store cannot supply
  // an empty prefix in place of missing or damaged evidence.
  [[nodiscard]] MemoryRecoveryV1 restore_owner(InMemoryExecutionV1& owner,
      SimulatedCounterV1& counter,std::uint64_t barrier,
      std::uint64_t last_quote_sequence=0) noexcept;
  // Cold inspection only. After queue consumption, the first explicit call
  // rereads and verifies the full cut. Failure latches the writer unhealthy.
  // A successful append may invalidate this view. Use owner.delivered() for
  // the normal queue progress check, never poll facts() on each batch.
  [[nodiscard]] std::span<const MemoryRouteFactV1> facts() const noexcept;
};

} // namespace gtrader::execution_projection
