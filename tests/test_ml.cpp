#include "zwirl/ml/checkpoint.hpp"
#include "zwirl/ml/metric_store.hpp"
#include "zwirl/ml/run_manager.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

using namespace zwirl::agent;
using namespace zwirl::core;
using namespace zwirl::ml;

namespace {

class TempDir {
public:
    TempDir()
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_ml_" + UuidV7::generate().to_string())) {
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

void write_valid_safetensors(const std::filesystem::path& p) {
    const std::string hdr = R"({"w":{"dtype":"F32","shape":[2],"data_offsets":[0,8]}})";
    const std::uint64_t hlen = hdr.size();
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&hlen), 8);
    out.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    const std::array<char, 8> data{};
    out.write(data.data(), 8);
}

void write_valid_pytorch_zip(const std::filesystem::path& p) {
    // Minimal ZIP End-of-Central-Directory record (22 bytes: PK\x05\x06 + 18 zero bytes)
    std::array<std::uint8_t, 22> eocd{};
    eocd[0] = 0x50;
    eocd[1] = 0x4B;
    eocd[2] = 0x05;
    eocd[3] = 0x06;
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(eocd.data()), 22);
}

}  // namespace

TEST(MlMetricStoreTest, AppendReadDownsampleAndTornTailRecovery) {
    TempDir dir;
    MetricStore store(dir.path() / ".zwirl" / "metrics");
    ASSERT_TRUE(store.init().ok());

    std::vector<MetricPoint> pts;
    for (int i = 0; i < 100; ++i) {
        pts.push_back(MetricPoint{i, 1000 + i, std::sin(static_cast<double>(i) * 0.1)});
    }
    ASSERT_TRUE(store.append("run-1", "loss", pts).ok());

    auto read1 = store.read_series("run-1", "loss");
    ASSERT_TRUE(read1.ok());
    ASSERT_EQ(read1.value().size(), 100u);

    auto down = store.read_downsampled("run-1", "loss", 20);
    ASSERT_TRUE(down.ok());
    EXPECT_LE(down.value().size(), 20u);
    EXPECT_GT(down.value().size(), 0u);

    // Simulate crash mid-write (append 11 garbage bytes to segment)
    const auto seg = dir.path() / ".zwirl" / "metrics" / "run-1" / "loss.seg";
    {
        std::ofstream app(seg, std::ios::binary | std::ios::app);
        app << "torn_bytes!";
    }

    auto read2 = store.read_series("run-1", "loss");
    ASSERT_TRUE(read2.ok());
    EXPECT_EQ(read2.value().size(), 100u);  // Earlier 100 points intact

    auto rep = store.repair_series("run-1", "loss");
    ASSERT_TRUE(rep.ok());
    EXPECT_EQ(rep.value(), 11u);
}

TEST(MlCheckpointTest, ValidatesSafetensorsAndPyTorchZipAndRejectsTruncated) {
    TempDir dir;
    const auto st_ok = dir.path() / "model.safetensors";
    const auto st_bad = dir.path() / "bad.safetensors";
    const auto pt_ok = dir.path() / "model.pt";
    const auto pt_bad = dir.path() / "bad.pt";

    write_valid_safetensors(st_ok);
    write_valid_pytorch_zip(pt_ok);

    // Truncated safetensors
    {
        std::ofstream out(st_bad, std::ios::binary);
        out << "short";
    }
    // Truncated pytorch zip
    {
        std::ofstream out(pt_bad, std::ios::binary);
        out << "PK\x03\x04incomplete_zip_payload_without_eocd";
    }

    EXPECT_TRUE(CheckpointValidator::validate(st_ok).valid);
    EXPECT_EQ(CheckpointValidator::validate(st_ok).format, CheckpointFormat::Safetensors);
    EXPECT_FALSE(CheckpointValidator::validate(st_bad).valid);

    EXPECT_TRUE(CheckpointValidator::validate(pt_ok).valid);
    EXPECT_EQ(CheckpointValidator::validate(pt_ok).format, CheckpointFormat::PyTorchZip);
    EXPECT_FALSE(CheckpointValidator::validate(pt_bad).valid);
}

TEST(MlRunManagerTest, RunLifecycleDiagnosticsAndHealthFix) {
    TempDir dir;
    {
        std::ofstream(dir.path() / "train.py") << "print('ok')\n";
    }
    WorkspaceAgent agent(dir.path());
    ASSERT_TRUE(agent.init("researcher").ok());

    RunManager runs(dir.path());
    ASSERT_TRUE(runs.open().ok());

    auto r1 = runs.start_run(agent, "python train.py", "exp-1", "baseline");
    ASSERT_TRUE(r1.ok());

    // Log diverging + NaN loss
    const std::vector<MetricPoint> bad_loss = {
        {1, 100, 1.0},
        {2, 200, 2.0},
        {3, 300, 6.0},
        {4, 400, std::numeric_limits<double>::quiet_NaN()},
    };
    ASSERT_TRUE(runs.metrics().append(r1.value().run_id, "train/loss", bad_loss).ok());

    const auto st_ok = dir.path() / "ckpt.safetensors";
    write_valid_safetensors(st_ok);
    auto cp = runs.register_checkpoint(agent, r1.value().run_id, 4, st_ok, 0.9);
    ASSERT_TRUE(cp.ok());

    auto finished = runs.finish_run(agent, r1.value().run_id, RunStatus::Finished, 0, "done\n", "");
    ASSERT_TRUE(finished.ok());
    EXPECT_TRUE(finished.value().final_seal.has_value());

    auto diags = runs.diagnose_run(r1.value().run_id);
    ASSERT_TRUE(diags.ok());
    EXPECT_GE(diags.value().size(), 1u);

    auto health = runs.health_check(agent, true);
    ASSERT_TRUE(health.ok());
    EXPECT_TRUE(health.value().healthy);
}
