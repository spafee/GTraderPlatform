#pragma once

#include <gtrader/ems/gro2_frame_v1.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <sys/types.h>
#include <vector>

namespace gtrader::ems {

enum class Gro2WalOpenModeV1 : std::uint8_t {
  CreateIfMissing,RecoverExisting,CreateNew
};
enum class Gro2WalStatusV1 : std::uint8_t {
  Ready,Missing,WriterBusy,Corrupt,UncertainTail,IoError
};
enum class Gro2ReadyStatusV1 : std::uint8_t {
  Appended,Replay,AlreadyUnknown,Conflict,Unavailable,IoError
};
enum class Gro2UnknownStatusV1 : std::uint8_t {
  Appended,AlreadyUnknown,Missing,Unavailable,IoError
};

enum class Gro2PlanStatusV1 : std::uint8_t {
  Unavailable,Missing,Ready,Unknown
};

struct Gro2UnknownEvidenceV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},ready_offset{},unknown_offset{};
  Gro2RecordV1 ready{},unknown{};
};

// Storage mechanism only. Raw GRO2 records and state() carry no send
// authority; the typed Outbox adapter must validate all external evidence.
class Gro2WalV1 {
  struct Entry {
    Gro2RecordV1 ready;
    std::uint64_t ready_offset{};
    std::optional<std::uint64_t> unknown_offset{};
  };
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  Gro2WalStatusV1 status_{Gro2WalStatusV1::IoError};
  std::map<std::uint64_t,Entry> entries_;
  // Sorted before recovery returns Ready. A route reaching Unknown retains
  // its Ready token in this index.
  std::vector<std::uint64_t> ready_risk_tokens_;
  std::vector<std::uint8_t> journal_bytes_;
  std::function<int(int)> sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  void recover();
  // Called immediately after a successful full-prefix health check.
  [[nodiscard]] bool append_verified_frame(const Gro2FrameV1& frame);
  [[nodiscard]] bool bytes_match(
      const Gro2FrameV1* appended=nullptr) const noexcept;
public:
  explicit Gro2WalV1(std::filesystem::path path,
      Gro2WalOpenModeV1 mode=Gro2WalOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  ~Gro2WalV1();
  Gro2WalV1(const Gro2WalV1&)=delete;
  Gro2WalV1& operator=(const Gro2WalV1&)=delete;
  [[nodiscard]] Gro2WalStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Gro2WalStatusV1::Ready && bytes_match();
  }
  [[nodiscard]] Gro2ReadyStatusV1 append_ready(
      const Gro2RecordV1& record);
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown(std::uint64_t plan_id);
  // Check the complete journal and distinguish a missing plan from a failed read.
  [[nodiscard]] Gro2PlanStatusV1 plan_status(std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<bool> unknown(std::uint64_t plan_id) const;
  // Confirm the exact records and their offsets on the locked descriptor.
  [[nodiscard]] std::optional<Gro2UnknownEvidenceV1> capture_unknown(
      std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<Gro2RecordV1> ready(
      std::uint64_t plan_id) const;
  [[nodiscard]] std::optional<bool> has_ready_version(
      std::uint16_t version) const;
};

} // namespace gtrader::ems
