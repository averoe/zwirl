#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/data_table.hpp"
#include "zwirl/ml/diagnostics.hpp"
#include "zwirl/ml/registry.hpp"
#include "zwirl/ml/regression_gate.hpp"
#include "zwirl/ml/run_manager.hpp"
#include "zwirl/ml/sweep.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() / ("zwirl_ml_11_16_" + suffix);
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST(MlStages11To16, DataTable5000RowsSharedImageDedupAndJoin) {
    TempDir tmp("stage11");
    zwirl::ml::DataTableStore store;
    ASSERT_TRUE(store.open(tmp.path / ".zwirl").ok());

    auto img_ref = store.put_media_bytes("PNG_SHARED_IMAGE_BYTES", "image/png");
    ASSERT_TRUE(img_ref.ok());

    std::vector<zwirl::ml::DataTableRow> rows;
    rows.reserve(5000);
    for (int i = 0; i < 5000; ++i) {
        zwirl::ml::DataTableRow r;
        r.row_index = static_cast<std::uint64_t>(i);
        r.values["sample_id"] = "id-" + std::to_string(i);
        r.values["pred"] = std::to_string(i % 2);
        r.media["img"] = img_ref.value();
        rows.push_back(std::move(r));
    }
    ASSERT_TRUE(store.log_rows("run-a", "preds", 0, {"sample_id", "pred", "img"}, rows).ok());
    EXPECT_EQ(store.media_blob_count(), 1u);

    auto read_back = store.read_table("run-a", "preds", 0, 5000, 0);
    ASSERT_TRUE(read_back.ok());
    EXPECT_EQ(read_back.value().rows.size(), 5000u);

    // Second run for join test
    std::vector<zwirl::ml::DataTableRow> rows_b;
    zwirl::ml::DataTableRow rb0;
    rb0.row_index = 0;
    rb0.values["sample_id"] = "id-42";
    rb0.values["label"] = "1";
    rows_b.push_back(rb0);
    ASSERT_TRUE(store.log_rows("run-b", "gt", 0, {"sample_id", "label"}, rows_b).ok());

    auto joined = store.join_tables("run-a", "preds", "run-b", "gt", "sample_id");
    ASSERT_TRUE(joined.ok());
    ASSERT_EQ(joined.value().rows.size(), 1u);
    EXPECT_EQ(joined.value().rows[0].values.at("a.sample_id"), "id-42");
    EXPECT_EQ(joined.value().rows[0].values.at("b.label"), "1");
}

TEST(MlStages11To16, AlertsOfflineQueueingRedactionAndCooldown) {
    TempDir tmp("stage12");
    zwirl::ml::AlertManager alerts;
    ASSERT_TRUE(alerts.open(tmp.path / ".zwirl").ok());

    zwirl::ml::AlertRule rule;
    rule.rule_id = "r-loss";
    rule.name = "High loss";
    rule.condition = "loss > 5.0";
    rule.sink = zwirl::ml::AlertSink::Slack;
    rule.target_ref = "https://hooks.slack.com/services/T000/B000/SECRET_TOKEN";
    rule.secret_env_var = "ZWIRL_TEST_ALERT_SECRET";
    rule.cooldown_sec = 60;
    auto saved = alerts.add_rule(rule);
    ASSERT_TRUE(saved.ok());
    EXPECT_EQ(saved.value().target_ref.find("SECRET_TOKEN"), std::string::npos);

    zwirl::ml::AlertEvalContext ctx;
    ctx.run_id = "run-1";
    ctx.status = "open";
    ctx.metric_key = "loss";
    ctx.metric_value = 9.5;
    ctx.has_metric = true;

    auto fired1 = alerts.evaluate_and_enqueue(ctx, 10000);
    ASSERT_TRUE(fired1.ok());
    EXPECT_EQ(fired1.value().size(), 1u);

    // Cooldown suppresses immediate second firing
    auto fired2 = alerts.evaluate_and_enqueue(ctx, 20000);
    ASSERT_TRUE(fired2.ok());
    EXPECT_EQ(fired2.value().size(), 0u);

    // Offline failure queues for retry, then later online transport succeeds
    auto fail_deliv = alerts.deliver_pending(
        [](const zwirl::ml::AlertEvent&, std::string& err) {
            err = "network unreachable";
            return false;
        },
        10000);
    ASSERT_TRUE(fail_deliv.ok());
    EXPECT_EQ(fail_deliv.value(), 0u);

    auto ok_deliv = alerts.deliver_pending(
        [](const zwirl::ml::AlertEvent&, std::string&) { return true; }, 100000);
    ASSERT_TRUE(ok_deliv.ok());
    EXPECT_EQ(ok_deliv.value(), 1u);
}

