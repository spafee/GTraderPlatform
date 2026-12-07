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

struct Gro2UnknownEvidenceV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},ready_offset{},unknown_offset{};
  Gro2RecordV1 ready{},unknown{};
};

struct Gro2ReadStatsV1 {
  std::uint64_t pread_calls{};
  std::uint64_t bytes_read{};
  std::uint64_t complete_frames_read{};
};

// Storage mechanism only. Raw GRO2 records and state() carry no send
// authority; the typed Outbox adapter must validate all external evidence.
class Gro2WalV1 {
  struct Entry {
    Gro2RecordV1 ready;
    bool unknown{};
  };
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  Gro2WalStatusV1 status_{Gro2WalStatusV1::IoError};
  std::map<std::uint64_t,Entry> entries_;
  std::vector<Gro2RecordV1> journal_;
  mutable Gro2ReadStatsV1 read_stats_{};
  std::function<int(int)> sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  void recover();
  [[nodiscard]] bool append_frame(const Gro2RecordV1& record);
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
  [[nodiscard]] Gro2ReadStatsV1 read_stats() const noexcept {
    return read_stats_;
  }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Gro2WalStatusV1::Ready && bytes_match();
  }
  [[nodiscard]] Gro2ReadyStatusV1 append_ready(
      const Gro2RecordV1& record);
  [[nodiscard]] Gro2UnknownStatusV1 append_unknown(std::uint64_t plan_id);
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
