#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>
#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace gtrader::oms { class DurableReservationLedger; }

namespace gtrader::risk {

struct QuantityRiskScopeV1 {
  std::uint64_t tenant_id{},account_id{},instrument_id{};
  auto operator<=>(const QuantityRiskScopeV1&) const = default;
};

struct AdmissionV1 {
  std::uint64_t token{};
  std::uint64_t command_id{};
  contracts::ExecutionIntentV1 intent{};
};
struct BoundRiskAdmissionV1 {
  AdmissionV1 admission{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
};

struct RiskScopeLiabilityV1 {
  QuantityRiskScopeV1 scope{};
  std::uint64_t maximum_lots{},reserved_lots{};
};
struct RiskTokenLiabilityV1 {
  AdmissionV1 admission{};
  std::uint64_t remaining_lots{},cancelled_pending_late_fill{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
  std::optional<contracts::ExternalCancelConfirmedV1> cancel_fact;
};
struct RiskLiabilitySnapshotV1 {
  std::vector<RiskScopeLiabilityV1> scopes;
  std::vector<RiskTokenLiabilityV1> tokens;
};

enum class AdmissionStatusV1 : std::uint8_t {
  Accepted, Replay, Invalid, MissingLimit, LimitExceeded,
  IdempotencyConflict, DurabilityError, CorrectionPending
};
struct AdmissionResultV1 {
  AdmissionStatusV1 status{AdmissionStatusV1::Invalid};
  std::optional<AdmissionV1> admission;
};
enum class ConsumeStatusV1 : std::uint8_t {
  Applied, Replay, Invalid, MissingAdmission, Overfill,
  IdempotencyConflict, UnconfirmedFact, ScopeMismatch, DurabilityError
};
enum class CancelStatusV1 : std::uint8_t {
  Applied, Replay, Invalid, MissingAdmission, ScopeMismatch,
  StaleResidual, IdempotencyConflict, UnconfirmedFact, DurabilityError
};
enum class RiskCorrectionStatusV1 : std::uint8_t {
  Applied, Replay, Invalid, MissingFill, ScopeMismatch,
  IdempotencyConflict, Overfill, DurabilityError, EvidenceUnavailable
};

class RiskAdmissionAuthorityV1 {
public:
  virtual ~RiskAdmissionAuthorityV1()=default;
  [[nodiscard]] virtual bool verifies(const AdmissionV1& admission,
      const contracts::ExecutionIntentV1& intent) const=0;
  [[nodiscard]] virtual bool bind_route(std::uint64_t token,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id)=0;
  [[nodiscard]] virtual bool oms_consistent(
      const oms::DurableReservationLedger& oms) const=0;
};

// Single-thread process-local lot capacity only. No currency, notional,
// margin or durable recovery. A token is valid only while this ledger
// confirms its scope.
class QuantityRiskLedgerV1 : public RiskAdmissionAuthorityV1 {
  friend class DurableQuantityRiskLedgerV1;
  [[nodiscard]] ConsumeStatusV1 consume_confirmed_fill(
      std::uint64_t token,const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& ingress,
      const execution::IngressReconciliationVerifierV1* verifier);
  [[nodiscard]] ConsumeStatusV1 verify_fill_reservation(
      std::uint64_t token,const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& ingress,
      const execution::IngressReconciliationVerifierV1* verifier) const;
  struct Limit { std::uint64_t maximum{},reserved{}; };
  struct Attempt {
    contracts::ExecutionIntentV1 intent{};
    AdmissionResultV1 result{};
  };
  struct Active {
    AdmissionV1 admission{};
    std::uint64_t remaining{};
    std::uint64_t cancelled_pending_late_fill{};
    std::optional<contracts::ExternalCancelConfirmedV1> cancel_fact;
    std::uint64_t order_id{},order_revision{},reservation_id{};
  };
  std::map<QuantityRiskScopeV1,Limit> limits_;
  std::map<std::pair<std::uint64_t,std::uint64_t>,Attempt> attempts_;
  std::map<std::pair<std::uint64_t,std::uint64_t>,
           std::uint64_t> intent_commands_;
  std::map<std::uint64_t,Active> active_;
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,
           std::pair<std::uint64_t,std::uint64_t>> fills_;
  using ScopedIdentity=std::tuple<std::uint64_t,std::uint64_t,
                                  std::uint64_t,std::uint64_t>;
  struct FillEvidence {
    execution::TradeReportV1 report{};
    execution::IngressStreamV1 stream{};
  };
  std::map<ScopedIdentity,FillEvidence> fill_evidence_;
  struct CorrectionState {
    execution::ExecutionCorrectionV2 event{};
    std::uint64_t oms_command_id{};
    execution::TradeReportV1 original{};
    execution::IngressStreamV1 original_stream{};
  };
  std::map<ScopedIdentity,CorrectionState> corrections_;
  std::map<ScopedIdentity,ScopedIdentity> corrected_executions_;
  std::uint64_t next_token_{1};
  [[nodiscard]] ConsumeStatusV1 consume_verified_fill(
      std::uint64_t token,const execution::TradeReportV1& report,
      const execution::IngressStreamV1& stream);

public:
  [[nodiscard]] bool set_limit(QuantityRiskScopeV1 scope,
                               std::uint64_t maximum);
  [[nodiscard]] AdmissionResultV1 admit(
      std::uint64_t command_id,
      const contracts::ExecutionIntentV1& intent);
  [[nodiscard]] bool verifies(const AdmissionV1& admission,
      const contracts::ExecutionIntentV1& intent) const override;
  [[nodiscard]] bool bind_route(std::uint64_t token,std::uint64_t order_id,
      std::uint64_t order_revision,
      std::uint64_t reservation_id) override;
  [[nodiscard]] bool route_matches(std::uint64_t token,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id) const;
  [[nodiscard]] std::vector<BoundRiskAdmissionV1> bound_admissions() const;
  [[nodiscard]] RiskLiabilitySnapshotV1 liabilities_snapshot() const;
  // nullopt means the scoped identity exists with a different token/lots.
  [[nodiscard]] std::optional<bool> fill_match(
      std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t lots) const;
  [[nodiscard]] bool oms_consistent(
      const oms::DurableReservationLedger& oms) const override;
  [[nodiscard]] ConsumeStatusV1 consume_fill(
      std::uint64_t token,const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& ingress);
  // Process-local liability transition. Durable binding is owned by GRK.
  [[nodiscard]] RiskCorrectionStatusV1 apply_correction(
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::IngressStreamV1& original_stream,
      const execution::ExecutionCorrectionV2& correction,
      std::uint64_t oms_command_id);
  [[nodiscard]] CancelStatusV1 transfer_cancel(
      std::uint64_t token,
      const contracts::ExternalCancelConfirmedV1& fact);
  [[nodiscard]] bool cancel_transferred(std::uint64_t token) const;
  [[nodiscard]] std::uint64_t reserved_lots(QuantityRiskScopeV1 scope) const;
};

} // namespace gtrader::risk
