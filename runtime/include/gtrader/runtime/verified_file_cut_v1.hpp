#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::runtime {

struct VerifiedFileCutOptionsV1 {
  std::optional<std::uint64_t> prefix_size;
  std::optional<std::array<std::uint64_t,3>> expected_identity_and_size;
};

struct VerifiedFileCutV1 {
  std::uint64_t device{};
  std::uint64_t inode{};
  std::uint64_t length{};
  std::uint64_t crc32{};
  std::uint64_t file_size{};
  friend bool operator==(const VerifiedFileCutV1&,
                         const VerifiedFileCutV1&)=default;
};

std::optional<VerifiedFileCutV1> verified_file_cut_v1(
    const std::filesystem::path& path,
    const VerifiedFileCutOptionsV1& options={});

}
