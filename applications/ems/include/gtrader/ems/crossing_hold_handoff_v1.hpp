#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::ems {

// CHH1 is an immutable offline proof shared by the GRO1 and GRO2 adapters.
// The eight cuts are OMJ, GRK, GTS, GTM, GTB, GIR, buy GTW and sell GTW.
struct CrossingHoldHandoffPayloadV1 {
  std::uint64_t plan_id{},tenant{},reservation{},route_kind{},risk_token{};
  std::uint64_t order_id{},order_revision{},lots{},side{},price_ticks{};
  std::uint64_t venue_session{},account{},venue{},instrument{};
  std::array<std::uint64_t,4> external_stream{};
  std::array<std::array<std::uint64_t,5>,8> cuts{};
  std::array<std::uint64_t,6> route_owner{};
  constexpr bool operator==(const CrossingHoldHandoffPayloadV1&) const
      noexcept = default;
};

using CrossingHoldHandoffWitnessV1=std::array<std::uint64_t,5>;

[[nodiscard]] std::filesystem::path crossing_hold_handoff_path_v1(
    const std::filesystem::path& gro1_path,std::uint64_t plan_id);

class CrossingHoldHandoffV1 {
public:
  [[nodiscard]] static std::optional<std::array<std::uint64_t,5>>
  capture_file_cut(const std::filesystem::path& path);
  [[nodiscard]] static bool verify_file_prefix(
      const std::filesystem::path& path,
      const std::array<std::uint64_t,5>& cut);
  [[nodiscard]] static std::optional<CrossingHoldHandoffWitnessV1> publish(
      const std::filesystem::path& path,
      const CrossingHoldHandoffPayloadV1& payload);
  [[nodiscard]] static std::optional<CrossingHoldHandoffPayloadV1> read(
      const std::filesystem::path& path,
      const CrossingHoldHandoffWitnessV1& witness);
};

} // namespace gtrader::ems
