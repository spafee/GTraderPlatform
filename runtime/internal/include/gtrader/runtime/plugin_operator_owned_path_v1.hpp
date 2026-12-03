#pragma once

#include <filesystem>

namespace gtrader::runtime::detail {

// Deployment precondition for a promotion candidate. This tests path
// ownership and writability, not plugin ABI or domain effect authority.
[[nodiscard]] bool plugin_operator_owned_path_v1(
    const std::filesystem::path& path) noexcept;

} // namespace gtrader::runtime::detail
