#pragma once

#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace gtrader::execution_projection { class CausalSettlementEvidenceBatchV1; }

namespace gtrader::settlement {

enum class SettlementInboxStatusV1 { Committed, Replay, Conflict, Unavailable };
enum class SettlementInboxOpenModeV1 { CreateNew, RecoverExisting };

struct SettlementInboxResultV1 {
  SettlementInboxStatusV1 status{SettlementInboxStatusV1::Unavailable};
  std::optional<std::array<std::uint64_t,4>> checkpoint_cut;
};

struct CausalSettlementInboxSourceV1 {
  execution::IngressStreamV1 stream;
  execution::IngressFileIdentityV1 file;
  CausalSettlementInboxSourceV1(execution::IngressStreamV1 stream,
      execution::IngressFileIdentityV1 file) noexcept :stream(stream),file(file) {}
};

struct CausalSettlementInboxResultV1 {
  SettlementInboxStatusV1 status{SettlementInboxStatusV1::Unavailable};
  std::optional<trading_sim::Grc2IngressCutV1> source_cut;
};

class DurableSettlementInboxV1 : private runtime::ForkBoundOwnerV1 {
  using Bytes = std::vector<std::uint8_t>;

  std::filesystem::path path_;
  std::array<std::uint64_t,2> checkpoint_identity_;
  std::optional<CausalSettlementInboxSourceV1> causal_source_;
  std::function<int(int)> before_sync_;
  int descriptor_{-1};
  bool ready_{};
  Bytes committed_;
  // Byte range of the canonical payload for each accepted source cut offset.
  std::map<std::uint64_t,std::pair<std::size_t,std::size_t>> receipts_;
  std::vector<SettlementExecutionLineV1> latest_lines_;

  [[nodiscard]] bool sync(int descriptor) const;
  [[nodiscard]] bool matches_disk() const;
  void open_inbox(std::uint64_t consumer_id,SettlementInboxOpenModeV1 mode);
  [[nodiscard]] bool open_file(std::uint64_t consumer_id,bool created);
  [[nodiscard]] bool preserves_causal_prefix(std::span<const std::uint8_t> body) const;
  [[nodiscard]] SettlementInboxStatusV1 commit_view(std::uint64_t cut_offset,
      const Bytes& body,const std::vector<SettlementExecutionLineV1>& lines);

public:
  DurableSettlementInboxV1(std::filesystem::path path,
      std::uint64_t consumer_id,
      std::array<std::uint64_t,2> checkpoint_identity,
      SettlementInboxOpenModeV1 mode=SettlementInboxOpenModeV1::RecoverExisting,
      std::function<int(int)> before_sync={});
  DurableSettlementInboxV1(std::filesystem::path path,std::uint64_t consumer_id,
      CausalSettlementInboxSourceV1 source,
      SettlementInboxOpenModeV1 mode=SettlementInboxOpenModeV1::RecoverExisting,
      std::function<int(int)> before_sync={});
  ~DurableSettlementInboxV1();
  DurableSettlementInboxV1(const DurableSettlementInboxV1&)=delete;
  DurableSettlementInboxV1& operator=(const DurableSettlementInboxV1&)=delete;

  [[nodiscard]] SettlementInboxResultV1 deliver(
      const SettlementFactHandoffV1& handoff);
  [[nodiscard]] CausalSettlementInboxResultV1 deliver(
      const execution_projection::CausalSettlementEvidenceBatchV1& evidence);
  [[nodiscard]] std::optional<std::vector<SettlementExecutionLineV1>>
  latest_lines() const;
};

} // namespace gtrader::settlement
