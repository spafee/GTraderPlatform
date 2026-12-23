#pragma once
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <memory>

namespace gtrader::ems {

// Offline physical mirror. Independently pin this receipt together with the
// selected manifest. A protected replica never grants permission to publish.
struct Gro2ProtectedPayloadV1 {
  std::filesystem::path path;
  Gro2ArchiveFileIdV1 directory;
  Gro2PrefixCutV1 origin;
  struct stat installed;
};

// Accept only a full physical image matching the externally verified cut.
// Publish to a fresh name in a reserved, pre-existing storage directory.
// Unsupported backends refuse publication. No in-place mode or unseal API.
[[nodiscard]] std::optional<Gro2ProtectedPayloadV1> publish_gro2_protected_payload_v1(
    const std::filesystem::path& source,const Gro2PrefixCutV1& expected,
    const std::filesystem::path& destination);

[[nodiscard]] bool verify_gro2_protected_payload_v1(
    const Gro2ProtectedPayloadV1& receipt,const Gro2PrefixCutV1& expected);

// Register before the verifying read. Never drain a pending notification.
// The watch can only veto. It is not proof of availability of unread media.
class Gro2PayloadWatchV1 final {
  Gro2PrefixCutV1 origin_{};
  int queue_{-1},file_{-1},directory_{-1};
#if defined(__APPLE__)
  pid_t owner_{};
  std::vector<int> covered_;
#endif
  Gro2PayloadWatchV1()=default;
public:
  ~Gro2PayloadWatchV1();
  Gro2PayloadWatchV1(const Gro2PayloadWatchV1&)=delete;
  Gro2PayloadWatchV1& operator=(const Gro2PayloadWatchV1&)=delete;
  [[nodiscard]] static std::unique_ptr<Gro2PayloadWatchV1> bind(
      const Gro2ProtectedPayloadV1&,const Gro2PrefixCutV1&);
  [[nodiscard]] bool matches_replica(const Gro2SegmentArchiveV1&) const noexcept;
  // Called only by the storage worker at startup and once per new seal.
  // Use the same queue, so a notification on any retained file vetoes all.
  [[nodiscard]] bool cover(const std::filesystem::path&,const Gro2PrefixCutV1&);
  [[nodiscard]] bool unchanged() const noexcept;
};

} // namespace gtrader::ems
