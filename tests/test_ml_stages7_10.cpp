#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/ml/artifacts.hpp"
#include "zwirl/ml/job_queue.hpp"
#include "zwirl/ml/reconstruct.hpp"
#include "zwirl/ml/results_table.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() / ("zwirl_ml_7_10_" + suffix);
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST(MlStages7To10, ResultsTableManualComputedSeedStatsAndExports) {
    TempDir tmp("stage7");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "train.py");
        f << "print('train')\n";
    }

    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());

    auto r1 = mgr.start_run(agent, "python train.py --seed 1", "exp1", "run1",
                            R"({"seed":1,"group":"resnet"})");
    ASSERT_TRUE(r1.ok()) << r1.error().message;
    ASSERT_TRUE(
        mgr.metrics().append(r1.value().run_id, "val_acc", std::vector<zwirl::ml::MetricPoint>{{1, 100, 0.80}}).ok());
    ASSERT_TRUE(
        mgr.finish_run(agent, r1.value().run_id, zwirl::ml::RunStatus::Finished, 0).ok());

    auto r2 = mgr.start_run(agent, "python train.py --seed 2", "exp1", "run2",
                            R"({"seed":2,"group":"resnet"})");
    ASSERT_TRUE(r2.ok()) << r2.error().message;
    ASSERT_TRUE(
        mgr.metrics().append(r2.value().run_id, "val_acc", std::vector<zwirl::ml::MetricPoint>{{1, 200, 0.90}}).ok());
    ASSERT_TRUE(
        mgr.finish_run(agent, r2.value().run_id, zwirl::ml::RunStatus::Finished, 0).ok());

    zwirl::ml::ResultsTable tbl;
    ASSERT_TRUE(tbl.open(tmp.path / ".zwirl").ok());

    // Cannot overwrite recorded column
    EXPECT_FALSE(tbl.set_manual_cell(r1.value().run_id, "metrics.val_acc.last", "0.99").ok());

    // Manual cell + edit history
    ASSERT_TRUE(tbl.set_manual_cell(r1.value().run_id, "note", "first",
                                    zwirl::ml::CellSource::Manual, "init").ok());
    ASSERT_TRUE(tbl.set_manual_cell(r1.value().run_id, "note", "baseline",
                                    zwirl::ml::CellSource::Manual, "refined").ok());
    auto hist = tbl.get_edit_history(r1.value().run_id, "note");
    ASSERT_TRUE(hist.ok());
    EXPECT_EQ(hist.value().size(), 2u);
    EXPECT_EQ(hist.value()[1].old_value, "first");
    EXPECT_EQ(hist.value()[1].new_value, "baseline");

    // External baseline row
    ASSERT_TRUE(tbl.add_external_row("paper-2024", "SOTA Paper", {{"metrics.val_acc.last", "0.85"}}).ok());

    // CSV import merges by run_id without overwriting recorded metrics
    std::string csv_in = "run_id,tag,metrics.val_acc.last\n" + r2.value().run_id + ",winner,0.11\n";
    auto imp = tbl.import_csv(mgr, csv_in);
    ASSERT_TRUE(imp.ok());
    EXPECT_EQ(imp.value(), 1u);

    auto view = tbl.build_table(mgr, "status=finished", "metrics.val_acc.last", true,
                                {{"gain", "metrics.val_acc.last - 0.75"}});
    ASSERT_TRUE(view.ok());
    ASSERT_EQ(view.value().rows.size(), 2u);
    EXPECT_EQ(view.value().rows[0].run_id, r2.value().run_id);
    EXPECT_EQ(view.value().rows[0].cells.at("tag").source, zwirl::ml::CellSource::Imported);
    EXPECT_EQ(view.value().rows[0].cells.at("metrics.val_acc.last").value, "0.9");
    EXPECT_EQ(view.value().rows[0].cells.at("gain").source, zwirl::ml::CellSource::Computed);

    auto stats = zwirl::ml::ResultsTable::compute_seed_stats(
        view.value().rows, "params.group", "metrics.val_acc.last");
    ASSERT_EQ(stats.size(), 1u);
    EXPECT_EQ(stats[0].count, 2u);
    EXPECT_TRUE(stats[0].low_sample_warning);
    EXPECT_NEAR(stats[0].mean, 0.85, 1e-6);

    auto html = zwirl::ml::ResultsTable::export_html_report(view.value(), "Report", stats);
    EXPECT_NE(html.find("src-recorded"), std::string::npos);
    EXPECT_NE(html.find("Seed Statistics"), std::string::npos);
    EXPECT_NE(zwirl::ml::ResultsTable::export_markdown(view.value()).find("| run_id |"),
              std::string::npos);
    EXPECT_NE(zwirl::ml::ResultsTable::export_latex(view.value()).find("\\begin{tabular}"),
              std::string::npos);
}

