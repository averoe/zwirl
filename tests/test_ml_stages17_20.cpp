#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/ml/health_bundle.hpp"
#include "zwirl/ml/importers.hpp"
#include "zwirl/ml/run_manager.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() / ("zwirl_ml_17_20_" + suffix);
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void append_varint(std::string& out, std::uint64_t v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

std::string make_tfevent_scalar_record(std::int64_t step, const std::string& tag, float val) {
    // Summary.Value: field 1 tag (wire 2), field 2 simple_value (wire 5)
    std::string val_msg;
    append_varint(val_msg, (1u << 3) | 2u);
    append_varint(val_msg, tag.size());
    val_msg += tag;
    append_varint(val_msg, (2u << 3) | 5u);
    char fbytes[4];
    std::memcpy(fbytes, &val, 4);
    val_msg.append(fbytes, 4);

    // Summary: field 1 value (wire 2)
    std::string sum_msg;
    append_varint(sum_msg, (1u << 3) | 2u);
    append_varint(sum_msg, val_msg.size());
    sum_msg += val_msg;

    // Event: field 2 step (wire 0), field 5 summary (wire 2)
    std::string ev_msg;
    append_varint(ev_msg, (2u << 3) | 0u);
    append_varint(ev_msg, static_cast<std::uint64_t>(step));
    append_varint(ev_msg, (5u << 3) | 2u);
    append_varint(ev_msg, sum_msg.size());
    ev_msg += sum_msg;

    // TFRecord framing: u64 len + u32 crc + payload + u32 crc
    std::string rec;
    std::uint64_t len = ev_msg.size();
    char lbytes[8];
    std::memcpy(lbytes, &len, 8);
    rec.append(lbytes, 8);
    rec.append(4, '\0');
    rec += ev_msg;
    rec.append(4, '\0');
    return rec;
}

TEST(MlStages17To20, ImportersIdempotentMlflowWandbDvcTensorBoardCsv) {
    TempDir tmp("stage17");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "train.py");
        f << "print('ok')\n";
    }
    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());
    zwirl::ml::ImporterEngine imp;
    ASSERT_TRUE(imp.open(tmp.path / ".zwirl").ok());

    // 1. MLflow
    auto ml_run = tmp.path / "mlruns" / "0" / "run_abc";
    std::filesystem::create_directories(ml_run / "params");
    std::filesystem::create_directories(ml_run / "metrics");
    {
        std::ofstream m(ml_run / "meta.yaml");
        m << "run_uuid: run_abc\nrun_name: resnet-mlflow\n";
        std::ofstream p(ml_run / "params" / "lr");
        p << "0.001";
        std::ofstream met(ml_run / "metrics" / "loss");
        met << "1700000000 0.42 1\n1700000001 0.21 2\n";
    }
    auto dry = imp.import_from(agent, mgr, zwirl::ml::ImportSource::Mlflow, tmp.path / "mlruns", true);
    ASSERT_TRUE(dry.ok());
    EXPECT_EQ(dry.value().runs_discovered, 1u);
    EXPECT_EQ(dry.value().runs_imported, 1u);

    auto r1 = imp.import_from(agent, mgr, zwirl::ml::ImportSource::Mlflow, tmp.path / "mlruns", false);
    ASSERT_TRUE(r1.ok());
    EXPECT_EQ(r1.value().runs_imported, 1u);
    EXPECT_EQ(r1.value().metrics_imported, 2u);

    // Re-importing changes nothing
    auto r1_again =
        imp.import_from(agent, mgr, zwirl::ml::ImportSource::Mlflow, tmp.path / "mlruns", false);
    ASSERT_TRUE(r1_again.ok());
    EXPECT_EQ(r1_again.value().runs_imported, 0u);
    EXPECT_EQ(r1_again.value().runs_skipped, 1u);

    // 2. TensorBoard TFRecord
    auto tb_dir = tmp.path / "tb_logs";
    std::filesystem::create_directories(tb_dir);
    {
        std::ofstream tb(tb_dir / "events.out.tfevents.1", std::ios::binary);
        tb << make_tfevent_scalar_record(10, "val_acc", 0.91f);
    }
    auto tb_res = imp.import_from(agent, mgr, zwirl::ml::ImportSource::TensorBoard, tb_dir, false);
    ASSERT_TRUE(tb_res.ok());
    EXPECT_EQ(tb_res.value().runs_imported, 1u);
    EXPECT_EQ(tb_res.value().metrics_imported, 1u);

    // 3. W&B offline run
    auto wb_files = tmp.path / "wandb" / "run-20260101-xyz" / "files";
    std::filesystem::create_directories(wb_files);
    {
        std::ofstream cfg(wb_files / "config.yaml");
        cfg << "batch_size: 64\n";
        std::ofstream hist(wb_files / "wandb-history.jsonl");
        hist << R"({"_step": 1, "acc": 0.88})" << "\n";
    }
    auto wb_res =
        imp.import_from(agent, mgr, zwirl::ml::ImportSource::Wandb, tmp.path / "wandb", false);
    ASSERT_TRUE(wb_res.ok());
    EXPECT_EQ(wb_res.value().runs_imported, 1u);

    // 4. DVC
    auto dvc_dir = tmp.path / "dvc_proj";
    std::filesystem::create_directories(dvc_dir);
    {
        std::ofstream m(dvc_dir / "metrics.json");
        m << R"({"f1": 0.93})";
    }
    auto dvc_res = imp.import_from(agent, mgr, zwirl::ml::ImportSource::Dvc, dvc_dir, false);
    ASSERT_TRUE(dvc_res.ok());
    EXPECT_EQ(dvc_res.value().runs_imported, 1u);
}

