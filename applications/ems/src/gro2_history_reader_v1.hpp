#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>

namespace gtrader::runtime { class JournalReadTeamV1; }

namespace gtrader::ems::detail {

// A single serialized storage owner lends descriptors and expected bytes
// for one synchronous operation. The reader has no access to publication,
// WAL state, witness or custody. No result can authorize another operation.
class Gro2HistoryReaderV1 final {
  struct Impl;
  std::unique_ptr<Impl> impl_;
public:
  using Bytes=std::span<const std::uint8_t>;
  using SourceCheck=bool (*)(int,std::size_t,Bytes,std::span<std::uint8_t>) noexcept;
  Gro2HistoryReaderV1();
  ~Gro2HistoryReaderV1();
  Gro2HistoryReaderV1(const Gro2HistoryReaderV1&)=delete;
  Gro2HistoryReaderV1& operator=(const Gro2HistoryReaderV1&)=delete;
  // The WAL borrows the idle scheduler only. Its descriptor, counters and
  // comparison buffers never become part of a history batch.
  [[nodiscard]] runtime::JournalReadTeamV1& read_team() noexcept;
  [[nodiscard]] bool pair(int source,int replica,Bytes expected,SourceCheck check,
                          std::chrono::nanoseconds* comparison=nullptr) noexcept;
  [[nodiscard]] bool seal(int file,Bytes expected) noexcept;
};
} // namespace gtrader::ems::detail