TEST(MlStages7To10, ArtifactsVersioningDedupLineageAndHistograms) {
    TempDir tmp("stage8");
    zwirl::ml::ArtifactStore store;
    ASSERT_TRUE(store.open(tmp.path / ".zwirl").ok());

    auto dir = tmp.path / "dataset";
    std::filesystem::create_directories(dir);
    {
        std::ofstream f1(dir / "a.txt");
        f1 << "hello";
        std::ofstream f2(dir / "b.txt");
        f2 << "world";
    }

    auto v1 = store.log_artifact("run-1", "ds", dir, "dataset");
    ASSERT_TRUE(v1.ok());
    EXPECT_EQ(v1.value().version, 1u);
    EXPECT_EQ(v1.value().files.size(), 2u);

    // Identical content deduplicates to v1
    auto v1_dup = store.log_artifact("run-1", "ds", dir, "dataset");
    ASSERT_TRUE(v1_dup.ok());
    EXPECT_EQ(v1_dup.value().version, 1u);

    // Modify one file -> v2 created
    {
        std::ofstream f2(dir / "b.txt");
        f2 << "world-updated";
    }
    auto v2 = store.log_artifact("run-1", "ds", dir, "dataset");
    ASSERT_TRUE(v2.ok());
    EXPECT_EQ(v2.value().version, 2u);

    ASSERT_TRUE(store.use_artifact("run-2", "ds:v1").ok());
    auto lin1 = store.get_lineage("run-1");
    auto lin2 = store.get_lineage("run-2");
    ASSERT_TRUE(lin1.ok() && lin2.ok());
    EXPECT_EQ(lin1.value().size(), 2u);
    EXPECT_EQ(lin1.value()[0].direction, "output");
    EXPECT_EQ(lin2.value().size(), 1u);
    EXPECT_EQ(lin2.value()[0].direction, "input");
    EXPECT_EQ(lin2.value()[0].version, 1u);

    ASSERT_TRUE(store.log_histogram("run-2", "weights", 10, {0.0, 0.5, 1.0}, {3, 7}).ok());
    ASSERT_TRUE(store.log_confusion_matrix("run-2", "cm", 10, {"cat", "dog"}, {{8, 2}, {1, 9}}).ok());
}

