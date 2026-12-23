#pragma once
#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include <atomic>
#include <memory>
#include <mutex>
#include <chrono>

namespace gtrader::execution_projection {
namespace detail {
class RoutePublicationGateV1;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
enum class AdmissionPause { Off, Requested, Entered };
inline std::atomic<AdmissionPause> admission_pause{AdmissionPause::Off};
#endif
}

// The offline supervisor pins a fresh permit outside the route directory.
// One owner start consumes it even on failure. No implicit reissue on restart.
struct RouteStartPermitV1 {
  std::filesystem::path path;
  ems::Gro2ArchiveFileIdV1 file{};
  std::uint64_t serial{};
  // Independently approved G2H1 bytes, never learned from the recovering route.
  std::array<std::uint8_t,232> approved_witness{};
};

// A one-way veto for one externally approved local start. The supervisor
// gives the reporter to the provider and closes all other reporter copies.
// A quiet endpoint is never a certificate of storage health.
class RouteStorageMonitorV1 final {
  // Separate endpoints and independently provisioned names. The provider
  // never opens a path supplied by a request.
  struct Coverage {
    int socket{-1};
    std::uint64_t next{},segment_bytes{},checks{};
    int reply_ms{};
    std::shared_ptr<detail::RoutePublicationGateV1> gate;
    std::filesystem::path source,replica;
    ems::Gro2PrefixCutV1 original{},copy{};
    explicit Coverage(const ems::Gro2SplitSnapshotV1&);
    ~Coverage();
    Coverage(const Coverage&)=delete;
    Coverage& operator=(const Coverage&)=delete;
    [[nodiscard]] std::filesystem::path path() const;
    [[nodiscard]] bool accepts(const ems::Gro2PrefixCutV1&) const noexcept;
  };
public:
  class Reporter final {
    friend class RouteStorageMonitorV1;
    int socket_{-1},fence_{-1},pulse_{-1};
    std::int64_t last_ns_{},timeout_ns_{};
    std::unique_ptr<Coverage> coverage_;
    std::unique_ptr<ems::Gro2PayloadWatchV1> watch_;
    [[nodiscard]] bool live() const noexcept;
    [[nodiscard]] bool inspect();
    bool sent_{};
    Reporter()=default;
  public:
    ~Reporter();
    Reporter(const Reporter&)=delete;
    Reporter& operator=(const Reporter&)=delete;
    // Once, in the provider process, before the first renewal. Subsequent
    // renewals poll this same watch and service one pending registration.
    [[nodiscard]] bool arm(const ems::Gro2ProtectedPayloadV1&);
    [[nodiscard]] std::uint64_t registered() const noexcept {
      return coverage_ ? coverage_->next : 0;
    }
    [[nodiscard]] std::uint64_t checks() const noexcept {
      return coverage_ ? coverage_->checks : 0;
    }
    // Serialized provider only. Wake for a request or the next periodic
    // inspection. A wakeup does not inspect, acknowledge or extend the lease.
    [[nodiscard]] bool wait_for_request(std::chrono::milliseconds maximum) noexcept;
    // Leased channels only. Call after a successful provider check.
    // An expired interval cannot be repaired with a late heartbeat.
    [[nodiscard]] bool renew() noexcept;
    // Serialized provider only. False means the fence is unconfirmed.
    // Retry until true or keep the range isolated. There is no reset.
    [[nodiscard]] bool report() noexcept;
  };
  class Receiver final {
    friend class RouteStorageMonitorV1;
    friend class RouteStorageFaultV1;
    int socket_{-1},fence_{-1},pulse_{-1};
    std::int64_t last_ns_{},timeout_ns_{};
    // Concurrent start attempts may inspect a shared signal before the
    // permit's single-consumer check. Serialize the datagram cursor.
    std::mutex pulses_;
    pid_t owner_{};
    RouteStartPermitV1 permit_;
    std::unique_ptr<Coverage> coverage_;
    [[nodiscard]] bool cover(const std::filesystem::path&,const ems::Gro2PrefixCutV1&);
    explicit Receiver(const RouteStartPermitV1& permit):permit_(permit) {}
    [[nodiscard]] bool connected() noexcept;
    [[nodiscard]] bool confirm_coverage() noexcept;
    [[nodiscard]] bool requires_local_watch() const noexcept {
      return coverage_ && coverage_->reply_ms;
    }
    [[nodiscard]] bool acquire(const ems::Gro2PayloadWatchV1*) noexcept;
    [[nodiscard]] bool release() noexcept;
  public:
    ~Receiver();
    Receiver(const Receiver&)=delete;
    Receiver& operator=(const Receiver&)=delete;
    [[nodiscard]] bool matches(const RouteStartPermitV1&) const noexcept;
  };
  struct Channel {
    std::unique_ptr<Reporter> reporter;
    std::unique_ptr<Receiver> receiver;
  };
  // One storage worker and one provider on the same host. Requires a
  // heartbeat. Successful registration is only an additional veto.
  [[nodiscard]] static Channel tracking(const RouteStartPermitV1&,
      const ems::Gro2SplitSnapshotV1&,std::chrono::milliseconds timeout);
  // Extra veto only. Requires a second watch in the owner process
  // and a fresh reply before each publication.
  // It never replaces a file read or the final publication fence.
  [[nodiscard]] static Channel checked_tracking(const RouteStartPermitV1&,
      const ems::Gro2SplitSnapshotV1&,std::chrono::milliseconds timeout,
      std::chrono::milliseconds reply_budget);
  [[nodiscard]] static Channel create(const RouteStartPermitV1&,
                                      std::chrono::milliseconds timeout={});
};

} // namespace gtrader::execution_projection
