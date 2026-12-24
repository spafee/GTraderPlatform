#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <gtrader/oms/reservation_ledger.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>

namespace gtrader::oms {

enum class OmsRecoveryStatus : std::uint8_t {
  Ready, RecoveredTornTail, Missing, WriterBusy, IoError, CorruptJournal,
  UnsupportedVersion, ReplayConflict
};
enum class DurableReservationOpenMode : std::uint8_t {
  CreateIfMissing, RecoverExisting, InspectArchive
};

// Offline single-writer command/result journal. All mutations must use this
// wrapper; the underlying process-local ledger is never exposed mutably.
class DurableReservationLedger : private runtime::ForkBoundOwnerV1 {
  using Arguments = std::array<std::uint64_t, 20>;
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  bool read_only_{};
  OmsRecoveryStatus recovery_status_{OmsRecoveryStatus::IoError};
  ReservationLedger ledger_;
  std::uint64_t observed_size_{};
  runtime::JournalCrc32V1 observed_crc_;
  mutable std::mutex operation_mutex_;

  void fail(OmsRecoveryStatus status) noexcept;
  void recover();
  [[nodiscard]] Status dispatch(std::uint8_t type, const Arguments& args);
  [[nodiscard]] Status execute_and_log(std::uint8_t type,
                                       const Arguments& args);

public:
  explicit DurableReservationLedger(std::filesystem::path path,
      DurableReservationOpenMode mode=
          DurableReservationOpenMode::CreateIfMissing);
  ~DurableReservationLedger();
  DurableReservationLedger(const DurableReservationLedger&) = delete;
  DurableReservationLedger& operator=(const DurableReservationLedger&) = delete;