TEST(MlStages17To20, DeepHealthRepairAndRedactedSupportBundle) {
    TempDir tmp("stage18");
    zwirl::agent::WorkspaceAgent agent(tmp.path);
    ASSERT_TRUE(agent.init("tester").ok());
    {
        std::ofstream f(tmp.path / "secret_cfg.py");
        f << "SLACK_TOKEN = \"xoxb-1234567890-secret-token\"\n";
    }

    zwirl::ml::RunManager mgr(tmp.path);
    ASSERT_TRUE(mgr.open().ok());
    auto open_run = mgr.start_run(agent, "python train.py", "exp", "orphaned");
    ASSERT_TRUE(open_run.ok());

    // Inject torn metric segment + temp file
    auto seg_path = tmp.path / ".zwirl" / "metrics" / open_run.value().run_id / "loss.seg";
    std::filesystem::create_directories(seg_path.parent_path());
    {
        std::ofstream sf(seg_path, std::ios::binary);
        sf << "12345";  // 5 torn bytes (not multiple of 28)
        std::ofstream tf(tmp.path / ".zwirl" / "leftover.tmp");
        tf << "tmp";
    }

    auto rep = zwirl::ml::HealthChecker::run_deep_check(agent, mgr, tmp.path, true, true);
    ASSERT_TRUE(rep.ok());
    EXPECT_GE(rep.value().repaired_segments, 1u);
    EXPECT_GE(rep.value().removed_tmp_files, 1u);
    EXPECT_EQ(rep.value().marked_lost_runs, 1u);
    EXPECT_GE(rep.value().secret_findings, 1u);

    auto bundle_path = tmp.path / "support_bundle.json";
    auto bres = zwirl::ml::HealthChecker::write_support_bundle(rep.value(), tmp.path, bundle_path);
    ASSERT_TRUE(bres.ok());
    std::ifstream in(bundle_path);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content.find(tmp.path.string()), std::string::npos);
    EXPECT_EQ(content.find("xoxb-1234567890-secret-token"), std::string::npos);
}

TEST(MlStages17To20, ScaleBenchmarkMetricIngestionAndDownsampling) {
    TempDir tmp("stage19");
    zwirl::ml::MetricStore store(tmp.path / ".zwirl" / "metrics");
    ASSERT_TRUE(store.init().ok());

    constexpr std::size_t kPoints = 50000;
    std::vector<zwirl::ml::MetricPoint> pts;
    pts.reserve(kPoints);
    for (std::size_t i = 0; i < kPoints; ++i) {
        pts.push_back({static_cast<std::int64_t>(i), static_cast<std::int64_t>(i * 10),
                       1.0 / static_cast<double>(i + 1)});
    }

    auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(store.append("bench-run", "loss", pts).ok());
    auto ds = store.read_downsampled("bench-run", "loss", 200);
    auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    ASSERT_TRUE(ds.ok());
    EXPECT_LE(ds.value().size(), 202u);
    EXPECT_LT(elapsed_ms, 5000);
}

}  // namespace
