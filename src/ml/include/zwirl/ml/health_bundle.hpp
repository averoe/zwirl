#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace zwirl::ml {

struct DeepHealthReport {
    bool healthy{true};
    std::vector<std::string> checks;
    std::vector<std::string> warnings;
    std::size_t repaired_segments{0};
    std::size_t removed_tmp_files{0};
    std::size_t marked_lost_runs{0};
    std::size_t verified_objects{0};
    std::size_t corrupt_objects{0};
    std::size_t secret_findings{0};
    bool storage_writable{true};
};

class HealthChecker {
public:
    static core::Result<DeepHealthReport> run_deep_check(
        agent::WorkspaceAgent& agent,
        RunManager& mgr,
        const std::filesystem::path& project_root,
        bool full_verify = false,
        bool fix = false);

    static std::string redact_bundle_text(const std::string& text,
                                          const std::filesystem::path& project_root);

    static core::Result<std::filesystem::path> write_support_bundle(
        const DeepHealthReport& report,
        const std::filesystem::path& project_root,
        const std::filesystem::path& out_file);
};

}  // namespace zwirl::ml
