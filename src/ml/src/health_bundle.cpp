#include "zwirl/ml/health_bundle.hpp"

#include <atomic>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <thread>

#include "zwirl/capture/secret_scan.hpp"
#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/artifacts.hpp"
#include "zwirl/ml/registry.hpp"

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

    // E14: Detect interrupted workspace restore journal.
    {
        std::error_code jec;
        if (std::filesystem::exists(zwirl_dir / "restore_journal.json", jec)) {
            out.healthy = false;
            out.warnings.push_back(
                "Interrupted restore detected (restore_journal.json); re-run `zwirl load` or `zwirl reconstruct`");
        }
    }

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

    // 2. Object store integrity verification (sample up to 25 or all in parallel with full_verify)
    {
        std::error_code ec;
        const auto obj_dir = zwirl_dir / "objects";
        std::size_t limit = full_verify ? std::size_t(-1) : 25;
        std::vector<core::Blake3Hash> hashes;
        for (const auto& shard_entry : std::filesystem::directory_iterator(obj_dir, ec)) {
            if (!shard_entry.is_directory(ec)) continue;
            const std::string shard = shard_entry.path().filename().string();
            if (shard.size() != 2) continue;
            for (const auto& entry : std::filesystem::directory_iterator(shard_entry.path(), ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const std::string rest = entry.path().filename().string();
                if (rest.size() == 62) {
                    auto h = core::Blake3Hash::parse(shard + rest);
                    if (h.ok()) {
                        hashes.push_back(h.value());
                        if (hashes.size() >= limit) break;
                    }
                }
            }
            if (hashes.size() >= limit) break;
        }
        const unsigned n_threads = full_verify
                                       ? std::max(2u, std::min(8u, std::thread::hardware_concurrency()))
                                       : 1u;
        if (n_threads <= 1 || hashes.size() < 16) {
            for (const auto& h : hashes) {
                if (!agent.objects().verify(h).ok()) {
                    out.corrupt_objects += 1;
                    out.healthy = false;
                    out.warnings.push_back("Corrupt object: " + h.prefixed());
                }
                out.verified_objects += 1;
            }
        } else {
            std::atomic<std::size_t> next_idx{0};
            std::vector<std::vector<std::string>> thread_warns(n_threads);
            std::vector<std::thread> workers;
            workers.reserve(n_threads);
            for (unsigned t = 0; t < n_threads; ++t) {
                workers.emplace_back([&, t] {
                    while (true) {
                        const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= hashes.size()) break;
                        if (!agent.objects().verify(hashes[idx]).ok()) {
                            thread_warns[t].push_back(hashes[idx].prefixed());
                        }
                    }
                });
            }
            for (auto& w : workers) w.join();
            out.verified_objects = hashes.size();
            for (const auto& tw : thread_warns) {
                for (const auto& bad : tw) {
                    out.corrupt_objects += 1;
                    out.healthy = false;
                    out.warnings.push_back("Corrupt object: " + bad);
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

    // 5. Full verification: registry audit hash-chain (D6) and artifact/model blobs (D5)
    if (full_verify) {
        ModelRegistry reg;
        if (reg.open(zwirl_dir).ok()) {
            auto audit_ok = reg.verify_audit_chain();
            if (!audit_ok.ok() || !audit_ok.value()) {
                out.healthy = false;
                out.warnings.push_back("Registry audit chain verification failed");
            } else {
                out.checks.push_back("audit_chain: ok");
            }
        }
        ArtifactStore arts;
        if (arts.open(zwirl_dir).ok()) {
            auto list_res = arts.list_artifacts();
            if (list_res.ok()) {
                std::size_t verified_arts = 0;
                for (const auto& art : list_res.value()) {
                    const std::string ref = art.name + ":v" + std::to_string(art.version);
                    auto full_art = arts.get_artifact(ref);
                    if (!full_art.ok()) continue;
                    for (const auto& f : full_art.value().files) {
                        const auto blob = zwirl_dir / "artifacts" / "blobs" / f.sha256;
                        std::error_code ec;
                        if (!std::filesystem::exists(blob, ec) ||
                            std::filesystem::file_size(blob, ec) != f.size_bytes) {
                            out.healthy = false;
                            out.warnings.push_back("Missing or corrupt artifact blob for " + ref +
                                                   ": " + f.rel_path);
                        } else {
                            auto actual_sha = core::sha256_file_hex(blob);
                            if (!actual_sha.ok() || actual_sha.value() != f.sha256) {
                                out.healthy = false;
                                out.warnings.push_back("Artifact blob hash mismatch for " + ref +
                                                       ": " + f.rel_path);
                            }
                        }
                    }
                    ++verified_arts;
                }
                out.checks.push_back("artifacts_verified: " + std::to_string(verified_arts));
            }
        }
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
