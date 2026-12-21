#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/run_manager.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class CellSource {
    Recorded,
    Manual,
    Computed,
    External,
    Imported,
};

std::string cell_source_to_string(CellSource src);
CellSource cell_source_from_string(const std::string& s);

struct TableCell {
    std::string value;
    CellSource source{CellSource::Recorded};
    std::uint64_t updated_at_ms{0};
};

struct TableEditRecord {
    std::int64_t id{0};
    std::string run_id;
    std::string column;
    std::string old_value;
    std::string new_value;
    CellSource source{CellSource::Manual};
    std::string note;
    std::uint64_t edited_at_ms{0};
};

struct TableRow {
    std::string run_id;
    std::string name;
    std::string status;
    double duration_sec{0.0};
    bool is_external{false};
    std::map<std::string, TableCell> cells;
};

struct SeedStats {
    std::string group_value;
    std::string metric_column;
    std::size_t count{0};
    double mean{0.0};
    double stddev{0.0};
    double ci95_low{0.0};
    double ci95_high{0.0};
    bool low_sample_warning{false};
};

struct ResultsTableView {
    std::vector<std::string> columns;
    std::vector<TableRow> rows;
};

class ResultsTable {
public:
    ResultsTable() = default;
    ~ResultsTable();

    ResultsTable(const ResultsTable&) = delete;
    ResultsTable& operator=(const ResultsTable&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Sets a manual or imported cell value for a run, preserving change history.
    /// Rejects attempts to overwrite recorded run/param/metric columns.
    core::Result<void> set_manual_cell(const std::string& run_id,
                                       const std::string& column,
                                       const std::string& value,
                                       CellSource source = CellSource::Manual,
                                       const std::string& note = "");

    /// Adds an external baseline row (source = External).
    core::Result<void> add_external_row(const std::string& row_id,
                                        const std::string& name,
                                        const std::map<std::string, std::string>& cells);

    core::Result<std::vector<TableEditRecord>> get_edit_history(const std::string& run_id,
                                                                const std::string& column = "") const;

    core::Result<ResultsTableView> build_table(
        RunManager& mgr,
        const std::string& query = "",
        const std::string& sort_by = "",
        bool descending = false,
        const std::map<std::string, std::string>& computed_cols = {},
        const std::vector<std::string>& visible_cols = {}) const;

    static std::vector<SeedStats> compute_seed_stats(const std::vector<TableRow>& rows,
                                                     const std::string& group_by_col,
                                                     const std::string& metric_col);

    static std::string export_csv(const ResultsTableView& view);
    static std::string export_markdown(const ResultsTableView& view);
    static std::string export_latex(const ResultsTableView& view);
    static std::string export_html_report(const ResultsTableView& view,
                                          const std::string& title = "Zwirl ML Experiment Report",
                                          const std::vector<SeedStats>& seed_stats = {});

    /// Imports CSV rows, merging manual/imported columns by run_id without overwriting recorded values.
    core::Result<std::size_t> import_csv(RunManager& mgr, const std::string& csv_content);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
