#include "zwirl/ml/health_bundle.hpp"

#include <fstream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "zwirl/capture/secret_scan.hpp"
#include "zwirl/ml/alerts.hpp"

namespace zwirl::ml {

core::Result<DeepHealthReport> HealthChecker::run_deep_check(
    agent::WorkspaceAgent& agent,
    RunManager& mgr,
    const std::filesystem::path& project_root,
    bool full_verify,
    bool fix) {
    auto base_res = mgr.health_check(agent, fix);
    if (!base_res.ok()) return base_res.error();

    DeepHealthReport out;
    out.healthy = base_res.value().healthy;
    out.checks = base_res.value().checks;
    out.warnings = base_res.value().warnings;
    out.repaired_segments = base_res.value().repaired_segments;
    out.removed_tmp_files = base_res.value().removed_tmp_files;

    const auto zwirl_dir = project_root / ".zwirl";

    // 1. Storage writability & leftover *.tmp cleanup
    {
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(zwirl_dir, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".tmp") {
                if (fix) {
                    std::filesystem::remove(entry.path(), ec);
                    if (!ec) out.removed_tmp_files += 1;
                } else {
                    out.warnings.push_back("Leftover temp file: " + entry.path().filename().string());
                }
            }
        }
        auto probe = zwirl_dir / ".health_probe.probe";
        std::ofstream pf(probe, std::ios::trunc);
        if (!pf.is_open()) {
            out.storage_writable = false;
            out.healthy = false;
            out.warnings.push_back("Storage directory is not writable");
        } else {
            pf << "ok";
            pf.close();
            std::filesystem::remove(probe, ec);
            out.checks.push_back("storage: writable");
        }
    }

    // 2. Object store integrity verification (sample up to 25 or all with full_verify)
    {
        std::error_code ec;
        const auto obj_dir = zwirl_dir / "objects";
        std::size_t limit = full_verify ? std::size_t(-1) : 25;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(obj_dir, ec)) {
            if (!entry.is_regular_file()) continue;
            if (out.verified_objects >= limit) break;
            std::string shard = entry.path().parent_path().filename().string();
            std::string rest = entry.path().filename().string();
            if (shard.size() == 2 && rest.size() == 62) {
                auto h = core::Blake3Hash::parse(shard + rest);
                if (h.ok()) {
                    auto v = agent.objects().verify(h.value());
                    if (!v.ok()) {
                        out.corrupt_objects += 1;
                        out.healthy = false;
                        out.warnings.push_back("Corrupt object: " + h.value().prefixed());
                    }
                    out.verified_objects += 1;
                }
            }
        }
        out.checks.push_back("objects_verified: " + std::to_string(out.verified_objects));
    }

    // 3. Orphaned open runs check & safe repair
    {
        auto runs = mgr.list_runs("", 500);
        if (runs.ok()) {
            for (const auto& r : runs.value()) {
                if (r.status == RunStatus::Open) {
                    if (fix) {
                        (void)mgr.finish_run(agent, r.run_id, RunStatus::Lost, -1);
                        out.marked_lost_runs += 1;
                    } else {
                        out.warnings.push_back("Orphaned open run: " + r.run_id);
                    }
                }
            }
        }
    }

    // 4. Secret scan across project root (top-level source files)
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(project_root, ec)) {
            if (!entry.is_regular_file()) continue;
            if (entry.file_size() > 512 * 1024) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            std::string bytes((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
            auto findings = capture::SecretScanner::scan(bytes);
            if (!findings.empty()) {
                out.secret_findings += findings.size();
                out.warnings.push_back("Potential secret detected in " +
                                       entry.path().filename().string());
            }
        }
        out.checks.push_back("secret_scan: completed");
    }

    return out;
}

std::string HealthChecker::redact_bundle_text(const std::string& text,
                                              const std::filesystem::path& project_root) {
    std::string out = AlertManager::redact_secrets(text);
    const std::string root_str = project_root.string();
    if (!root_str.empty()) {
        std::size_t pos = 0;
        while ((pos = out.find(root_str, pos)) != std::string::npos) {
            out.replace(pos, root_str.size(), "<PROJECT_ROOT>");
            pos += 14;
        }
    }
    const std::string generic_root = project_root.generic_string();
    if (!generic_root.empty() && generic_root != root_str) {
        std::size_t pos = 0;
        while ((pos = out.find(generic_root, pos)) != std::string::npos) {
            out.replace(pos, generic_root.size(), "<PROJECT_ROOT>");
            pos += 14;
        }
    }
    return out;
}

core::Result<std::filesystem::path> HealthChecker::write_support_bundle(
    const DeepHealthReport& report,
    const std::filesystem::path& project_root,
    const std::filesystem::path& out_file) {
    nlohmann::json j = {
        {"zwirl_version", "0.1.0"},
        {"healthy", report.healthy},
        {"storage_writable", report.storage_writable},
        {"repaired_segments", report.repaired_segments},
        {"removed_tmp_files", report.removed_tmp_files},
        {"marked_lost_runs", report.marked_lost_runs},
        {"verified_objects", report.verified_objects},
        {"corrupt_objects", report.corrupt_objects},
        {"secret_findings", report.secret_findings},
        {"checks", report.checks},
        {"warnings", report.warnings},
    };
    std::string redacted = redact_bundle_text(j.dump(2), project_root);
    std::error_code ec;
    if (out_file.has_parent_path()) {
        std::filesystem::create_directories(out_file.parent_path(), ec);
    }
    std::ofstream out(out_file, std::ios::trunc);
    if (!out.is_open()) {
        return core::make_error(core::ErrorCode::IoError,
                                "Cannot write support bundle: " + out_file.string());
    }
    out << redacted << "\n";
    return out_file;
}

}  // namespace zwirl::ml