TEST(MlStages7To10, ReconstructAtStepAndRatings) {
    TempDir tmp("stage9");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream src(tmp.path / "train.py");
        src << "print('ok')\n";
    }

    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());
    auto run = mgr.start_run(agent, "python train.py", "exp", "r1", "{}");
    ASSERT_TRUE(run.ok());
    ASSERT_TRUE(mgr.metrics()
                    .append(run.value().run_id, "loss",
                            std::vector<zwirl::ml::MetricPoint>{{1, 10, 1.0}, {5, 20, 0.5}, {10, 30, 0.2}})
                    .ok());

    auto ckpt_file = tmp.path / "model.safetensors";
    {
        // Valid minimal safetensors: 8-byte little endian header length (2) + "{}"
        std::ofstream out(ckpt_file, std::ios::binary);
        std::uint64_t hdr_len = 2;
        out.write(reinterpret_cast<const char*>(&hdr_len), 8);
        out.write("{}", 2);
    }
    ASSERT_TRUE(mgr.register_checkpoint(agent, run.value().run_id, 5, ckpt_file, 0.5).ok());
    ASSERT_TRUE(mgr.finish_run(agent, run.value().run_id, zwirl::ml::RunStatus::Finished, 0).ok());

    auto view = zwirl::ml::ReconstructEngine::inspect_state(
        mgr, tmp.path / ".zwirl", run.value().run_id + "@5");
    ASSERT_TRUE(view.ok());
    ASSERT_EQ(view.value().metrics.size(), 1u);
    EXPECT_EQ(view.value().metrics[0].count, 2u);
    EXPECT_NEAR(view.value().metrics[0].last_val, 0.5, 1e-6);
    EXPECT_EQ(view.value().checkpoints.size(), 1u);

    auto rep = zwirl::ml::ReconstructEngine::resume_state(
        mgr, tmp.path, tmp.path / ".zwirl", run.value().run_id + "@5");
    ASSERT_TRUE(rep.ok());
    EXPECT_TRUE(rep.value().code_restored);
    EXPECT_TRUE(rep.value().checkpoint_valid);
    EXPECT_FALSE(rep.value().env_matched);
    EXPECT_FALSE(rep.value().data_matched);
    EXPECT_EQ(rep.value().rating, zwirl::ml::ReproRating::Degraded);
    EXPECT_TRUE(std::filesystem::exists(rep.value().workspace_dir / "reconstruct_report.json"));
}

TEST(MlStages7To10, JobQueuePriorityDependenciesRetriesAndRecurring) {
    TempDir tmp("stage10");
    zwirl::ml::JobQueue jq;
    ASSERT_TRUE(jq.open(tmp.path / ".zwirl").ok());

    zwirl::ml::JobSubmitRequest low_req;
    low_req.command = "echo low";
    low_req.priority = 1;
    low_req.gpus_required = 1;
    auto low_job = jq.submit(low_req);
    ASSERT_TRUE(low_job.ok());

    zwirl::ml::JobSubmitRequest high_req;
    high_req.command = "echo high";
    high_req.priority = 10;
    high_req.gpus_required = 1;
    high_req.every_sec = 60;
    auto high_job = jq.submit(high_req);
    ASSERT_TRUE(high_job.ok());

    zwirl::ml::JobSubmitRequest dep_req;
    dep_req.command = "echo after";
    dep_req.priority = 100;
    dep_req.after_job_id = high_job.value().job_id;
    auto dep_job = jq.submit(dep_req);
    ASSERT_TRUE(dep_job.ok());

    zwirl::ml::ResourcePool pool;
    pool.available_gpus = {0};

    // dep_job has highest priority but is blocked by high_job; high_job runs first.
    auto s1 = jq.schedule_next(pool);
    ASSERT_TRUE(s1.ok() && s1.value().has_value());
    EXPECT_EQ(s1.value()->job_id, high_job.value().job_id);
    EXPECT_EQ(s1.value()->assigned_gpus, "0");

    // Preempted job retries automatically.
    auto preempt = jq.complete_job(high_job.value().job_id, 1, 5000, true, false, "SIGUSR1");
    ASSERT_TRUE(preempt.ok());
    EXPECT_EQ(preempt.value().status, zwirl::ml::JobStatus::Queued);
    EXPECT_EQ(preempt.value().retry_count, 1u);

    // Succeed -> unlocks dep_job and enqueues recurring instance.
    auto ok_res = jq.complete_job(high_job.value().job_id, 0, 5000);
    ASSERT_TRUE(ok_res.ok());
    EXPECT_EQ(ok_res.value().status, zwirl::ml::JobStatus::Succeeded);

    pool.available_gpus = {0};
    auto s2 = jq.schedule_next(pool);
    ASSERT_TRUE(s2.ok() && s2.value().has_value());
    EXPECT_EQ(s2.value()->job_id, dep_job.value().job_id);

    // Fast deterministic error does NOT retry.
    auto fast_fail = jq.complete_job(dep_job.value().job_id, 2, 100, false, false, "SyntaxError");
    ASSERT_TRUE(fast_fail.ok());
    EXPECT_EQ(fast_fail.value().status, zwirl::ml::JobStatus::Failed);
}

}  // namespace
