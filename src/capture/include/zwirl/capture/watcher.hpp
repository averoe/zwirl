#pragma once

#include "zwirl/capture/ignore.hpp"
#include "zwirl/core/error.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zwirl::capture {

enum class RawEventKind {
    Modified,
    Deleted
};

struct DebouncedEvent {
    std::string rel_path;
    RawEventKind kind{RawEventKind::Modified};
};

struct ScannedFile {
    std::string rel_path;
    std::uint64_t size{0};
    std::int64_t mtime_ns{0};
    std::uint32_t mode{0644};
    bool is_symlink{false};
};

/// Scans `root` for non-ignored regular files (and safe symlinks within `root`).
[[nodiscard]] core::Result<std::vector<ScannedFile>> scan_directory(
    const std::filesystem::path& root, const IgnoreRules& ignore);

/// Watches a project directory using `efsw` and debounces events per path
/// (30 ms quiet window, 500 ms max cap) before emitting batches.
class FileWatcher {
public:
    using BatchCallback = std::function<void(std::vector<DebouncedEvent>)>;

    FileWatcher(
        std::filesystem::path root,
        IgnoreRules ignore,
        BatchCallback on_batch,
        std::chrono::milliseconds quiet_period = std::chrono::milliseconds{30},
        std::chrono::milliseconds max_delay = std::chrono::milliseconds{500});
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    [[nodiscard]] core::Result<void> start();
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::capture
