#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"

struct sqlite3;

namespace zwirl::ml {

struct ArtifactFileEntry {
    std::string rel_path;
    std::string sha256;
    std::uint64_t size_bytes{0};
};

struct ArtifactRecord {
    std::string name;
    std::uint32_t version{1};
    std::string kind;  // dataset, model, figure, histogram, confusion_matrix, file
    std::string content_hash;
    std::string run_id;
    std::uint64_t total_bytes{0};
    std::uint64_t created_at_ms{0};
    std::string metadata_json;
    std::vector<ArtifactFileEntry> files;
};

struct LineageEdge {
    std::string run_id;
    std::string artifact_name;
    std::uint32_t version{1};
    std::string direction;  // "input" or "output"
    std::uint64_t recorded_at_ms{0};
};

class ArtifactStore {
public:
    ArtifactStore() = default;
    ~ArtifactStore();

    ArtifactStore(const ArtifactStore&) = delete;
    ArtifactStore& operator=(const ArtifactStore&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Logs a file or directory as a versioned artifact (`name:v1`, `name:v2`, ..., `latest`).
    /// Deduplicates content blobs by SHA-256 hash across versions.
    core::Result<ArtifactRecord> log_artifact(const std::string& run_id,
                                              const std::string& name,
                                              const std::filesystem::path& source_path,
                                              const std::string& kind = "file",
                                              const std::string& metadata_json = "{}");

    /// Records that a run consumed a specific artifact version (`name:vN` or `name:latest`).
    core::Result<void> use_artifact(const std::string& run_id, const std::string& ref);

    /// Resolves `name:vN`, `name:latest`, or bare `name` (latest).
    core::Result<ArtifactRecord> get_artifact(const std::string& ref) const;

    core::Result<std::vector<ArtifactRecord>> list_artifacts(const std::string& name = "") const;
    core::Result<std::vector<LineageEdge>> get_lineage(const std::string& run_id) const;

    core::Result<void> log_histogram(const std::string& run_id,
                                     const std::string& key,
                                     std::uint64_t step,
                                     const std::vector<double>& bin_edges,
                                     const std::vector<std::uint64_t>& counts);

    core::Result<void> log_confusion_matrix(const std::string& run_id,
                                            const std::string& key,
                                            std::uint64_t step,
                                            const std::vector<std::string>& labels,
                                            const std::vector<std::vector<std::uint64_t>>& matrix);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
