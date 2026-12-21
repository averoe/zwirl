#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"

struct sqlite3;

namespace zwirl::ml {

struct MediaRef {
    std::string digest;
    std::string mime_type;
    std::uint64_t size_bytes{0};
};

struct DataTableRow {
    std::uint64_t row_index{0};
    std::map<std::string, std::string> values;
    std::map<std::string, MediaRef> media;
};

struct DataTableSnapshot {
    std::string run_id;
    std::string table_name;
    std::uint64_t step{0};
    std::vector<std::string> columns;
    std::vector<DataTableRow> rows;
};

class DataTableStore {
public:
    DataTableStore() = default;
    ~DataTableStore();

    DataTableStore(const DataTableStore&) = delete;
    DataTableStore& operator=(const DataTableStore&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Stores media bytes once under `.zwirl/media/blobs/<blake3>` and returns a deduplicated ref.
    core::Result<MediaRef> put_media_bytes(const std::string& bytes,
                                           const std::string& mime_type = "image/png");
    core::Result<MediaRef> put_media_file(const std::filesystem::path& path,
                                          const std::string& mime_type = "image/png");

    /// Appends a batch of rows for `(run_id, table_name, step)`.
    core::Result<void> log_rows(const std::string& run_id,
                                const std::string& table_name,
                                std::uint64_t step,
                                const std::vector<std::string>& columns,
                                const std::vector<DataTableRow>& rows);

    core::Result<DataTableSnapshot> read_table(const std::string& run_id,
                                               const std::string& table_name,
                                               std::uint64_t step = 0,
                                               std::size_t limit = 5000,
                                               std::size_t offset = 0) const;

    /// Inner-joins two runs' tables on `join_col`.
    core::Result<DataTableSnapshot> join_tables(const std::string& run_a,
                                                const std::string& table_a,
                                                const std::string& run_b,
                                                const std::string& table_b,
                                                const std::string& join_col) const;

    std::size_t media_blob_count() const;

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
