#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace gtrader::crossing {

struct AuthorizedPairV1 {
  std::uint64_t tenant_id{};
  std::uint64_t account_a{};
  std::uint64_t account_b{};
  std::uint64_t venue_id{};
  std::uint64_t instrument_id{};
};

// This snapshot must come from an independently approved compliance service.
// A populated allowlist alone is not evidence of regulatory permission.
struct PolicySnapshotV1 {
  std::uint64_t version{};
  std::vector<AuthorizedPairV1> permitted_pairs;
};

// The price must be supplied by a separately governed price-validation system.
// This POC only checks whether it satisfies both limit prices.
struct ReferencePriceV1 {
  std::uint64_t venue_id{};
  std::uint64_t instrument_id{};
  std::int64_t price_ticks{};
  std::uint64_t snapshot_id{};
  std::uint64_t approved_policy_version{};
};

enum class Decision : std::uint8_t {
  Candidate,
  InvalidInput,
  ScopeMismatch,
  SameAccount,
  InstrumentMismatch,
  SameSide,
  RiskNotAdmitted,
  UnauthorizedPair,
  InvalidReferencePrice,
  NotMarketable
};

// This is a non-executable proposal, NOT a trade or settlement instruction.
// The tuple below is a stable idempotency scope for subsequent admission.
struct ProposalV1 {
  runtime::EventEnvelopeV1 audit_envelope;
  std::uint64_t tenant_id{};
  std::uint64_t buy_account_id{};
  std::uint64_t sell_account_id{};
  std::uint64_t venue_id{};
  std::uint64_t instrument_id{};
  std::uint64_t buy_intent_id{};
  std::uint64_t sell_intent_id{};
  std::uint64_t quantity_lots{};
  std::int64_t reference_price_ticks{};
  std::uint64_t price_snapshot_id{};
  std::uint64_t policy_version{};
};

struct Result {
  Decision decision{Decision::InvalidInput};
  std::optional<ProposalV1> proposal;
};

// Pure, deterministic matching-eligibility check. Does not reserve quantities,
// submit orders, produce fills, mutate an order book or debit risk limits.
[[nodiscard]] Result propose(
    const contracts::ExecutionIntentV1& first,
    const contracts::ExecutionIntentV1& second,
    const PolicySnapshotV1& policy,
    const ReferencePriceV1& reference,
    const runtime::EventEnvelopeV1& audit_envelope);

} // namespace gtrader::crossing
