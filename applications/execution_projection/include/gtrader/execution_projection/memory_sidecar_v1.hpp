#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>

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
public:
  MemorySidecarV1(std::filesystem::path path,MemoryScopeV1 scope,
      MemorySidecarOpenModeV1 mode,runtime::JournalCommitIoV1 io={});
  ~MemorySidecarV1();
  MemorySidecarV1(const MemorySidecarV1&)=delete;
  MemorySidecarV1& operator=(const MemorySidecarV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept;
  // Only true permits the consumer to acknowledge the corresponding item.
  // An uncertain write stops this writer. Reopen and reconcile before retry.
  [[nodiscard]] bool append(const MemoryRouteFactV1& fact) noexcept;
  // On the storage consumer only. Store and acknowledge the same head.
  [[nodiscard]] MemorySidecarStepV1 consume_one(InMemoryExecutionV1& owner) noexcept;
  // On the owner during cold startup only. A failed store cannot supply
  // an empty prefix in place of missing or damaged evidence.
  [[nodiscard]] MemoryRecoveryV1 restore_owner(InMemoryExecutionV1& owner,
      SimulatedCounterV1& counter,std::uint64_t barrier,
      std::uint64_t last_quote_sequence=0) noexcept;
  // A successful append may invalidate this view.
  [[nodiscard]] std::span<const MemoryRouteFactV1> facts() const noexcept;
};

} // namespace gtrader::execution_projection
