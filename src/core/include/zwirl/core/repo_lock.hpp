#pragma once

#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace zwirl::core {

/// Cross-platform advisory file lock for `.zwirl/repo.lock`.
class RepoLock {
public:
    enum class Mode { Shared, Exclusive };

    RepoLock(const std::filesystem::path& lock_path, Mode mode) {
        std::error_code ec;
        std::filesystem::create_directories(lock_path.parent_path(), ec);
#ifdef _WIN32
        handle_ = ::CreateFileW(
            lock_path.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            const DWORD flags = (mode == Mode::Exclusive) ? LOCKFILE_EXCLUSIVE_LOCK : 0;
            if (::LockFileEx(handle_, flags, 0, MAXDWORD, MAXDWORD, &ov)) {
                locked_ = true;
            }
        }
#else
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0666);
        if (fd_ >= 0) {
            const int op = (mode == Mode::Exclusive) ? LOCK_EX : LOCK_SH;
            if (::flock(fd_, op) == 0) {
                locked_ = true;
            }
        }
#endif
    }

    ~RepoLock() { unlock(); }

    RepoLock(const RepoLock&) = delete;
    RepoLock& operator=(const RepoLock&) = delete;

    void unlock() noexcept {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            if (locked_) {
                OVERLAPPED ov{};
                ::UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &ov);
                locked_ = false;
            }
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            if (locked_) {
                ::flock(fd_, LOCK_UN);
                locked_ = false;
            }
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    [[nodiscard]] bool is_locked() const noexcept { return locked_; }

private:
#ifdef _WIN32
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    int fd_{-1};
#endif
    bool locked_{false};
};

}  // namespace zwirl::core
