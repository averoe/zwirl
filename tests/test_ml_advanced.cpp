#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/distributed.hpp"
#include "zwirl/ml/job_queue.hpp"
#include "zwirl/ml/run_manager.hpp"
#include "zwirl/ml/telemetry.hpp"
#include "zwirl/ml/tui.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() / ("zwirl_ml_adv_" + suffix);
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST(MlAdvancedFeatures, DistributedRankMetricReductionAndCheckpointBarrier) {
    TempDir tmp("dist");
    zwirl::ml::MetricStore metrics(tmp.path / ".zwirl" / "metrics");
    ASSERT_TRUE(metrics.init().ok());

    zwirl::ml::DistributedCoordinator dist;
    ASSERT_TRUE(dist.open(tmp.path / ".zwirl").ok());

    // Mean reduction across 2 ranks
    auto r0 = dist.report_rank_metric(metrics, "ddp-run", "loss", 10, 0, 2, 0.8, zwirl::ml::ReduceOp::Mean);
    ASSERT_TRUE(r0.ok());
    EXPECT_FALSE(r0.value().committed);

    auto r1 = dist.report_rank_metric(metrics, "ddp-run", "loss", 10, 1, 2, 0.4, zwirl::ml::ReduceOp::Mean);
    ASSERT_TRUE(r1.ok());
    EXPECT_TRUE(r1.value().committed);
    EXPECT_NEAR(r1.value().reduced_value, 0.6, 1e-9);

    // Sum reduction across 2 ranks (e.g. throughput)
    auto t0 = dist.report_rank_metric(metrics, "ddp-run", "samples_sec", 10, 0, 2, 120.0, zwirl::ml::ReduceOp::Sum);
    auto t1 = dist.report_rank_metric(metrics, "ddp-run", "samples_sec", 10, 1, 2, 130.0, zwirl::ml::ReduceOp::Sum);
    ASSERT_TRUE(t0.ok() && t1.ok());
    EXPECT_TRUE(t1.value().committed);
    EXPECT_NEAR(t1.value().reduced_value, 250.0, 1e-9);

    auto series = metrics.read_series("ddp-run", "loss");
    ASSERT_TRUE(series.ok());
    ASSERT_EQ(series.value().size(), 1u);
    EXPECT_NEAR(series.value()[0].value, 0.6, 1e-9);

    // Synchronized checkpoint barrier
    auto b0 = dist.arrive_checkpoint_barrier("ddp-run", 10, 0, 2, "b3:rank0");
    ASSERT_TRUE(b0.ok());
    EXPECT_FALSE(b0.value().released);

    auto b1 = dist.arrive_checkpoint_barrier("ddp-run", 10, 1, 2, "b3:rank1");
    ASSERT_TRUE(b1.ok());
    EXPECT_TRUE(b1.value().released);
    EXPECT_TRUE(b1.value().coherent_digest.starts_with("b3:"));
}

TEST(MlAdvancedFeatures, HardwareTelemetrySamplerDetectsNearOomAndBottleneck) {
    TempDir tmp("telemetry");
    zwirl::ml::MetricStore metrics(tmp.path / ".zwirl" / "metrics");
    ASSERT_TRUE(metrics.init().ok());

    zwirl::ml::HardwareTelemetrySampler sampler;
    auto real_sample = sampler.sample_once();
    EXPECT_GT(real_sample.timestamp_ms, 0);

    // Synthetic sample triggering NEAR_VRAM_OOM and DATALOADER_BOTTLENECK
    zwirl::ml::TelemetrySample bottleneck;
    bottleneck.timestamp_ms = 1000;
    bottleneck.cpu_pct = 90.0;
    bottleneck.ram_used_mb = 4096.0;
    bottleneck.ram_total_mb = 16384.0;
    bottleneck.gpu_available = true;
    bottleneck.gpu_util_pct = 12.0;
    bottleneck.vram_used_mb = 15500.0;
    bottleneck.vram_total_mb = 16384.0;
    bottleneck.disk_read_mb = 800.0;

    auto diags = sampler.record_and_analyze(metrics, "run-hw", 5, bottleneck);
    EXPECT_GE(diags.size(), 2u);
    bool saw_oom = false, saw_dl = false;
    for (const auto& d : diags) {
        if (d.code == "NEAR_VRAM_OOM") saw_oom = true;
        if (d.code == "DATALOADER_BOTTLENECK") saw_dl = true;
    }
    EXPECT_TRUE(saw_oom);
    EXPECT_TRUE(saw_dl);
    EXPECT_NEAR(sampler.vram_peak_mb(), 15500.0, 1e-6);

    auto gpu_series = metrics.read_series("run-hw", "sys.gpu_util_pct");
    ASSERT_TRUE(gpu_series.ok());
    ASSERT_EQ(gpu_series.value().size(), 1u);
}

TEST(MlAdvancedFeatures, TerminalDashboardRendersSparklinesQueueAndAlerts) {
    TempDir tmp("tui");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "train.py");
        f << "print('ok')\n";
    }
    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());
    auto run = mgr.start_run(agent, "python train.py", "exp", "tui-run");
    ASSERT_TRUE(run.ok());
    ASSERT_TRUE(mgr.metrics()
                    .append(run.value().run_id, "loss",
                            std::vector<zwirl::ml::MetricPoint>{{1, 10, 1.0}, {2, 20, 0.5}, {3, 30, 0.2}})
                    .ok());

    zwirl::ml::JobQueue jq;
    ASSERT_TRUE(jq.open(tmp.path / ".zwirl").ok());
    zwirl::ml::JobSubmitRequest jreq;
    jreq.command = "python eval.py";
    jreq.priority = 5;
    ASSERT_TRUE(jq.submit(jreq).ok());

    zwirl::ml::TelemetrySample sample;
    sample.cpu_pct = 42.5;
    sample.ram_used_mb = 2048.0;
    sample.ram_total_mb = 8192.0;

    zwirl::ml::TuiOptions opts;
    opts.focus_run_id = run.value().run_id;
    opts.ascii_only = true;
    opts.sparkline_width = 16;

    auto frame = zwirl::ml::TerminalDashboard::render_frame(mgr, tmp.path / ".zwirl", sample, opts);
    EXPECT_NE(frame.find("Zwirl ML Live Dashboard"), std::string::npos);
    EXPECT_NE(frame.find("loss"), std::string::npos);
    EXPECT_NE(frame.find("python eval.py"), std::string::npos);
    EXPECT_NE(frame.find("[Alerts]"), std::string::npos);
}

}  // namespace