TEST(MlStages11To16, DiagnosticsDetectsFaultsAndKeepsHealthyRunsQuiet) {
    TempDir tmp("stage13");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "train.py");
        f << "print('ok')\n";
    }
    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());
    zwirl::ml::DiagnosticsEngine diag;
    ASSERT_TRUE(diag.open(tmp.path / ".zwirl").ok());
    zwirl::ml::AlertManager alerts;
    ASSERT_TRUE(alerts.open(tmp.path / ".zwirl").ok());

    zwirl::ml::AlertRule crit_rule;
    crit_rule.rule_id = "crit";
    crit_rule.name = "Critical diagnostic";
    crit_rule.condition = "diagnostic == critical";
    crit_rule.sink = zwirl::ml::AlertSink::Desktop;
    crit_rule.target_ref = "local";
    ASSERT_TRUE(alerts.add_rule(crit_rule).ok());

    auto healthy = mgr.start_run(agent, "python train.py", "exp", "healthy");
    ASSERT_TRUE(healthy.ok());
    ASSERT_TRUE(mgr.metrics()
                    .append(healthy.value().run_id, "loss",
                            std::vector<zwirl::ml::MetricPoint>{{1, 10, 1.0}, {2, 20, 0.5}})
                    .ok());
    ASSERT_TRUE(
        mgr.finish_run(agent, healthy.value().run_id, zwirl::ml::RunStatus::Finished, 0).ok());

    auto h_findings = diag.analyze_and_store(mgr, healthy.value().run_id, {}, &alerts);
    ASSERT_TRUE(h_findings.ok());
    EXPECT_TRUE(h_findings.value().empty());

    auto faulty = mgr.start_run(agent, "python train.py", "exp", "faulty");
    ASSERT_TRUE(faulty.ok());
    ASSERT_TRUE(
        mgr.metrics()
            .append(faulty.value().run_id, "loss",
                    std::vector<zwirl::ml::MetricPoint>{
                        {1, 10, 1.0}, {2, 20, std::numeric_limits<double>::quiet_NaN()}})
            .ok());
    ASSERT_TRUE(
        mgr.finish_run(agent, faulty.value().run_id, zwirl::ml::RunStatus::Failed, 1).ok());

    auto f_findings = diag.analyze_and_store(mgr, faulty.value().run_id, {}, &alerts);
    ASSERT_TRUE(f_findings.ok());
    EXPECT_FALSE(f_findings.value().empty());
    EXPECT_EQ(f_findings.value()[0].code, "NAN_INF_METRIC");

    auto q = alerts.list_queue("delivered");
    ASSERT_TRUE(q.ok());
    EXPECT_EQ(q.value().size(), 1u);
}

TEST(MlStages11To16, ModelRegistrySeparationOfDutiesRbacAndAudit) {
    TempDir tmp("stage14");
    zwirl::ml::ModelRegistry reg;
    ASSERT_TRUE(reg.open(tmp.path / ".zwirl").ok());

    auto v1 = reg.register_version("classifier", "run-1", "clf:v1", "b3:abc", "alice", "# Card");
    ASSERT_TRUE(v1.ok());
    EXPECT_EQ(v1.value().version, 1u);

    auto req = reg.request_promotion("classifier", 1, zwirl::ml::ModelStage::Production, "alice",
                                     "meets accuracy");
    ASSERT_TRUE(req.ok());

    // Separation of duties blocks self-approval
    EXPECT_FALSE(reg.approve_promotion(req.value().request_id, "alice", "admin", true).ok());
    // RBAC blocks viewer role
    EXPECT_FALSE(reg.approve_promotion(req.value().request_id, "bob", "viewer", true).ok());
    // Gate failure blocks approval
    EXPECT_FALSE(reg.approve_promotion(req.value().request_id, "bob", "maintainer", false).ok());
    // Valid maintainer approval succeeds
    auto ok = reg.approve_promotion(req.value().request_id, "bob", "maintainer", true);
    ASSERT_TRUE(ok.ok());
    EXPECT_EQ(ok.value().status, "approved");

    ASSERT_TRUE(reg.set_alias("classifier", "champion", 1, "bob").ok());
    auto fetched = reg.fetch_model("classifier@champion");
    ASSERT_TRUE(fetched.ok());
    EXPECT_EQ(fetched.value().stage, zwirl::ml::ModelStage::Production);

    auto verified = reg.verify_audit_chain();
    ASSERT_TRUE(verified.ok());
    EXPECT_TRUE(verified.value());
}

