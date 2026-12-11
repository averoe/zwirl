#include "zwirl/core/ids.hpp"
#include "zwirl/store/meta_db.hpp"
#include "zwirl/store/object_store.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace zwirl::core;
using namespace zwirl::store;

namespace {

class TempDir {
public:
    explicit TempDir(std::string name)
        : path_(std::filesystem::temp_directory_path() /
                ("zwirl_test_" + std::move(name) + "_" + UuidV7::generate().to_string())) {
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

}  // namespace

TEST(ObjectStoreTest, PutGetVerifyAndCorruptDetection) {
    TempDir tmp("objstore");
    ObjectStore store(tmp.path() / ".zwirl");
    ASSERT_TRUE(store.init().ok());

    const std::string payload = "int main() { return 0; }\n";
    const auto bytes = std::as_bytes(std::span{payload.data(), payload.size()});

    auto h1 = store.put_bytes(bytes);
    ASSERT_TRUE(h1.ok());
    EXPECT_TRUE(store.exists(h1.value()));

    // Deduplication: putting same bytes returns same hash
    auto h2 = store.put_bytes(bytes);
    ASSERT_TRUE(h2.ok());
    EXPECT_EQ(h1.value(), h2.value());

    auto got = store.get_bytes(h1.value());
    ASSERT_TRUE(got.ok());
    std::string roundtrip(reinterpret_cast<const char*>(got.value().data()), got.value().size());
    EXPECT_EQ(roundtrip, payload);

    EXPECT_TRUE(store.verify(h1.value()).ok());

    // Corrupt object on disk -> verify must fail
    {
        std::ofstream corrupt(store.object_path(h1.value()), std::ios::binary | std::ios::trunc);
        corrupt << "corrupted bytes";
    }
    EXPECT_FALSE(store.verify(h1.value()).ok());
}

TEST(MetaDbTest, AtomicCaptureCommitAndQuery) {
    TempDir tmp("metadb");
    MetaDb db(tmp.path() / ".zwirl" / "meta.db");
    ASSERT_TRUE(db.open().ok());

    const auto proj_id = UuidV7::generate();
    const auto ws_id = UuidV7::generate();
    const auto file_id = UuidV7::generate();
    const auto hash = Blake3Hash::from_string("file content");

    WorkspaceRecord ws{ws_id, "main", "alice", std::nullopt, std::nullopt, std::nullopt, "active"};
    ASSERT_TRUE(db.upsert_workspace(ws).ok());

    JournalEvent ev;
    ev.event_id = UuidV7::generate();
    ev.project_id = proj_id;
    ev.workspace_id = ws_id;
    ev.device_id = "dev-1";
    ev.actor_ids = {"alice"};
    ev.seq = 1;
    ev.type = EventType::FileCreated;
    ev.objects = {hash};
    ev.payload_json = R"({"path":"src/main.cpp"})";

    FileEntry fe{file_id, ws_id, "src/main.cpp", hash, 12, 1000, 0644};

    std::vector<CaptureCommitItem> items;
    items.push_back(CaptureCommitItem{ev, fe, std::nullopt});
    ASSERT_TRUE(db.commit_captures(items).ok());

    auto got_file = db.get_file(ws_id, "src/main.cpp");
    ASSERT_TRUE(got_file.ok());
    ASSERT_TRUE(got_file.value().has_value());
    EXPECT_EQ(got_file.value()->file_id, file_id);
    EXPECT_EQ(got_file.value()->hash, hash);

    auto events = db.list_events(ws_id, 0);
    ASSERT_TRUE(events.ok());
    ASSERT_EQ(events.value().size(), 1u);
    EXPECT_EQ(events.value()[0].seq, 1u);

    EXPECT_TRUE(db.integrity_check().ok());
}
