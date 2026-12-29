#include "zwirl/ml/regression_gate.hpp"

#include <cmath>
#include <nlohmann/json.hpp>
#include <sstream>

namespace zwirl::ml {

namespace {

std::string resolve_run_ref(RunManager& mgr,
                            const std::string& ref,
                            const ModelRegistry* registry) {
    if (ref == "latest" || ref.empty()) {
        auto runs = mgr.list_runs("", 1);
        if (runs.ok() && !runs.value().empty()) {
            return runs.value().front().run_id;
        }
        return "";
    }
    if (registry != nullptr &&
        (ref.find('@') != std::string::npos || ref.find(':') != std::string::npos)) {
        auto m = registry->fetch_model(ref);
        if (m.ok()) {
            return m.value().run_id;
        }
    }
    return ref;
}

std::vector<double> collect_seed_values(RunManager& mgr,
                                        const std::string& run_id,
                                        const std::string& metric,
                                        const std::string& seed_group_param,
                                        bool& saw_non_finite,
                                        bool& missing_seed_group) {
    std::vector<double> vals;
    if (seed_group_param.empty()) {
        auto pts = mgr.metrics().read_series(run_id, metric);
        if (pts.ok() && !pts.value().empty()) {
            if (std::isfinite(pts.value().back().value)) {
                vals.push_back(pts.value().back().value);
            } else {
                saw_non_finite = true;
            }
        }
        return vals;
    }

    auto anchor = mgr.get_run(run_id);
    if (!anchor.ok() || !anchor.value().has_value()) return vals;
    std::string target_group;
    try {
        auto pj = nlohmann::json::parse(anchor.value()->params_json);
        if (pj.contains(seed_group_param)) {
            target_group = pj[seed_group_param].is_string()
                               ? pj[seed_group_param].get<std::string>()
                               : pj[seed_group_param].dump();
        }
    } catch (...) {
    }
    if (target_group.empty()) {
        missing_seed_group = true;
        return vals;
    }

    auto all_runs = mgr.list_runs("", 500);
    if (!all_runs.ok()) return vals;
    for (const auto& r : all_runs.value()) {
        try {
            auto pj = nlohmann::json::parse(r.params_json);
            if (!pj.contains(seed_group_param)) continue;
            std::string g = pj[seed_group_param].is_string()
                                ? pj[seed_group_param].get<std::string>()
                                : pj[seed_group_param].dump();
            if (g != target_group) continue;
            auto pts = mgr.metrics().read_series(r.run_id, metric);
            if (pts.ok() && !pts.value().empty()) {
                if (std::isfinite(pts.value().back().value)) {
                    vals.push_back(pts.value().back().value);
                } else {
                    saw_non_finite = true;
                }
            }
        } catch (...) {
        }
    }
    return vals;
}

double mean_of(const std::vector<double>& v) {
    double s = 0.0;
    for (double x : v) s += x;
    return v.empty() ? 0.0 : s / static_cast<double>(v.size());
}

}  // namespace

std::string gate_outcome_to_string(GateOutcome o) {
    switch (o) {
        case GateOutcome::Pass: return "pass";
        case GateOutcome::Fail: return "fail";
        case GateOutcome::Inconclusive: return "inconclusive";
    }
    return "inconclusive";
}

core::Result<GateResult> RegressionGate::evaluate(RunManager& mgr,
                                                  const GateRequest& req,
                                                  const ModelRegistry* registry) {
    GateResult res;
    res.metric = req.metric;
    res.baseline_id = resolve_run_ref(mgr, req.baseline_ref, registry);
    res.candidate_id = resolve_run_ref(mgr, req.candidate_ref, registry);

    if (res.baseline_id.empty() || res.candidate_id.empty()) {
        res.outcome = GateOutcome::Inconclusive;
        res.reason = "Missing baseline or candidate run";
        return res;
    }

    bool b_non_finite = false;
    bool c_non_finite = false;
    bool b_missing_group = false;
    bool c_missing_group = false;
    auto b_vals = collect_seed_values(
        mgr, res.baseline_id, req.metric, req.seed_group_param, b_non_finite, b_missing_group);
    auto c_vals = collect_seed_values(
        mgr, res.candidate_id, req.metric, req.seed_group_param, c_non_finite, c_missing_group);
    res.baseline_n = b_vals.size();
    res.candidate_n = c_vals.size();

    if (b_missing_group || c_missing_group) {
        res.outcome = GateOutcome::Inconclusive;
        res.reason = "Missing --seed-group parameter '" + req.seed_group_param +
                     "' on baseline or candidate";
        return res;
    }

    if (b_non_finite || c_non_finite) {
        res.outcome = GateOutcome::Inconclusive;
        res.reason = "Metric '" + req.metric + "' contains non-finite (NaN/Inf) value";
        return res;
    }
    if (b_vals.empty() || c_vals.empty()) {
        res.outcome = GateOutcome::Inconclusive;
        res.reason = "Metric '" + req.metric + "' missing on baseline or candidate";
        return res;
    }
    if (res.baseline_n < req.min_seeds || res.candidate_n < req.min_seeds) {
        res.outcome = GateOutcome::Inconclusive;
        res.reason = "Insufficient seed count for comparison";
        return res;
    }

    res.baseline_value = mean_of(b_vals);
    res.candidate_value = mean_of(c_vals);
    res.delta = res.candidate_value - res.baseline_value;

    bool passed = (req.direction == "min")
                      ? (res.candidate_value <= res.baseline_value + req.tolerance)
                      : (res.candidate_value >= res.baseline_value - req.tolerance);
    res.outcome = passed ? GateOutcome::Pass : GateOutcome::Fail;
    res.reason = passed ? "Metric meets threshold" : "Metric regressed beyond tolerance";
    return res;
}

std::string RegressionGate::format_text(const GateResult& res) {
    std::ostringstream oss;
    oss << "Gate [" << gate_outcome_to_string(res.outcome) << "] metric=" << res.metric
        << " baseline=" << res.baseline_value << " (n=" << res.baseline_n << ")"
        << " candidate=" << res.candidate_value << " (n=" << res.candidate_n << ")"
        << " delta=" << res.delta << " (" << res.reason << ")\n";
    return oss.str();
}

std::string RegressionGate::format_json(const GateResult& res) {
    return nlohmann::json{{"outcome", gate_outcome_to_string(res.outcome)},
                          {"passed", res.outcome == GateOutcome::Pass},
                          {"metric", res.metric},
                          {"baseline_id", res.baseline_id},
                          {"candidate_id", res.candidate_id},
                          {"baseline_value", res.baseline_value},
                          {"candidate_value", res.candidate_value},
                          {"delta", res.delta},
                          {"baseline_n", res.baseline_n},
                          {"candidate_n", res.candidate_n},
                          {"reason", res.reason}}
        .dump(2);
}

std::string RegressionGate::format_markdown(const GateResult& res) {
    std::ostringstream oss;
    oss << "| Metric | Outcome | Baseline | Candidate | Delta | Reason |\n"
        << "| --- | --- | --- | --- | --- | --- |\n"
        << "| " << res.metric << " | " << gate_outcome_to_string(res.outcome) << " | "
        << res.baseline_value << " (n=" << res.baseline_n << ") | " << res.candidate_value
        << " (n=" << res.candidate_n << ") | " << res.delta << " | " << res.reason << " |\n";
    return oss.str();
}

std::string RegressionGate::format_junit_xml(const GateResult& res) {
    std::ostringstream oss;
    oss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<testsuite name=\"zwirl-gate\" tests=\"1\" failures=\""
        << (res.outcome == GateOutcome::Fail ? 1 : 0) << "\" skipped=\""
        << (res.outcome == GateOutcome::Inconclusive ? 1 : 0) << "\">\n"
        << "  <testcase classname=\"zwirl.gate\" name=\"" << res.metric << "\">\n";
    if (res.outcome == GateOutcome::Fail) {
        oss << "    <failure message=\"" << res.reason << "\">baseline=" << res.baseline_value
            << " candidate=" << res.candidate_value << "</failure>\n";
    } else if (res.outcome == GateOutcome::Inconclusive) {
        oss << "    <skipped message=\"" << res.reason << "\"/>\n";
    }
    oss << "  </testcase>\n</testsuite>\n";
    return oss.str();
}

}  // namespace zwirl::ml
