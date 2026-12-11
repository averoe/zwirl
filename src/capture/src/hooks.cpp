#include "zwirl/capture/hooks.hpp"

#include <toml++/toml.hpp>

#include <cstdlib>

namespace zwirl::capture {

HookRunner::HookRunner(std::filesystem::path zwirl_dir)
    : hooks_file_(std::move(zwirl_dir) / "hooks.toml") {}

core::Result<void> HookRunner::run(std::string_view hook_name,
                                   const std::filesystem::path& work_dir) const {
    std::error_code ec;
    if (!std::filesystem::exists(hooks_file_, ec)) {
        return core::ok();  // No user-configured hooks
    }

    try {
        const auto tbl = toml::parse_file(hooks_file_.string());
        const auto cmd_opt = tbl[hook_name].value<std::string>();
        if (!cmd_opt.has_value() || cmd_opt->empty()) {
            return core::ok();
        }
        const std::string full_cmd = "cd \"" + work_dir.string() + "\" && " + *cmd_opt;
        const int rc = std::system(full_cmd.c_str());
        if (rc != 0) {
            return core::make_error(core::ErrorCode::PermissionDenied,
                                    "Hook '" + std::string(hook_name) + "' failed with exit code " +
                                        std::to_string(rc));
        }
        return core::ok();
    } catch (const toml::parse_error& err) {
        return core::make_error(core::ErrorCode::InvalidArgument,
                                std::string("Invalid hooks.toml: ") + err.what());
    }
}

}  // namespace zwirl::capture
