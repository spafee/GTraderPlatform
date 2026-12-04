#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <vector>

namespace gtrader::ems {

enum class CrossingRouteKindV1 : std::uint8_t { Gro1=1, Gro2=2 };
enum class CrossingRouteOwnerOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class CrossingRouteOwnerStatusV1 : std::uint8_t {
  Ready, Missing, WriterBusy, Corrupt, UncertainTail, IoError
};
enum class CrossingRouteChoiceStatusV1 : std::uint8_t {
  Chosen, Replay, Conflict, Unavailable
};
struct CrossingRouteWitnessV1 {
  std::uint64_t tenant{},reservation{},plan_id{};
  CrossingRouteKindV1 kind{CrossingRouteKindV1::Gro1};
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t prefix_crc32{};
};
struct CrossingRouteRegistryIdentityV1 {
  std::uint64_t device{},inode{};
};

// One local single writer fixes the first route decision for each original
// OMS hold. A witness grants no Gateway send authority by itself.
class CrossingRouteOwnerV1 {
  using Frame=std::array<std::uint8_t,40>;
  struct Choice { CrossingRouteKindV1 kind; std::uint64_t plan_id; };
  std::filesystem::path path_;
  int fd_{-1};
  int owner_pid_{};
  CrossingRouteOwnerStatusV1 status_{CrossingRouteOwnerStatusV1::IoError};
  std::function<int(int)> sync_;
  mutable std::mutex operation_mutex_;
  std::vector<Frame> frames_;
  std::map<std::pair<std::uint64_t,std::uint64_t>,Choice> choices_;
  void recover();
  [[nodiscard]] bool bytes_match() const noexcept;
  [[nodiscard]] bool healthy_unlocked() const noexcept {
    return status_==CrossingRouteOwnerStatusV1::Ready && bytes_match();
  }
  [[nodiscard]] std::optional<CrossingRouteWitnessV1> capture_unlocked(
      std::uint64_t tenant,std::uint64_t reservation) const noexcept;
public:
  explicit CrossingRouteOwnerV1(std::filesystem::path path,
      CrossingRouteOwnerOpenModeV1 mode=
          CrossingRouteOwnerOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={},
      std::optional<CrossingRouteRegistryIdentityV1> expected={});
  ~CrossingRouteOwnerV1();
  CrossingRouteOwnerV1(const CrossingRouteOwnerV1&)=delete;
  CrossingRouteOwnerV1& operator=(const CrossingRouteOwnerV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept {
    std::lock_guard lock(operation_mutex_);
    return healthy_unlocked();
  }
  [[nodiscard]] CrossingRouteOwnerStatusV1 status() const noexcept {
    std::lock_guard lock(operation_mutex_);
    return status_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] CrossingRouteChoiceStatusV1 choose(std::uint64_t tenant,
      std::uint64_t reservation,CrossingRouteKindV1 kind,
      std::uint64_t plan_id);
  [[nodiscard]] std::optional<CrossingRouteWitnessV1> capture(
      std::uint64_t tenant,std::uint64_t reservation) const noexcept;
  [[nodiscard]] bool matches(const CrossingRouteWitnessV1& witness)
      const noexcept;
  // Historical witness remains valid when later holds append to this WAL.
  [[nodiscard]] bool matches_prefix(const CrossingRouteWitnessV1& witness)
      const noexcept;
};

} // namespace gtrader::ems
