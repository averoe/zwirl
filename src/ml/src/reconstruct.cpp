#include "zwirl/ml/reconstruct.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>

#include "zwirl/core/snapshot.hpp"
#include "zwirl/ml/artifacts.hpp"
#include "zwirl/store/meta_db.hpp"
#include "zwirl/store/object_store.hpp"

namespace zwirl::ml {

std::string repro_rating_to_string(ReproRating rating) {
    switch (rating) {
        case ReproRating::ExactSetup: return "Exact setup";
        case ReproRating::EquivalentSetup: return "Equivalent setup";
        case ReproRating::Degraded: return "Degraded";
        case ReproRating::Unverifiable: return "Unverifiable";
    }
    return "Unverifiable";
}

core::Result<ReconstructTarget> ReconstructEngine::resolve_spec(RunManager& mgr,
                                                                const std::string& spec) {
    if (spec.empty()) {
        return core::Error{core::ErrorCode::InvalidArgument, "Empty reconstruct spec"};
    }
    ReconstructTarget target;
    target.raw_spec = spec;

    std::string base = spec;
    auto at_pos = spec.rfind('@');
    if (at_pos != std::string::npos) {
        base = spec.substr(0, at_pos);
        std::string step_str = spec.substr(at_pos + 1);
        if (step_str.empty() || step_str.front() == '-' ||
            !std::all_of(step_str.begin(), step_str.end(),
                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            return core::Error{core::ErrorCode::InvalidArgument,
                               "Invalid @step in reconstruct spec: " + spec};
        }
        try {
            target.at_step = static_cast<std::uint64_t>(std::stoull(step_str));
        } catch (...) {
            return core::Error{core::ErrorCode::InvalidArgument,
                               "Invalid @step in reconstruct spec: " + spec};
        }
    }

    auto run_res = mgr.get_run(base);
    if (run_res.ok() && run_res.value().has_value()) {
        target.run_id = run_res.value()->run_id;
        target.snapshot_hash = run_res.value()->code_snapshot
                                   ? run_res.value()->code_snapshot->prefixed()
                                   : "";
        return target;
    }

    auto runs = mgr.list_runs();
    if (runs.ok()) {
        for (const auto& r : runs.value()) {
            if (!r.code_snapshot.has_value()) continue;
            const std::string prefixed = r.code_snapshot->prefixed();
            const std::string hex = r.code_snapshot->hex();
            if (prefixed == base || hex == base ||
                prefixed.rfind(base, 0) == 0 || hex.rfind(base, 0) == 0) {
                target.run_id = r.run_id;
                target.snapshot_hash = prefixed;
                return target;
            }
        }
    }

    return core::Error{core::ErrorCode::NotFound, "Could not resolve state: " + spec};
}

core::Result<ReconstructView> ReconstructEngine::inspect_state(
    RunManager& mgr, const std::filesystem::path& zwirl_dir, const std::string& spec) {
    auto target_res = resolve_spec(mgr, spec);
    if (!target_res.ok()) return target_res.error();
    auto run_res = mgr.get_run(target_res.value().run_id);
    if (!run_res.ok()) return run_res.error();
    if (!run_res.value().has_value()) {
        return core::Error{core::ErrorCode::NotFound, "Run not found: " + target_res.value().run_id};
    }

    ReconstructView view;
    view.target = target_res.value();
    view.run = *run_res.value();

    auto summaries = mgr.metrics().list_series(view.run.run_id);
    if (summaries.ok()) {
        for (auto s : summaries.value()) {
            if (view.target.at_step.has_value()) {
                auto pts = mgr.metrics().read_series(view.run.run_id, s.name);
                if (pts.ok()) {
                    SeriesSummary cut;
                    cut.name = s.name;
                    for (const auto& p : pts.value()) {
                        if (p.step < 0 ||
                            static_cast<std::uint64_t>(p.step) > *view.target.at_step) {
                            continue;
                        }
                        if (cut.count == 0) {
                            cut.min_val = p.value;
                            cut.max_val = p.value;
                        } else {
                            cut.min_val = std::min(cut.min_val, p.value);
                            cut.max_val = std::max(cut.max_val, p.value);
                        }
                        cut.last_val = p.value;
                        cut.last_step = p.step;
                        cut.count += 1;
                    }
                    view.metrics.push_back(std::move(cut));
                }
            } else {
                view.metrics.push_back(std::move(s));
            }
        }
    }

    auto ckpts = mgr.list_checkpoints(view.run.run_id);
    std::uint64_t max_recorded_step = 0;
    bool has_steps = false;
    for (const auto& m : view.metrics) {
        if (m.count > 0 && m.last_step >= 0) {
            max_recorded_step = std::max(max_recorded_step, static_cast<std::uint64_t>(m.last_step));
            has_steps = true;
        }
    }
    if (ckpts.ok()) {
        for (const auto& c : ckpts.value()) {
            if (c.step >= 0) {
                max_recorded_step = std::max(max_recorded_step, static_cast<std::uint64_t>(c.step));
                has_steps = true;
            }
            if (!view.target.at_step.has_value() ||
                (c.step >= 0 && static_cast<std::uint64_t>(c.step) <= *view.target.at_step)) {
                view.checkpoints.push_back(c);
            }
        }
    }
    if (view.target.at_step.has_value() && has_steps && *view.target.at_step > max_recorded_step) {
        return core::Error{core::ErrorCode::InvalidArgument,
                           "Requested @step " + std::to_string(*view.target.at_step) +
                               " exceeds max recorded step " + std::to_string(max_recorded_step)};
    }

    auto log_path = zwirl_dir / "runs" / view.run.run_id / "output.log";
    if (std::filesystem::exists(log_path)) {
        std::ifstream in(log_path);
        std::string line;
        while (std::getline(in, line)) {
            view.log_lines.push_back(line);
            if (view.log_lines.size() > 200) {
                view.log_lines.erase(view.log_lines.begin());
            }
        }
    }

    return view;
}

core::Result<ReconstructReport> ReconstructEngine::resume_state(
    RunManager& mgr,
    const std::filesystem::path& project_root,
    const std::filesystem::path& zwirl_dir,
    const std::string& spec,
    const std::filesystem::path& target_dir,
    const std::string& current_env_hash,
    const std::string& current_data_hash) {
    auto view_res = inspect_state(mgr, zwirl_dir, spec);
    if (!view_res.ok()) return view_res.error();
    const auto& view = view_res.value();

    ReconstructReport report;
    report.run_id = view.run.run_id;
    report.at_step = view.target.at_step;
    report.workspace_dir =
        target_dir.empty()
            ? (project_root / ".zwirl" / "reconstructed" / view.run.run_id)
            : target_dir;

    std::error_code ec;
    std::filesystem::create_directories(report.workspace_dir, ec);

    // 1. Code layer: verify snapshot, tree, and every object hash, then materialize files.
    store::ObjectStore obj_store(zwirl_dir);
    if (view.run.code_snapshot.has_value()) {
        store::MetaDb meta_db(zwirl_dir / "meta.db");
        auto db_open = meta_db.open();
        auto snap_res = db_open ? meta_db.get_snapshot(*view.run.code_snapshot)
                                : core::Result<std::optional<core::SnapshotRecord>>{db_open.error()};
        if (!snap_res || !snap_res.value().has_value()) {
            report.differences.push_back("Snapshot record missing in meta.db: " +
                                         view.run.code_snapshot->prefixed());
        } else {
            auto tree_bytes = obj_store.get_bytes(snap_res.value()->tree);
            if (!tree_bytes) {
                report.differences.push_back("Tree object missing or corrupt: " +
                                             tree_bytes.error().message);
            } else {
                auto tree_res = core::TreeObject::deserialize(tree_bytes.value());
                if (!tree_res) {
                    report.differences.push_back("Failed to deserialize tree: " +
                                                 tree_res.error().message);
                } else {
                    bool all_ok = true;
                    for (const auto& entry : tree_res.value().entries) {
                        auto blob = obj_store.get_bytes(entry.hash);
                        if (!blob) {
                            all_ok = false;
                            report.differences.push_back("Corrupt or missing blob for " +
                                                         entry.path + ": " +
                                                         blob.error().message);
                            continue;
                        }
                        const auto dest = report.workspace_dir / entry.path;
                        if (dest.has_parent_path()) {
                            std::filesystem::create_directories(dest.parent_path(), ec);
                        }
                        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
                        if (!out.is_open()) {
                            all_ok = false;
                            report.differences.push_back("Failed to write file: " + dest.string());
                            continue;
                        }
                        out.write(reinterpret_cast<const char*>(blob.value().data()),
                                  static_cast<std::streamsize>(blob.value().size()));
                    }
                    report.code_restored = all_ok;
                }
            }
        }
    } else {
        report.differences.push_back("Run has no recorded code snapshot");
    }

    // 2. Environment layer (D8: never mark matched unless recorded and verified).
    const std::string recorded_env_hash =
        core::Blake3Hash::from_string(view.run.env_json).hex();
    if (!view.run.env_json.empty() && view.run.env_json != "{}") {
        auto env_j = nlohmann::json::parse(view.run.env_json, nullptr, false);
        if (!current_env_hash.empty()) {
            if (current_env_hash == recorded_env_hash || current_env_hash == view.run.env_json) {
                report.env_matched = true;
            } else {
                report.differences.push_back("Environment differs from recorded run");
            }
        } else if (env_j.is_object() && env_j.contains("manifest") &&
                   env_j.contains("manifest_hash")) {
            const std::string manifest_name = env_j.value("manifest", "");
            const std::string expected_mhash = env_j.value("manifest_hash", "");
            const auto manifest_path = project_root / manifest_name;
            if (manifest_name.empty() || expected_mhash.empty() ||
                !std::filesystem::exists(manifest_path, ec)) {
                report.differences.push_back("Environment manifest missing: " + manifest_name);
            } else {
                auto actual_h = core::Blake3Hash::from_file(manifest_path);
                if (actual_h && actual_h.value().hex() == expected_mhash) {
                    report.env_matched = true;
                } else {
                    report.differences.push_back("Environment manifest changed: " + manifest_name);
                }
            }
        } else {
            report.differences.push_back(
                "Environment not checked (no verifiable environment lock or hash)");
        }
    } else {
        report.differences.push_back("Environment not checked (no recorded environment lock)");
    }

    // 3. Data layer (D8: verify recorded dataset artifact blobs if data_hash is recorded).
    {
        auto run_j = nlohmann::json::parse(view.run.params_json, nullptr, false);
        if (!current_data_hash.empty()) {
            if (run_j.is_object() && run_j.contains("data_hash") &&
                run_j.value("data_hash", "") == current_data_hash) {
                report.data_matched = true;
            } else {
                report.differences.push_back("Data fingerprint differs or not recorded");
            }
        } else if (run_j.is_object() && run_j.contains("data_hash") &&
                   run_j.contains("dataset_name") && run_j.contains("dataset_version")) {
            const std::string ds_ref = run_j.value("dataset_name", "") + ":v" +
                                       std::to_string(run_j.value("dataset_version", 1));
            const std::string expected_dh = run_j.value("data_hash", "");
            ArtifactStore arts;
            auto art_res = arts.open(zwirl_dir) ? arts.get_artifact(ds_ref)
                                                : core::Result<ArtifactRecord>{core::Error{
                                                      core::ErrorCode::IoError, "ml.db open failed"}};
            if (!art_res || art_res.value().content_hash != expected_dh) {
                report.differences.push_back("Dataset artifact hash mismatch for " + ds_ref);
            } else {
                bool blobs_ok = true;
                for (const auto& f : art_res.value().files) {
                    const auto blob = zwirl_dir / "artifacts" / "blobs" / f.sha256;
                    auto sh = core::sha256_file_hex(blob);
                    if (!sh.ok() || sh.value() != f.sha256) {
                        blobs_ok = false;
                        report.differences.push_back("Dataset blob corrupt or missing: " +
                                                     f.rel_path);
                        break;
                    }
                }
                report.data_matched = blobs_ok;
            }
        } else {
            report.differences.push_back("Data not checked (no dataset fingerprint recorded)");
        }
    }

    // 4. Checkpoint layer: pick latest checkpoint <= at_step and verify hash + format (D4, N1).
    for (auto it = view.checkpoints.rbegin(); it != view.checkpoints.rend(); ++it) {
        if (std::filesystem::exists(it->path, ec)) {
            bool hash_ok = false;
            if (it->hash_algo == "sha256") {
                auto sh = core::sha256_file_hex(it->path);
                hash_ok = sh.ok() && (sh.value() == it->hash_hex);
            } else {
                auto h_res = core::Blake3Hash::from_file(it->path);
                hash_ok = h_res.ok() && (h_res.value() == it->hash);
            }
            if (!hash_ok) {
                report.differences.push_back("Checkpoint hash mismatch: " + it->path);
                continue;
            }
            auto val = CheckpointValidator::validate(it->path);
            if (val.valid) {
                report.checkpoint_valid = true;
                report.selected_checkpoint = it->path;
                break;
            }
            report.differences.push_back("Checkpoint format invalid: " + it->path);
        } else if (it->hash_algo == "blake3" && obj_store.verify(it->hash).ok()) {
            report.checkpoint_valid = true;
            report.selected_checkpoint = it->path;
            break;
        }
    }
    if (!view.checkpoints.empty() && !report.checkpoint_valid) {
        report.differences.push_back("All recorded checkpoints failed validation");
    }

    // Compute ReproRating and honest per-layer status (RP4).
    report.code_status = report.code_restored ? "matched" : "different";
    report.env_status = report.env_matched ? "matched"
                        : (view.run.env_json.empty() || view.run.env_json == "{}") ? "not_checked"
                                                                                   : "different";
    report.data_status = report.data_matched ? "matched"
                         : (view.run.params_json.find("data_hash") == std::string::npos)
                             ? "not_checked"
                             : "different";
    report.checkpoint_status = view.checkpoints.empty() ? "not_checked"
                               : (report.checkpoint_valid ? "matched" : "different");
    report.hardware_status =
        (view.run.hardware_json.empty() || view.run.hardware_json == "{}") ? "not_checked"
                                                                           : "recorded";

    if (report.code_restored && report.env_matched && report.data_matched &&
        (view.checkpoints.empty() || report.checkpoint_valid)) {
        report.rating = ReproRating::ExactSetup;
    } else if (report.code_restored && report.data_matched &&
               (view.checkpoints.empty() || report.checkpoint_valid)) {
        report.rating = ReproRating::EquivalentSetup;
    } else if (report.code_restored || report.checkpoint_valid) {
        report.rating = ReproRating::Degraded;
    } else {
        report.rating = ReproRating::Unverifiable;
    }

    report.next_command = view.run.command;

    nlohmann::json rj = {
        {"run_id", report.run_id},
        {"rating", repro_rating_to_string(report.rating)},
        {"code_restored", report.code_restored},
        {"env_matched", report.env_matched},
        {"data_matched", report.data_matched},
        {"checkpoint_valid", report.checkpoint_valid},
        {"layers",
         {{"code", report.code_status},
          {"env", report.env_status},
          {"data", report.data_status},
          {"checkpoint", report.checkpoint_status},
          {"hardware", report.hardware_status}}},
        {"selected_checkpoint", report.selected_checkpoint},
        {"differences", report.differences},
        {"next_command", report.next_command},
    };
    if (report.at_step.has_value()) {
        rj["at_step"] = *report.at_step;
    }
    std::ofstream out(report.workspace_dir / "reconstruct_report.json", std::ios::trunc);
    if (out.is_open()) {
        out << rj.dump(2) << "\n";
    }

    return report;
}

}  // namespace zwirl::ml
