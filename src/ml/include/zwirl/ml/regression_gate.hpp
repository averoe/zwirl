#pragma once

#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/registry.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace zwirl::ml {

enum class GateOutcome {
    Pass,
    Fail,
    Inconclusive,
};

std::string gate_outcome_to_string(GateOutcome o);

struct GateRequest {
    std::string metric;
    std::string baseline_ref;   // run_id, "latest", or registry ref "model@production"
    std::string candidate_ref;  // run_id or "latest"
    double tolerance{0.0};
    std::string direction{"max"};  // "max" or "min"
    std::string seed_group_param;  // optional params.<key> for seed-aware mean comparison
    std::size_t min_seeds{1};
};

struct GateResult {
    GateOutcome outcome{GateOutcome::Inconclusive};
    std::string metric;
    std::string baseline_id;
    std::string candidate_id;
    double baseline_value{0.0};
    double candidate_value{0.0};
    double delta{0.0};
    std::size_t baseline_n{0};
    std::size_t candidate_n{0};
    std::string reason;
};

class RegressionGate {
public:
    static core::Result<GateResult> evaluate(RunManager& mgr,
                                             const GateRequest& req,
                                             const ModelRegistry* registry = nullptr);

    static std::string format_text(const GateResult& res);
    static std::string format_json(const GateResult& res);
    static std::string format_markdown(const GateResult& res);
    static std::string format_junit_xml(const GateResult& res);
};

}  // namespace zwirl::ml
