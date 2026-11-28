#pragma once

#include <gtrader/contracts/market_reference_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <sys/types.h>
#include <utility>

namespace gtrader::market_reference {

struct MarketReferenceCutV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},byte_length{};
  std::uint32_t prefix_crc{};
  std::uint64_t publication_sequence{};
  contracts::MarketReferenceV1 reference;
};

class TrustedMarketReferenceCutV1 {
  MarketReferenceCutV1 evidence_;
  explicit TrustedMarketReferenceCutV1(MarketReferenceCutV1 evidence)
      :evidence_(std::move(evidence)) {}
  friend class DurableMarketReferenceV1;
public:
  TrustedMarketReferenceCutV1()=default;
  [[nodiscard]] const MarketReferenceCutV1& evidence() const noexcept {
    return evidence_;
  }
};

enum class ReferencePublishStatusV1 : std::uint8_t {
  Published,Replay,Conflict,Gap,Invalid,Unavailable,IoError
};

class DurableMarketReferenceV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::optional<MarketReferenceCutV1> current_;
  std::function<int(int)> sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  void fail() noexcept;

public:
  explicit DurableMarketReferenceV1(
      std::filesystem::path path,
      std::function<int(int)> sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={},
      std::optional<TrustedMarketReferenceCutV1> expected=std::nullopt);
  ~DurableMarketReferenceV1();
  DurableMarketReferenceV1(const DurableMarketReferenceV1&)=delete;
  DurableMarketReferenceV1& operator=(const DurableMarketReferenceV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] ReferencePublishStatusV1 publish(
      std::uint64_t publication_sequence,
      const contracts::MarketReferenceV1& reference);
  [[nodiscard]] std::optional<TrustedMarketReferenceCutV1> current() const;
  [[nodiscard]] static std::optional<MarketReferenceCutV1> recover_current(
      const std::filesystem::path& path);
  [[nodiscard]] static std::optional<MarketReferenceCutV1> recover_historical(
      const std::filesystem::path& path,std::uint64_t publication_sequence);
  [[nodiscard]] static std::optional<TrustedMarketReferenceCutV1> recover_current(
      const std::filesystem::path& path,
      const TrustedMarketReferenceCutV1& expected);
  [[nodiscard]] static std::optional<TrustedMarketReferenceCutV1> recover_trusted(
      const std::filesystem::path& path);
  [[nodiscard]] static bool verify_current(
      const TrustedMarketReferenceCutV1& cut);
  [[nodiscard]] static bool verify_historical(const MarketReferenceCutV1& cut);
  [[nodiscard]] static bool verify_historical(
      const TrustedMarketReferenceCutV1& cut) {
    return verify_historical(cut.evidence());
  }
  [[nodiscard]] static std::optional<TrustedMarketReferenceCutV1>
  reconcile_uncertain(
      const std::filesystem::path& path,
      const TrustedMarketReferenceCutV1& trusted_prior);
};

} // namespace gtrader::market_reference