TEST(MlStages11To16, RegressionGatePassFailInconclusiveAndFormats) {
    TempDir tmp("stage15");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "eval.py");
        f << "print('eval')\n";
    }
    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());

    auto b1 = mgr.start_run(agent, "python eval.py", "ci", "base1", R"({"group":"base"})");
    auto c1 = mgr.start_run(agent, "python eval.py", "ci", "cand1", R"({"group":"cand"})");
    ASSERT_TRUE(b1.ok() && c1.ok());
    ASSERT_TRUE(
        mgr.metrics().append(b1.value().run_id, "val_acc", std::vector<zwirl::ml::MetricPoint>{{1, 10, 0.85}}).ok());
    ASSERT_TRUE(
        mgr.metrics().append(c1.value().run_id, "val_acc", std::vector<zwirl::ml::MetricPoint>{{1, 20, 0.88}}).ok());

    zwirl::ml::GateRequest pass_req;
    pass_req.metric = "val_acc";
    pass_req.baseline_ref = b1.value().run_id;
    pass_req.candidate_ref = c1.value().run_id;
    pass_req.direction = "max";
    auto pass_res = zwirl::ml::RegressionGate::evaluate(mgr, pass_req);
    ASSERT_TRUE(pass_res.ok());
    EXPECT_EQ(pass_res.value().outcome, zwirl::ml::GateOutcome::Pass);
    EXPECT_NE(zwirl::ml::RegressionGate::format_junit_xml(pass_res.value()).find("failures=\"0\""),
              std::string::npos);

    // Fail when candidate drops below baseline
    auto c2 = mgr.start_run(agent, "python eval.py", "ci", "cand2", R"({"group":"cand_bad"})");
    ASSERT_TRUE(c2.ok());
    ASSERT_TRUE(
        mgr.metrics().append(c2.value().run_id, "val_acc", std::vector<zwirl::ml::MetricPoint>{{1, 30, 0.70}}).ok());
    pass_req.candidate_ref = c2.value().run_id;
    auto fail_res = zwirl::ml::RegressionGate::evaluate(mgr, pass_req);
    ASSERT_TRUE(fail_res.ok());
    EXPECT_EQ(fail_res.value().outcome, zwirl::ml::GateOutcome::Fail);
    EXPECT_NE(zwirl::ml::RegressionGate::format_junit_xml(fail_res.value()).find("failures=\"1\""),
              std::string::npos);

    // Inconclusive when min_seeds not met
    pass_req.seed_group_param = "group";
    pass_req.min_seeds = 3;
    auto inc_res = zwirl::ml::RegressionGate::evaluate(mgr, pass_req);
    ASSERT_TRUE(inc_res.ok());
    EXPECT_EQ(inc_res.value().outcome, zwirl::ml::GateOutcome::Inconclusive);
}

TEST(MlStages11To16, SweepOptimumPruningAndIdempotentRestart) {
    TempDir tmp("stage16");
    std::vector<zwirl::ml::SweepParamSpec> space = {{"x", "float", -2.0, 2.0, {}}};

    {
        zwirl::ml::SweepController sw;
        ASSERT_TRUE(sw.open(tmp.path / ".zwirl").ok());
        ASSERT_TRUE(sw.create_sweep("quad", "loss", "min", space, 8).ok());

        for (int i = 0; i < 4; ++i) {
            auto t = sw.next_trial("quad");
            ASSERT_TRUE(t.ok() && t.value().has_value());
            // Simple quadratic f(x) = x^2 around 0
            std::string p = t.value()->params_json;
            auto pos = p.find(':');
            double x = std::stod(p.substr(pos + 1));
            if (i < 3) {
                (void)sw.report_intermediate("quad", t.value()->trial_index, 1, x * x);
                ASSERT_TRUE(sw.complete_trial("quad", t.value()->trial_index, x * x).ok());
            } else {
                // Inject poor intermediate value to trigger median pruning
                auto pruned = sw.report_intermediate("quad", t.value()->trial_index, 1, 999.0);
                ASSERT_TRUE(pruned.ok());
                EXPECT_TRUE(pruned.value());
            }
        }
    }

    // Restart controller: create_sweep is idempotent and resumes at trial_index 4 (no duplicates)
    zwirl::ml::SweepController sw2;
    ASSERT_TRUE(sw2.open(tmp.path / ".zwirl").ok());
    ASSERT_TRUE(sw2.create_sweep("quad", "loss", "min", space, 8).ok());
    auto t4 = sw2.next_trial("quad");
    ASSERT_TRUE(t4.ok() && t4.value().has_value());
    EXPECT_EQ(t4.value()->trial_index, 4u);
    ASSERT_TRUE(sw2.complete_trial("quad", 4, 0.01).ok());

    auto best = sw2.best_trial("quad");
    ASSERT_TRUE(best.ok() && best.value().has_value());
    EXPECT_EQ(best.value()->trial_index, 0u);
    EXPECT_NEAR(best.value()->objective_value, 0.0, 1e-9);
}

}  // namespace
