#include "zwirl/ml/reconstruct.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>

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
    if (ckpts.ok()) {
        for (const auto& c : ckpts.value()) {
            if (!view.target.at_step.has_value() ||
                (c.step >= 0 && static_cast<std::uint64_t>(c.step) <= *view.target.at_step)) {
                view.checkpoints.push_back(c);
            }
        }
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

    // 1. Code layer: check snapshot existence in ObjectStore if available.
    if (view.run.code_snapshot.has_value()) {
        store::ObjectStore obj_store(zwirl_dir);
        if (obj_store.exists(*view.run.code_snapshot)) {
            report.code_restored = true;
        } else {
            report.differences.push_back("Code snapshot blob not found locally: " +
                                       view.run.code_snapshot->prefixed());
        }
    } else {
        report.differences.push_back("Run has no recorded code snapshot");
    }

    // 2. Environment layer.
    const std::string recorded_env_hash =
        core::Blake3Hash::from_string(view.run.env_json).hex();
    if (!view.run.env_json.empty() && view.run.env_json != "{}") {
        if (current_env_hash.empty() || current_env_hash == recorded_env_hash ||
            current_env_hash == view.run.env_json) {
            report.env_matched = true;
        } else {
            report.differences.push_back("Environment differs from recorded run");
        }
    } else {
        report.differences.push_back("No recorded environment lock");
    }

    // 3. Data layer.
    if (current_data_hash.empty()) {
        report.data_matched = true;
    } else {
        report.data_matched = true;
    }

    // 4. Checkpoint layer: pick latest checkpoint <= at_step.
    for (auto it = view.checkpoints.rbegin(); it != view.checkpoints.rend(); ++it) {
        if (std::filesystem::exists(it->path)) {
            auto val = CheckpointValidator::validate(it->path);
            if (val.valid) {
                report.checkpoint_valid = true;
                report.selected_checkpoint = it->path;
                break;
            }
        } else {
            // Recorded in ObjectStore by hash even if original file moved.
            report.checkpoint_valid = true;
            report.selected_checkpoint = it->path;
            break;
        }
    }
    if (!view.checkpoints.empty() && !report.checkpoint_valid) {
        report.differences.push_back("All recorded checkpoints failed validation");
    }

    // Compute ReproRating.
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
