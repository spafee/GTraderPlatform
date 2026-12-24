#pragma once

#include <gtrader/ems/gro2_frame_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>
#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace gtrader::ems {
struct Gro2UnknownEvidenceV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},ready_offset{},unknown_offset{};
  Gro2RecordV1 ready{},unknown{};
};
}

namespace gtrader::execution_projection {

struct Grc2SettlementRouteEvidenceV1 {
  trading_sim::Grc2JournalAckV1 causal;
  ems::Gro2UnknownEvidenceV1 gro2;
  strategy_sim::DurableCandidateReceiptV1 decision;
};

struct CausalSettlementFillEvidenceV1 {
  execution::TradeReportV1 report;
  execution::AsyncIngressSourceCutV1 source;
  Grc2SettlementRouteEvidenceV1 route;
};

using CausalCorrectionEvidenceV1=
    std::vector<risk::DurableCorrectionPublicationEvidenceV1>;

struct CausalSettlementPositionV1 {
  std::uint64_t tenant_id{},account_id{},instrument_id{};
  std::int64_t lots{};
  bool operator==(const CausalSettlementPositionV1&) const = default;
};

// As-of evidence for one recovered GRC2 partition. Only successful causal
// recovery can issue it. Delivery and a durable consumer ACK are separate.
class CausalSettlementEvidenceBatchV1 {
  trading_sim::Grc2JournalBindingV1 binding_{};
  trading_sim::Grc2IngressCutV1 source_cut_{};
  std::filesystem::path ingress_path_,grc2_path_,source_witness_path_;
  std::filesystem::path manifest_path_,registry_path_;
  std::vector<execution::IngressClassifiedPrefixCutV1> prefixes_;
  std::vector<CausalSettlementFillEvidenceV1> fills_;
  std::shared_ptr<const CausalCorrectionEvidenceV1> corrections_;
  std::vector<CausalSettlementPositionV1> positions_;
  CausalSettlementEvidenceBatchV1()=default;

public:
  [[nodiscard]] const auto& binding() const noexcept { return binding_; }
  [[nodiscard]] const auto& source_cut() const noexcept { return source_cut_; }
  [[nodiscard]] const auto& ingress_path() const noexcept { return ingress_path_; }
  [[nodiscard]] const auto& grc2_path() const noexcept { return grc2_path_; }
  [[nodiscard]] const auto& source_witness_path() const noexcept {
    return source_witness_path_;
  }
  [[nodiscard]] const auto& manifest_path() const noexcept { return manifest_path_; }
  [[nodiscard]] const auto& registry_path() const noexcept { return registry_path_; }
  // Exact classified boundaries in producer sequence order. Several raw
  // events can share one boundary; no interior boundary is synthesized.
  [[nodiscard]] std::span<const execution::IngressClassifiedPrefixCutV1>
      prefixes() const noexcept { return prefixes_; }
  [[nodiscard]] std::span<const CausalSettlementFillEvidenceV1> fills() const noexcept {
    return fills_;
  }
  [[nodiscard]] std::span<const risk::DurableCorrectionPublicationEvidenceV1>
      corrections() const noexcept {
    return corrections_ ? std::span{*corrections_} :
        std::span<const risk::DurableCorrectionPublicationEvidenceV1>{};
  }
  [[nodiscard]] std::span<const CausalSettlementPositionV1> positions() const noexcept {
    return positions_;
  }
};

} // namespace gtrader::execution_projection
