#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::runtime {

// Optional constraints for a stable regular-file cut.
struct VerifiedFileCutOptionsV1 {
  // CRC32 covers this prefix; the whole file is still checked for stability.
  std::optional<std::uint64_t> prefix_size;
  // Expected device, inode and complete file size, in that order.
  std::optional<std::array<std::uint64_t,3>> expected_identity_and_size;
};

// Identity and CRC evidence for the verified bytes.
struct VerifiedFileCutV1 {
  // Device containing the opened regular file.
  std::uint64_t device{};
  // Inode of the opened regular file.
  std::uint64_t inode{};
  // Number of bytes included in crc32; this may be a prefix.
  std::uint64_t length{};
  // CRC32 of bytes in [0, length).
  std::uint64_t crc32{};
  // Complete file size observed before and after verification.
  std::uint64_t file_size{};
  friend bool operator==(const VerifiedFileCutV1&,
                         const VerifiedFileCutV1&)=default;
};

// Returns nullopt before filesystem access in a marked Owner hot path.
// Rejects embedded NULs and nonregular files. Regular-file reads are synchronous.
// Opens without following a final-component symlink, verifies that the path
// still names the same regular file, and rejects changes to identity, size,
// modification time or change time during the read. Returns nullopt on any
// I/O, identity, stability or option-validation failure.
std::optional<VerifiedFileCutV1> verified_file_cut_v1(
    const std::filesystem::path& path,
    const VerifiedFileCutOptionsV1& options={});

}
