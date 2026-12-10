#pragma once

#include <gtrader/runtime/trading_application_host_v1.hpp>

#include <atomic>

namespace gtrader::runtime {

struct TradingApplicationOwnerCallbacksV1 {
  void* context{};
  // Construct or register owner-local loops. Return the registration failure
  // if a loop cannot be added. Preparation starts only after group preflight.
  TradingApplicationStatusV1 (*configure)(void*,TradingApplicationHostV1&) noexcept{};
  // Observe visits and consume application completions on this owner. This
  // callback is bounded, nonblocking and called inside the hot-path I/O scope.
  // The span is borrowed for this call. The callback cannot drive the Host.
  void (*on_visits)(void*,std::span<const PartitionVisitV1>) noexcept{};
  // Optional owner-side release of configuration resources after the local
  // Host has been destroyed, including on startup abort.
  void (*release_configuration)(void*) noexcept{};
};

// A fixed group of owner threads in one process. The construction thread
// controls its lifecycle and destroys the group after its threads are joined.
// Each owner retains the ADR-0023 Host lifecycle.
class TradingApplicationHostGroupV1 {
  enum class Phase : std::uint8_t {Launch,Configure,Prepare,Run,Abort,Stop};
  static constexpr std::size_t kCapacity=16;
  struct Owner {
    TradingApplicationOwnerCallbacksV1 callbacks{};
    std::size_t budget{};
    std::array<PartitionKeyV1,TradingApplicationHostV1::kCapacity> keys{};
    std::size_t key_count{};
    TradingApplicationStatusV1 configured{TradingApplicationStatusV1::Pending};
    TradingApplicationStatusV1 prepared{TradingApplicationStatusV1::Pending};
    TradingApplicationStatusV1 result{TradingApplicationStatusV1::Pending};
    std::atomic<bool> fault_observed{};
    std::thread thread;
  };
  const std::thread::id controller_{std::this_thread::get_id()};
  std::array<Owner,kCapacity> owners_{};
  std::size_t size_{};
  TradingApplicationStateV1 state_{TradingApplicationStateV1::Configuring};
  std::atomic<Phase> phase_{Phase::Launch};
  std::atomic<std::size_t> configured_{},prepared_{},finished_{};

  void publish(Phase phase) noexcept;
  [[nodiscard]] Phase wait_for_change(Phase phase) const noexcept;
  [[nodiscard]] TradingApplicationStatusV1 configuration_status() const noexcept;
  [[nodiscard]] TradingApplicationStatusV1 run_owner(Owner& owner) noexcept;
  void owner_main(Owner& owner) noexcept;
  void join_owners() noexcept;
  [[nodiscard]] TradingApplicationStatusV1 fail_start(TradingApplicationStatusV1 status) noexcept;

public:
  TradingApplicationHostGroupV1()=default;
  ~TradingApplicationHostGroupV1();
  TradingApplicationHostGroupV1(const TradingApplicationHostGroupV1&)=delete;
  TradingApplicationHostGroupV1& operator=(const TradingApplicationHostGroupV1&)=delete;

  // Add an owner in configuration order. The callback context remains valid
  // until finish completes or start returns a terminal failure.
  [[nodiscard]] TradingApplicationStatusV1 add_owner(std::size_t visit_budget,
      TradingApplicationOwnerCallbacksV1 callbacks) noexcept;
  [[nodiscard]] TradingApplicationStatusV1 start() noexcept;
  [[nodiscard]] TradingApplicationStatusV1 request_stop() noexcept;
  [[nodiscard]] TradingApplicationStatusV1 finish() noexcept;
  [[nodiscard]] std::optional<TradingApplicationStateV1> state() const noexcept;
  // Reports whether a scheduled visit on this owner has observed a partition
  // fault. The flag is set before the visit callback and stays set through
  // shutdown. Returns nullopt for other threads, unknown indexes, or before
  // successful startup. Indexes follow add_owner registration order.
  [[nodiscard]] std::optional<bool> owner_has_faulted_partition(
      std::size_t owner_index) const noexcept;
  // The owner's terminal result becomes available after finish joins the group.
  [[nodiscard]] std::optional<TradingApplicationStatusV1> owner_result(
      std::size_t owner_index) const noexcept;

  // A successful observation acquires group release. Producer quiescence
  // covers any bind or submission that can still race with request_stop.
  [[nodiscard]] bool accepting_submissions() const noexcept;
};

} // namespace gtrader::runtime