  // Fixed during construction. Historical commands can only be replayed.
  [[nodiscard]] bool read_only() const noexcept { return read_only_; }
  [[nodiscard]] bool healthy() const noexcept {
    std::lock_guard lock(operation_mutex_);
    return healthy_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  // Local observed journal cut; not a consumer checkpoint or upstream ACK.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>> journal_position()
      const noexcept;
  // Exact disk prefix backing the command/result state recovered by this writer.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
  validated_journal_cut() const noexcept;
  [[nodiscard]] OmsRecoveryStatus recovery_status() const noexcept {
    std::lock_guard lock(operation_mutex_);
    return recovery_status_;
  }
  [[nodiscard]] std::optional<View> snapshot(std::uint64_t tenant,
                                              std::uint64_t order) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.snapshot(tenant, order);
  }
  [[nodiscard]] std::optional<ReservationView> snapshot_hold(
      std::uint64_t tenant, std::uint64_t reservation) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.snapshot_hold(tenant, reservation);
  }
  [[nodiscard]] bool external_fill_recorded(
      std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t reservation,std::uint64_t lots) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ &&
           ledger_.external_fill_recorded(tenant,venue,session,
               execution_id,reservation,lots);
  }
  [[nodiscard]] std::optional<bool> external_fill_match(
      std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t reservation,std::uint64_t lots) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.external_fill_match(tenant,venue,session,
        execution_id,reservation,lots);
  }
  [[nodiscard]] std::optional<bool> external_fill_order_match(
      std::uint64_t tenant,std::uint64_t venue,std::uint64_t session,
      std::uint64_t execution_id,std::uint64_t order_id,
      std::uint64_t revision,std::uint64_t account,
      std::uint64_t instrument,Side side) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.external_fill_order_match(tenant,venue,session,
        execution_id,order_id,revision,account,instrument,side);
  }
  [[nodiscard]] std::optional<bool> command_id_used(
      std::uint64_t tenant,std::uint64_t command_id) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.command_id_used(tenant,command_id);
  }
  [[nodiscard]] std::optional<bool> command_matches_external_fill(
      std::uint64_t tenant,std::uint64_t command_id,
      std::uint64_t venue,std::uint64_t session,
      std::uint64_t reservation,std::uint64_t execution_id,
      std::uint64_t lots) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.command_matches_external_fill(tenant,command_id,
        venue,session,reservation,execution_id,lots);
  }
  [[nodiscard]] bool pair_fill_recorded(std::uint64_t command_id,
      std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res,
      std::uint64_t buy_exec,std::uint64_t sell_exec,
      std::uint64_t lots) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ && ledger_.pair_fill_recorded(command_id,tenant,
        buy_res,sell_res,buy_exec,sell_exec,lots);
  }

  Status add(const Order& order);
  Status reserve_external(std::uint64_t command_id, std::uint64_t tenant,
                          std::uint64_t order, std::uint64_t revision,
                          std::uint64_t reservation, std::uint64_t lots);
  // Reject legacy callers before allocating a hold or appending a command.
  Status reserve_crossing_external(std::uint64_t,std::uint64_t,std::uint64_t,
      std::uint64_t,std::uint64_t,std::uint64_t,ExternalRouteKindV1,
      std::uint64_t) noexcept { return Status::Invalid; }
  [[nodiscard]] std::optional<ExternalRouteChoiceV1> external_route_choice(
      std::uint64_t tenant,std::uint64_t reservation) const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.external_route_choice(tenant,reservation);
  }
  [[nodiscard]] bool crossing_route_progress_matches(
      std::uint64_t tenant,std::uint64_t reservation,std::uint64_t order,
      std::uint64_t revision,std::uint64_t account,std::uint64_t venue,
      std::uint64_t instrument,Side side,std::uint64_t initial_lots) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ && ledger_.crossing_route_progress_matches(tenant,
        reservation,order,revision,account,venue,instrument,side,
        initial_lots);
  }
  [[nodiscard]] std::optional<std::vector<ScopedExternalRouteChoiceV1>>
  crossing_external_choices() const {
    std::lock_guard lock(operation_mutex_);
    if (!healthy_) return std::nullopt;
    return ledger_.crossing_external_choices();
  }
  Status reserve_pair(std::uint64_t command_id, std::uint64_t tenant,
                      std::uint64_t buy, std::uint64_t buy_revision,
                      std::uint64_t sell, std::uint64_t sell_revision,
                      std::uint64_t buy_res, std::uint64_t sell_res,
                      std::uint64_t lots);
  Status release_external(std::uint64_t command_id, std::uint64_t tenant,
                          std::uint64_t reservation);
  Status release_pair(std::uint64_t command_id, std::uint64_t tenant,
                      std::uint64_t buy_res, std::uint64_t sell_res);
  Status cancel_available(std::uint64_t command_id, std::uint64_t tenant,
                          std::uint64_t order, std::uint64_t revision,
                          std::uint64_t lots);
  Status apply_pair_fill(std::uint64_t command_id, std::uint64_t tenant,
                         std::uint64_t buy_res, std::uint64_t sell_res,
                         std::uint64_t buy_exec, std::uint64_t sell_exec,
                         std::uint64_t lots);
  Status request_cancel_pair(std::uint64_t command_id, std::uint64_t tenant,
                             std::uint64_t buy_res, std::uint64_t sell_res);
  Status confirm_cancel_pair(std::uint64_t command_id, std::uint64_t tenant,
                             std::uint64_t buy_res, std::uint64_t sell_res);
  Status request_cancel_external(std::uint64_t command_id,
                                 std::uint64_t tenant,
                                 std::uint64_t reservation);
  Status apply_external_fill(std::uint64_t command_id,
                             std::uint64_t tenant,
                             std::uint64_t reservation,
                             std::uint64_t execution_id,
                             std::uint64_t lots);
  Status apply_external_fill_v2(std::uint64_t command_id,
                               std::uint64_t tenant,std::uint64_t venue,
                               std::uint64_t session,std::uint64_t reservation,
                               std::uint64_t execution_id,std::uint64_t lots);
  Status reverse_external_fill(std::uint64_t command_id,
                               std::uint64_t tenant,
                               std::uint64_t execution_id,
                               std::uint64_t correction_id,
                               std::uint64_t lots);
  Status reverse_external_fill_v2(std::uint64_t command_id,
                                 std::uint64_t tenant,std::uint64_t venue,
                                 std::uint64_t session,
                                 std::uint64_t execution_id,
                                 std::uint64_t correction_id,
                                 std::uint64_t lots);
  Status replace_external_fill_v2(
      std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t original_lots,
      std::int64_t original_price_ticks,
      const contracts::ReplacementTradeV2& replacement);
  [[nodiscard]] bool external_replacement_recorded(
      std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t original_lots,
      std::int64_t original_price_ticks,
      const contracts::ReplacementTradeV2& replacement) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ && ledger_.external_replacement_recorded(
        command_id,tenant,venue,session,execution_id,correction_id,
        original_lots,original_price_ticks,replacement);
  }
  [[nodiscard]] bool external_reverse_recorded(
      std::uint64_t tenant,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t lots,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t account,std::uint64_t venue,
      std::uint64_t instrument,Side side,
      std::uint64_t session=0) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ && ledger_.external_reverse_recorded(
        tenant,execution_id,correction_id,lots,order_id,order_revision,
        account,venue,instrument,side,session);
  }
  [[nodiscard]] bool external_reverse_command_recorded(
      std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t venue,std::uint64_t session,
      std::uint64_t execution_id,std::uint64_t correction_id,
      std::uint64_t lots) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ && ledger_.external_reverse_command_recorded(
        command_id,tenant,venue,session,execution_id,correction_id,lots);
  }
  Status confirm_cancel_external(std::uint64_t command_id,
                                 std::uint64_t tenant,
                                 std::uint64_t reservation);
  Status confirm_cancel_external_v2(std::uint64_t command_id,
      const contracts::ExternalCancelConfirmedV1& fact);
  [[nodiscard]] bool command_matches_external_cancel(
      std::uint64_t command_id,
      const contracts::ExternalCancelConfirmedV1& fact) const {
    std::lock_guard lock(operation_mutex_);
    return healthy_ &&
        ledger_.command_matches_external_cancel(command_id,fact);
  }
};

} // namespace gtrader::oms
