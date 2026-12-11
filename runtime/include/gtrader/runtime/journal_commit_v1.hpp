#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <sys/types.h>

namespace gtrader::runtime {

enum class JournalCommitStatusV1 : std::uint8_t {
  NotAttempted,Durable,Unknown
};

using JournalCommitWriteV1=ssize_t (*)(void* context,int descriptor,
    const std::uint8_t* bytes,std::size_t size) noexcept;
using JournalCommitSyncV1=int (*)(void* context,int descriptor) noexcept;

struct JournalCommitIoV1 {
  void* context{};
  JournalCommitWriteV1 write{};
  JournalCommitSyncV1 sync{};
};

// Write the complete byte span and sync it before reporting Durable. Callers
// must serialize writers and validate their path, file identity and frame
// semantics. Any attempted write or sync failure is Unknown because a prefix
// may be durable; callers must recover before retrying an external effect.
// Calls from HotPathIoScopeV1 are rejected before performing storage I/O.
[[nodiscard]] JournalCommitStatusV1 journal_commit_bytes_v1(
    int descriptor,std::span<const std::uint8_t> bytes,
    JournalCommitIoV1 io={}) noexcept;

} // namespace gtrader::runtime
