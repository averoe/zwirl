#include "zwirl/capture/watcher.hpp"

#include <efsw/efsw.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace zwirl::capture {

namespace {

std::int64_t to_epoch_ns(std::filesystem::file_time_type ft) {
    // Convert file_time_type to system_clock nanoseconds
    const auto sys_tp = std::chrono::time_point_cast<std::chrono::nanoseconds>(
        ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    return sys_tp.time_since_epoch().count();
}

}  // namespace

core::Result<std::vector<ScannedFile>> scan_directory(
    const std::filesystem::path& root, const IgnoreRules& ignore) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to canonicalize root: " + ec.message());
    }

    std::vector<ScannedFile> files;
    std::filesystem::recursive_directory_iterator it(
        canon_root,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to scan directory: " + ec.message());
    }

    for (auto end = std::filesystem::recursive_directory_iterator{}; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }

        const auto& entry = *it;
        const std::string rel = normalize_relative_path(canon_root, entry.path());
        if (rel.empty()) {
            continue;
        }

        const bool is_dir = entry.is_directory(ec);
        if (ignore.is_ignored(rel, is_dir)) {
            if (is_dir) {
                it.disable_recursion_pending();
            }
            continue;
        }

        if (is_dir) {
            continue;
        }

        const bool is_symlink = entry.is_symlink(ec);
        if (is_symlink) {
            // Never follow symlinks outside the project root
            const auto target = std::filesystem::weakly_canonical(entry.path(), ec);
            if (ec || normalize_relative_path(canon_root, target).empty()) {
                continue;
            }
        }

        if (!entry.is_regular_file(ec) && !is_symlink) {
            continue;
        }

        ScannedFile sf;
        sf.rel_path = rel;
        sf.is_symlink = is_symlink;
        sf.size = is_symlink ? 0 : entry.file_size(ec);
        const auto mtime = entry.last_write_time(ec);
        sf.mtime_ns = ec ? 0 : to_epoch_ns(mtime);
        const auto perms = entry.status(ec).permissions();
        sf.mode = (perms & std::filesystem::perms::owner_exec) != std::filesystem::perms::none
                      ? 0755u
                      : 0644u;
        files.push_back(std::move(sf));
    }

    return files;
}

struct FileWatcher::Impl final : public efsw::FileWatchListener {
    struct PendingEntry {
        RawEventKind kind{RawEventKind::Modified};
        std::chrono::steady_clock::time_point first_seen;
        std::chrono::steady_clock::time_point last_seen;
    };

    std::filesystem::path root;
    IgnoreRules ignore;
    BatchCallback on_batch;
    std::chrono::milliseconds quiet_period;
    std::chrono::milliseconds max_delay;

    std::unique_ptr<efsw::FileWatcher> watcher;
    efsw::WatchID watch_id{-1};

    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, PendingEntry> pending;
    std::atomic<bool> running{false};
    std::thread worker;

    Impl(std::filesystem::path r,
         IgnoreRules ig,
         BatchCallback cb,
         std::chrono::milliseconds qp,
         std::chrono::milliseconds md)
        : root(std::move(r)),
          ignore(std::move(ig)),
          on_batch(std::move(cb)),
          quiet_period(qp),
          max_delay(md) {}

    void handleFileAction(efsw::WatchID,
                          const std::string& dir,
                          const std::string& filename,
                          efsw::Action action,
                          const std::string& old_filename) override {
        const auto now = std::chrono::steady_clock::now();

        auto record_path = [&](const std::filesystem::path& full_path, RawEventKind kind) {
            const std::string rel = normalize_relative_path(root, full_path);
            if (rel.empty()) return;

            std::error_code ec;
            const bool is_dir = std::filesystem::is_directory(full_path, ec);
            if (ignore.is_ignored(rel, is_dir)) return;
            if (is_dir && kind == RawEventKind::Modified) return;

            std::lock_guard lock(mu);
            auto it = pending.find(rel);
            if (it == pending.end()) {
                pending.emplace(rel, PendingEntry{kind, now, now});
            } else {
                it->second.kind = kind;
                it->second.last_seen = now;
            }
            cv.notify_one();
        };

        const std::filesystem::path dir_path(dir);
        switch (action) {
            case efsw::Actions::Add:
            case efsw::Actions::Modified:
                record_path(dir_path / filename, RawEventKind::Modified);
                break;
            case efsw::Actions::Delete:
                record_path(dir_path / filename, RawEventKind::Deleted);
                break;
            case efsw::Actions::Moved:
                if (!old_filename.empty()) {
                    record_path(dir_path / old_filename, RawEventKind::Deleted);
                }
                record_path(dir_path / filename, RawEventKind::Modified);
                break;
        }
    }

    void run_loop() {
        while (running.load(std::memory_order_acquire)) {
            std::vector<DebouncedEvent> ready;
            {
                std::unique_lock lock(mu);
                if (pending.empty()) {
                    cv.wait(lock, [&] {
                        return !running.load(std::memory_order_acquire) || !pending.empty();
                    });
                }
                if (!running.load(std::memory_order_acquire)) {
                    break;
                }

                const auto now = std::chrono::steady_clock::now();
                auto next_wake = now + quiet_period;

                for (auto it = pending.begin(); it != pending.end();) {
                    const auto since_last = now - it->second.last_seen;
                    const auto since_first = now - it->second.first_seen;
                    if (since_last >= quiet_period || since_first >= max_delay) {
                        ready.push_back(DebouncedEvent{it->first, it->second.kind});
                        it = pending.erase(it);
                    } else {
                        const auto due_quiet = it->second.last_seen + quiet_period;
                        const auto due_max = it->second.first_seen + max_delay;
                        next_wake = std::min(next_wake, std::min(due_quiet, due_max));
                        ++it;
                    }
                }

                if (ready.empty()) {
                    cv.wait_until(lock, next_wake);
                }
            }

            if (!ready.empty() && on_batch) {
                on_batch(std::move(ready));
            }
        }
    }
};

FileWatcher::FileWatcher(std::filesystem::path root,
                         IgnoreRules ignore,
                         BatchCallback on_batch,
                         std::chrono::milliseconds quiet_period,
                         std::chrono::milliseconds max_delay)
    : impl_(std::make_unique<Impl>(
          std::move(root), std::move(ignore), std::move(on_batch), quiet_period, max_delay)) {}

FileWatcher::~FileWatcher() {
    stop();
}

core::Result<void> FileWatcher::start() {
    if (impl_->running.load(std::memory_order_acquire)) {
        return core::ok();
    }

    std::error_code ec;
    impl_->root = std::filesystem::weakly_canonical(impl_->root, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to canonicalize watch root: " + ec.message());
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::thread([this] { impl_->run_loop(); });

    impl_->watcher = std::make_unique<efsw::FileWatcher>();
    impl_->watch_id = impl_->watcher->addWatch(impl_->root.string(), impl_.get(), true);
    if (impl_->watch_id < 0) {
        stop();
        return core::make_error(core::ErrorCode::IoError,
                                "efsw failed to add watch for: " + impl_->root.string());
    }
    impl_->watcher->watch();
    return core::ok();
}

void FileWatcher::stop() noexcept {
    if (!impl_) return;
    if (impl_->watcher && impl_->watch_id >= 0) {
        impl_->watcher->removeWatch(impl_->watch_id);
        impl_->watch_id = -1;
    }
    impl_->watcher.reset();
    impl_->running.store(false, std::memory_order_release);
    impl_->cv.notify_all();
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

}  // namespace zwirl::capture
