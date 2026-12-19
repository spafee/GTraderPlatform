#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace gtrader::execution {

class ExecutionIngressJournal;

// A normalized venue trade report. This is an in-process C++ contract, not a
// durable or network schema. Quantities are instrument-defined integer lots;
// prices are instrument-defined integer ticks.
struct TradeReportV1 {
  runtime::EventEnvelopeV1 envelope{};
  std::uint64_t execution_id{};
  std::uint64_t order_id{};
  std::uint64_t order_revision{};
  std::uint64_t account_id{};
  std::uint64_t venue_session_id{};
  std::uint64_t venue_id{};
  std::uint64_t instrument_id{};
  contracts::Side side{};
  std::uint64_t quantity_lots{};
  std::int64_t price_ticks{};
};

enum class AppendStatus : std::uint8_t {
  Added,
  Replay,
  Invalid,
  OutOfOrder,
  SequenceGap,
  IdentityConflict,
  ExecutionConflict
};

// Process-local immutable fact store for the first execution-ingress slice.
// The event map and both trade indexes advance together under mutex_.
class ExecutionFactLedger {
  friend class ExecutionIngressJournal;
  using EventKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t,
                              std::uint64_t>;
  using StreamKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
  using ExecutionKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t,
                                  std::uint64_t>;

  mutable std::mutex mutex_;
  std::map<EventKey, TradeReportV1> facts_;
  std::map<StreamKey, std::uint64_t> highest_sequences_;
  std::set<ExecutionKey> executions_;
  std::map<EventKey, contracts::ExternalCancelConfirmedV1> cancel_facts_;

  [[nodiscard]] static EventKey event_key(
      const runtime::EventEnvelopeV1& envelope) noexcept;
  [[nodiscard]] static StreamKey stream_key(
      const runtime::EventEnvelopeV1& envelope) noexcept;
  [[nodiscard]] static ExecutionKey execution_key(
      const TradeReportV1& report) noexcept;
  [[nodiscard]] static bool valid(const TradeReportV1& report) noexcept;
  [[nodiscard]] static bool identical(const TradeReportV1& left,
                                     const TradeReportV1& right) noexcept;
  void clear();
  [[nodiscard]] bool has_execution(const TradeReportV1& report) const;
  [[nodiscard]] AppendStatus append_internal(const TradeReportV1& report,
                                             bool enforce_contiguity);
  [[nodiscard]] AppendStatus append_cancel_internal(
      const contracts::ExternalCancelConfirmedV1& fact);

public:
  [[nodiscard]] AppendStatus append(const TradeReportV1& report);

  [[nodiscard]] std::optional<TradeReportV1> find(
      const runtime::EventIdentityV1& identity) const;

  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] std::vector<TradeReportV1> snapshot() const;
  [[nodiscard]] std::vector<contracts::ExternalCancelConfirmedV1>
  cancel_snapshot() const;
};

} // namespace gtrader::execution
