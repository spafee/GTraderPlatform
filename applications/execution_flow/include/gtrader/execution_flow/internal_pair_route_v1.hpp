#pragma once

#include <gtrader/execution_flow/source_registry.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::ems { class DurableInternalPairRouteOwnerV1; }

namespace gtrader::execution_flow {

enum class InternalPairRouteOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class InternalPairRouteStatusV1 : std::uint8_t {
  Ready, Missing, WriterBusy, Corrupt, IoError
};
struct InternalPairRouteCutV1 {
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t prefix_crc32{};
};
[[nodiscard]] std::filesystem::path internal_pair_route_path(
    const std::filesystem::path& directory,std::uint64_t tenant_id,
    std::uint64_t route_decision_id);

// Offline EMS route-owner storage. A GTB binding alone cannot create this
// record; acceptance checks both OMS holds and the registered source cut.
class DurableInternalPairRouteV1 {
  friend class gtrader::ems::DurableInternalPairRouteOwnerV1;
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  InternalPairRouteStatusV1 status_{InternalPairRouteStatusV1::IoError};
  std::vector<std::uint8_t> accepted_;
  std::function<int(int)> sync_;

  void fail(InternalPairRouteStatusV1 status) noexcept;
  void recover(InternalPairRouteOpenModeV1 mode);
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool accept(const PairBindingV3& binding,
      const oms::DurableReservationLedger& oms,
      const DurableIngressSourceRegistry& registry,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress);

public:
  explicit DurableInternalPairRouteV1(std::filesystem::path path,
      InternalPairRouteOpenModeV1 mode=InternalPairRouteOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={});
  ~DurableInternalPairRouteV1();
  DurableInternalPairRouteV1(const DurableInternalPairRouteV1&)=delete;
  DurableInternalPairRouteV1& operator=(const DurableInternalPairRouteV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept {
    return status_==InternalPairRouteStatusV1::Ready && path_identity_matches();
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] InternalPairRouteStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] std::optional<InternalPairRouteCutV1> capture_cut() const;
  [[nodiscard]] bool verifies(const PairBindingV3& binding,
      const oms::DurableReservationLedger& oms,
      const DurableIngressSourceRegistry& registry,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress) const;
  [[nodiscard]] bool verifies_report(const PairBindingV3& binding,
      const execution::TradeReportV1& report,bool buy_leg) const noexcept;
};

} // namespace gtrader::execution_flow
