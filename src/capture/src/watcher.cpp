#include "zwirl/capture/watcher.hpp"

#include <efsw/efsw.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace zwirl::capture {

core::Result<std::vector<ScannedFile>> scan_directory(
    const std::filesystem::path& root, const IgnoreRules& ignore) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to canonicalize root: " + ec.message());
    }

    std::vector<ScannedFile> files;
    files.reserve(1024);
#ifdef _WIN32
    auto wide_to_utf8 = [](const wchar_t* ws) -> std::string {
        if (!ws || !*ws) return {};
        std::string ascii;
        bool is_ascii = true;
        for (const wchar_t* p = ws; *p != L'\0'; ++p) {
            if (*p >= 0x80) {
                is_ascii = false;
                break;
            }
            ascii.push_back(static_cast<char>(*p));
        }
        if (is_ascii) return ascii;
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) return {};
        std::string out(static_cast<std::size_t>(n - 1), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
        return out;
    };

    struct DirFrame {
        std::wstring abs_dir;
        std::string rel_prefix;
    };
    std::vector<DirFrame> stack;
    stack.push_back({canon_root.wstring(), ""});

    while (!stack.empty()) {
        DirFrame frame = std::move(stack.back());
        stack.pop_back();

        std::wstring pattern = frame.abs_dir;
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');

        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = ::FindFirstFileExW(
            pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            if (ffd.cFileName[0] == L'.' &&
                (ffd.cFileName[1] == L'\0' ||
                 (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
                continue;
            }
            const std::string name_utf8 = wide_to_utf8(ffd.cFileName);
            if (name_utf8.empty()) continue;
            const std::string rel =
                frame.rel_prefix.empty() ? name_utf8 : (frame.rel_prefix + "/" + name_utf8);
            const bool is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (ignore.is_ignored(rel, is_dir)) {
                continue;
            }
            const bool is_reparse = (ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (is_dir) {
                if (!is_reparse) {
                    std::wstring child = frame.abs_dir;
                    if (!child.empty() && child.back() != L'\\' && child.back() != L'/') {
                        child.push_back(L'\\');
                    }
                    child += ffd.cFileName;
                    stack.push_back({std::move(child), rel});
                }
                continue;
            }
            const std::uint64_t fsize =
                (static_cast<std::uint64_t>(ffd.nFileSizeHigh) << 32) |
                static_cast<std::uint64_t>(ffd.nFileSizeLow);
            const std::uint64_t ft_ticks =
                (static_cast<std::uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<std::uint64_t>(ffd.ftLastWriteTime.dwLowDateTime);
            const std::int64_t mtime_ns = static_cast<std::int64_t>(ft_ticks) * 100LL;

            ScannedFile sf;
            sf.rel_path = rel;
            sf.is_symlink = is_reparse;
            sf.size = is_reparse ? 0 : fsize;
            sf.mtime_ns = mtime_ns;
            sf.mode = 0644u;
            files.push_back(std::move(sf));
        } while (::FindNextFileW(hFind, &ffd));
        ::FindClose(hFind);
    }
#else
    struct DirFrame {
        std::string abs_dir;
        std::string rel_prefix;
    };
    std::vector<DirFrame> stack;
    stack.push_back({canon_root.string(), ""});

    while (!stack.empty()) {
        DirFrame frame = std::move(stack.back());
        stack.pop_back();

        DIR* dir = ::opendir(frame.abs_dir.c_str());
        if (!dir) continue;
        struct dirent* ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const char* cname = ent->d_name;
            if (cname[0] == '.' &&
                (cname[1] == '\0' || (cname[1] == '.' && cname[2] == '\0'))) {
                continue;
            }
            const std::string rel =
                frame.rel_prefix.empty() ? std::string(cname) : (frame.rel_prefix + "/" + cname);
            const std::string abs_child = frame.abs_dir + "/" + cname;
            struct stat st{};
            if (::lstat(abs_child.c_str(), &st) != 0) continue;

            const bool is_dir = S_ISDIR(st.st_mode);
            if (ignore.is_ignored(rel, is_dir)) {
                continue;
            }
            if (is_dir) {
                stack.push_back({abs_child, rel});
                continue;
            }
            const bool is_symlink = S_ISLNK(st.st_mode);
            if (!S_ISREG(st.st_mode) && !is_symlink) {
                continue;
            }
            ScannedFile sf;
            sf.rel_path = rel;
            sf.is_symlink = is_symlink;
            sf.size = is_symlink ? 0 : static_cast<std::uint64_t>(st.st_size);
            sf.mtime_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                          static_cast<std::int64_t>(st.st_mtim.tv_nsec);
            sf.mode = (st.st_mode & S_IXUSR) != 0 ? 0755u : 0644u;
            files.push_back(std::move(sf));
        }
        ::closedir(dir);
    }
#endif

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
