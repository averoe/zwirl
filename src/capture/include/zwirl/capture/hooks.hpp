#pragma once

#include "zwirl/core/error.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace zwirl::capture {

/// Executes user-configured local hooks from `.zwirl/hooks.toml` (never enabled by cloning).
class HookRunner {
public:
    explicit HookRunner(std::filesystem::path zwirl_dir);

    /// Runs `pre_save` or `pre_share` hook if configured in `.zwirl/hooks.toml`.
    [[nodiscard]] core::Result<void> run(std::string_view hook_name,
                                         const std::filesystem::path& work_dir) const;

private:
    std::filesystem::path hooks_file_;
};

}  // namespace zwirl::capture
