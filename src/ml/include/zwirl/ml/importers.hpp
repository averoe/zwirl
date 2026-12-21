#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"
#include "zwirl/ml/run_manager.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class ImportSource {
    Mlflow,
    Dvc,
    TensorBoard,
    Wandb,
    Csv,
};

std::string import_source_to_string(ImportSource s);
ImportSource import_source_from_string(const std::string& s);

struct ImportReport {
    ImportSource source{ImportSource::Mlflow};
    bool dry_run{false};
    std::size_t runs_discovered{0};
    std::size_t runs_imported{0};
    std::size_t runs_skipped{0};
    std::size_t metrics_imported{0};
    std::size_t params_imported{0};
    std::vector<std::string> imported_run_ids;
    std::vector<std::string> warnings;
};

class ImporterEngine {
public:
    ImporterEngine() = default;
    ~ImporterEngine();

    ImporterEngine(const ImporterEngine&) = delete;
    ImporterEngine& operator=(const ImporterEngine&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    core::Result<ImportReport> import_from(agent::WorkspaceAgent& agent,
                                           RunManager& mgr,
                                           ImportSource source,
                                           const std::filesystem::path& source_path,
                                           bool dry_run = false);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
    bool already_imported(const std::string& source_kind,
                          const std::string& source_run_id) const;
    void record_imported(const std::string& source_kind,
                         const std::string& source_run_id,
                         const std::string& zwirl_run_id);
};

}  // namespace zwirl::ml
