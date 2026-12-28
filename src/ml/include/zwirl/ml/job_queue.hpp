#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"
#include "zwirl/ml/run_manager.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class JobStatus {
    Queued,
    Blocked,
    Running,
    Succeeded,
    Failed,
    Cancelled,
};

std::string job_status_to_string(JobStatus s);
JobStatus job_status_from_string(const std::string& s);

struct ResourcePool {
    std::vector<int> available_gpus{0};
    std::uint32_t available_cpus{4};
    std::uint64_t available_memory_mb{16384};
};

struct JobSubmitRequest {
    std::string command;
    std::vector<std::string> command_args;
    bool use_shell{false};
    std::string name;
    int priority{0};
    std::uint32_t gpus_required{1};
    std::uint32_t cpus_required{1};
    std::uint64_t memory_mb_required{1024};
    std::string after_job_id;
    std::uint64_t every_sec{0};
    std::uint32_t max_retries{3};
};

struct JobRecord {
    std::string job_id;
    std::string command;
    std::vector<std::string> command_args;
    bool use_shell{false};
    std::string name;
    int priority{0};
    std::uint32_t gpus_required{1};
    std::uint32_t cpus_required{1};
    std::uint64_t memory_mb_required{1024};
    std::string after_job_id;
    std::uint64_t every_sec{0};
    std::uint32_t max_retries{3};
    std::uint32_t retry_count{0};
    JobStatus status{JobStatus::Queued};
    std::string assigned_gpus;
    std::string run_id;
    int exit_code{0};
    std::string last_error;
    std::uint64_t created_at_ms{0};
    std::uint64_t started_at_ms{0};
    std::uint64_t finished_at_ms{0};
    std::uint64_t next_run_at_ms{0};
    std::int64_t worker_pid{0};
    std::int64_t child_pid{0};
    std::uint64_t heartbeat_ms{0};
};

class JobQueue {
public:
    JobQueue() = default;
    ~JobQueue();

    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    core::Result<JobRecord> submit(const JobSubmitRequest& req);
    core::Result<JobRecord> get_job(const std::string& job_id) const;
    core::Result<std::vector<JobRecord>> list_jobs() const;
    core::Result<void> cancel_job(const std::string& job_id);

    /// Picks the next eligible queued job that fits in `pool` and marks it Running.
    core::Result<std::optional<JobRecord>> schedule_next(ResourcePool& pool,
                                                         std::uint64_t now_override_ms = 0);

    /// Completes a running job, handling retries on preemption/OOM and recurring schedules.
    core::Result<JobRecord> complete_job(const std::string& job_id,
                                         int exit_code,
                                         std::uint64_t runtime_ms,
                                         bool preempted = false,
                                         bool oom = false,
                                         const std::string& error_msg = "",
                                         const std::string& run_id = "");

    /// Schedules and executes one queued job synchronously using RunManager.
    core::Result<std::optional<JobRecord>> run_next_blocking(
        agent::WorkspaceAgent& agent,
        RunManager& mgr,
        ResourcePool& pool);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
