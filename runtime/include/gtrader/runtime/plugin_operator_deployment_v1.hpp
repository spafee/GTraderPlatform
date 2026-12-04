#pragma once

#include <filesystem>

namespace gtrader::runtime {

// A nonprivileged process accepts an operator-published immutable file only
// when every path component is root-owned and unavailable for user writes.
[[nodiscard]] bool plugin_operator_owned_deployment_path_v1(
    const std::filesystem::path& path) noexcept;

} // namespace gtrader::runtime
