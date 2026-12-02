#pragma once

#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::settlement {

enum class SettlementInboxStatusV1 { Committed, Replay, Conflict, Unavailable };
enum class SettlementInboxOpenModeV1 { CreateNew, RecoverExisting };

struct SettlementInboxResultV1 {
  SettlementInboxStatusV1 status{SettlementInboxStatusV1::Unavailable};
  std::optional<std::array<std::uint64_t,4>> checkpoint_cut;
};

class DurableSettlementInboxV1 : private runtime::ForkBoundOwnerV1 {
  using Bytes = std::vector<std::uint8_t>;

  std::filesystem::path path_;
  std::array<std::uint64_t,2> checkpoint_identity_;
  std::function<int(int)> before_sync_;
  int descriptor_{-1};
  bool ready_{};
  Bytes committed_;
  // Byte range of the canonical payload for each accepted GPC2 offset.
  std::map<std::uint64_t,std::pair<std::size_t,std::size_t>> receipts_;
  std::vector<SettlementExecutionLineV1> latest_lines_;

  [[nodiscard]] bool sync(int descriptor) const;
  [[nodiscard]] bool matches_disk() const;
  [[nodiscard]] bool open_file(std::uint64_t consumer_id,bool created);

public:
  DurableSettlementInboxV1(std::filesystem::path path,
      std::uint64_t consumer_id,
      std::array<std::uint64_t,2> checkpoint_identity,
      SettlementInboxOpenModeV1 mode=SettlementInboxOpenModeV1::RecoverExisting,
      std::function<int(int)> before_sync={});
  ~DurableSettlementInboxV1();
  DurableSettlementInboxV1(const DurableSettlementInboxV1&)=delete;
  DurableSettlementInboxV1& operator=(const DurableSettlementInboxV1&)=delete;

  [[nodiscard]] SettlementInboxResultV1 deliver(
      const SettlementFactHandoffV1& handoff);
  [[nodiscard]] std::optional<std::vector<SettlementExecutionLineV1>>
  latest_lines() const;
};

} // namespace gtrader::settlement
