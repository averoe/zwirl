#include "zwirl/agent/workspace_agent.hpp"

#include "zwirl/core/repo_lock.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/store/chunker.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace zwirl::agent {

namespace {

constexpr auto kCommitBatchWindow = std::chrono::milliseconds{20};
constexpr auto kIdleCheckpointWindow = std::chrono::seconds{5};
constexpr auto kRenameMatchWindow = std::chrono::seconds{2};

double text_similarity(std::string_view a, std::string_view b) {
    if (a.empty() && b.empty()) return 1.0;
    if (a.empty() || b.empty()) return 0.0;
    if (a == b) return 1.0;

    // 4-gram Jaccard similarity for fast rename matching
    auto extract_grams = [](std::string_view s) {
        std::vector<std::uint32_t> grams;
        if (s.size() < 4) {
            for (char c : s) grams.push_back(static_cast<std::uint8_t>(c));
        } else {
            grams.reserve(s.size() - 3);
            for (std::size_t i = 0; i + 4 <= s.size(); ++i) {
                const std::uint32_t g =
                    (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i])) << 24) |
                    (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 1])) << 16) |
                    (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 2])) << 8) |
                    static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[i + 3]));
                grams.push_back(g);
            }
        }
        std::sort(grams.begin(), grams.end());
        grams.erase(std::unique(grams.begin(), grams.end()), grams.end());
        return grams;
    };

    const auto ga = extract_grams(a);
    const auto gb = extract_grams(b);
    std::size_t intersection = 0;
    std::size_t ia = 0;
    std::size_t ib = 0;
    while (ia < ga.size() && ib < gb.size()) {
        if (ga[ia] == gb[ib]) {
            ++intersection;
            ++ia;
            ++ib;
        } else if (ga[ia] < gb[ib]) {
            ++ia;
        } else {
            ++ib;
        }
    }
    const std::size_t uni = ga.size() + gb.size() - intersection;
    return uni == 0 ? 0.0 : static_cast<double>(intersection) / static_cast<double>(uni);
}

core::Result<void> write_config_toml(const std::filesystem::path& path, const ProjectConfig& cfg) {
    toml::table tbl{
        {"project_id", cfg.project_id.to_string()},
        {"active_workspace_id", cfg.active_workspace_id.to_string()},
        {"device_id", cfg.device_id},
        {"owner", cfg.owner},
        {"remote_url", cfg.remote_url},
        {"remote_branch", cfg.remote_branch},
    };

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to write config.toml: " + path.string());
    }
    out << tbl << "\n";
    out.flush();
    if (!out) {
        return core::make_error(core::ErrorCode::IoError, "Failed to flush config.toml");
    }
    return core::ok();
}

core::Result<ProjectConfig> read_config_toml(const std::filesystem::path& path) {
    try {
        const auto tbl = toml::parse_file(path.string());
        const auto pid_str = tbl["project_id"].value<std::string>();
        const auto wid_str = tbl["active_workspace_id"].value<std::string>();
        const auto dev_str = tbl["device_id"].value<std::string>();
        const auto owner_str = tbl["owner"].value<std::string>();

        if (!pid_str || !wid_str || !dev_str) {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Missing required fields in config.toml");
        }

        auto pid = core::UuidV7::parse(*pid_str);
        if (!pid) return pid.error();
        auto wid = core::UuidV7::parse(*wid_str);
        if (!wid) return wid.error();

        return ProjectConfig{
            pid.value(),
            wid.value(),
            *dev_str,
            owner_str.value_or("local"),
            tbl["remote_url"].value_or(std::string{}),
            tbl["remote_branch"].value_or(std::string{"main"}),
        };
    } catch (const toml::parse_error& err) {
        return core::make_error(core::ErrorCode::InvalidArgument,
                                std::string("Failed to parse config.toml: ") + err.what());
    }
}

}  // namespace

struct WorkspaceAgent::Impl {
    struct RecentDelete {
        core::UuidV7 file_id;
        core::Blake3Hash hash;
        std::string old_path;
        std::chrono::steady_clock::time_point deleted_at;
    };

    std::filesystem::path project_root;
    std::filesystem::path zwirl_dir;
    ProjectConfig config;
    capture::IgnoreRules ignore;
    store::ObjectStore objects;
    store::MetaDb db;

    std::mutex state_mu;
    std::uint64_t next_seq{1};
    std::vector<RecentDelete> recent_deletes;

    // 20 ms commit batching queue
    std::mutex queue_mu;
    std::condition_variable queue_cv;
    std::vector<capture::DebouncedEvent> queued_events;
    std::atomic<bool> batch_running{false};
    std::thread batch_thread;
    SavedCallback on_saved;
    std::unique_ptr<capture::FileWatcher> watcher;

    explicit Impl(std::filesystem::path root)
        : project_root(std::move(root)),
          zwirl_dir(project_root / ".zwirl"),
          objects(zwirl_dir),
          db(zwirl_dir / "meta.db") {}

    void load_ignore_rules() {
        ignore = capture::IgnoreRules{};
        const auto zwirlignore = project_root / ".zwirlignore";
        std::error_code ec;
        if (std::filesystem::exists(zwirlignore, ec)) {
            ignore.add_file(zwirlignore, false);
        }
    }

    core::Result<std::size_t> commit_event_batch(std::vector<capture::DebouncedEvent> events) {
        if (events.empty()) return std::size_t{0};

        std::lock_guard lock(state_mu);
        const auto now = std::chrono::steady_clock::now();

        // Prune expired rename candidates (> 2s)
        std::erase_if(recent_deletes, [&](const RecentDelete& rd) {
            return (now - rd.deleted_at) > kRenameMatchWindow;
        });

        std::vector<store::CaptureCommitItem> items;
        items.reserve(events.size());

        for (const auto& ev : events) {
            const auto full_path = project_root / std::filesystem::path(ev.rel_path);
            auto existing_res = db.get_file(config.active_workspace_id, ev.rel_path);
            if (!existing_res) return existing_res.error();
            const auto& existing = existing_res.value();

            if (ev.kind == capture::RawEventKind::Deleted) {
                if (!existing.has_value()) {
                    continue;  // Never tracked or already deleted
                }

                recent_deletes.push_back(RecentDelete{
                    existing->file_id,
                    existing->hash,
                    existing->path,
                    now,
                });

                core::JournalEvent je;
                je.event_id = core::UuidV7::generate();
                je.project_id = config.project_id;
                je.workspace_id = config.active_workspace_id;
                je.device_id = config.device_id;
                je.actor_ids = {config.owner};
                je.seq = next_seq++;
                je.type = core::EventType::FileDeleted;
                je.payload_json = nlohmann::json{
                    {"file_id", existing->file_id.to_string()},
                    {"path", ev.rel_path},
                }
                                      .dump();

                items.push_back(store::CaptureCommitItem{
                    std::move(je),
                    std::nullopt,
                    ev.rel_path,
                });
                continue;
            }

            // Modified or Created
            std::error_code ec;
            const auto sym_st = std::filesystem::symlink_status(full_path, ec);
            const bool is_symlink = (!ec && sym_st.type() == std::filesystem::file_type::symlink);
            if (!is_symlink && (!std::filesystem::exists(full_path, ec) ||
                                std::filesystem::is_directory(full_path, ec))) {
                continue;
            }

            // Store object durably BEFORE committing journal row
            core::Result<core::Blake3Hash> hash_res =
                core::make_error(core::ErrorCode::IoError, "Unset");
            std::uint64_t fsize = 0;
            std::uint32_t fmode = 0644;
            if (is_symlink) {
                const auto target = std::filesystem::read_symlink(full_path, ec);
                if (ec) {
                    spdlog::warn("Failed to read symlink {}: {}", ev.rel_path, ec.message());
                    continue;
                }
                const std::string target_str = target.generic_string();
                hash_res = objects.put_bytes(
                    std::as_bytes(std::span{target_str.data(), target_str.size()}));
                fsize = target_str.size();
                fmode = 0120777u;
            } else {
                hash_res = objects.put_file(full_path);
                fsize = std::filesystem::file_size(full_path, ec);
#ifndef _WIN32
                struct stat mst{};
                if (::lstat(full_path.c_str(), &mst) == 0 && (mst.st_mode & 0111) != 0) {
                    fmode = 0755;
                }
#endif
            }
            if (!hash_res) {
                spdlog::warn("Failed to store object for {}: {}", ev.rel_path,
                             hash_res.error().message);
                continue;
            }
            const auto new_hash = hash_res.value();

            if (existing.has_value() && existing->hash == new_hash && existing->mode == fmode) {
                continue;  // Unchanged content and mode
            }

            std::int64_t mtime_ns = 0;
#ifdef _WIN32
            {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (::GetFileAttributesExW(full_path.c_str(), GetFileExInfoStandard, &fad)) {
                    const std::uint64_t ft_ticks =
                        (static_cast<std::uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                        static_cast<std::uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
                    mtime_ns = static_cast<std::int64_t>(ft_ticks) * 100LL;
                }
            }
#else
            {
                struct stat st{};
                if (::lstat(full_path.c_str(), &st) == 0) {
                    mtime_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                               static_cast<std::int64_t>(st.st_mtim.tv_nsec);
                }
            }
#endif

            core::UuidV7 file_id;
            core::EventType event_type = core::EventType::FileModified;
            if (existing.has_value()) {
                file_id = existing->file_id;
                event_type = core::EventType::FileModified;
            } else {
                // Check if this matches a recent delete by hash, then similarity, within 2s
                auto rd_it = std::find_if(recent_deletes.begin(), recent_deletes.end(),
                                          [&](const RecentDelete& rd) {
                                              return rd.hash == new_hash;
                                          });
                if (rd_it == recent_deletes.end() && !recent_deletes.empty()) {
                    auto new_bytes = objects.get_bytes(new_hash);
                    if (new_bytes) {
                        const std::string_view new_sv(
                            reinterpret_cast<const char*>(new_bytes.value().data()),
                            new_bytes.value().size());
                        double best_sim = 0.6;
                        for (auto it = recent_deletes.begin(); it != recent_deletes.end(); ++it) {
                            auto old_bytes = objects.get_bytes(it->hash);
                            if (!old_bytes) continue;
                            const std::string_view old_sv(
                                reinterpret_cast<const char*>(old_bytes.value().data()),
                                old_bytes.value().size());
                            const double sim = text_similarity(old_sv, new_sv);
                            if (sim >= best_sim) {
                                best_sim = sim;
                                rd_it = it;
                            }
                        }
                    }
                }
                if (rd_it != recent_deletes.end()) {
                    file_id = rd_it->file_id;
                    recent_deletes.erase(rd_it);
                    event_type = core::EventType::FileRenamed;
                } else {
                    file_id = core::UuidV7::generate();
                    event_type = core::EventType::FileCreated;
                }
            }

            core::FileEntry entry;
            entry.file_id = file_id;
            entry.workspace_id = config.active_workspace_id;
            entry.path = ev.rel_path;
            entry.hash = new_hash;
            entry.size = fsize;
            entry.mtime_ns = mtime_ns;
            entry.mode = fmode;

            core::JournalEvent je;
            je.event_id = core::UuidV7::generate();
            je.project_id = config.project_id;
            je.workspace_id = config.active_workspace_id;
            je.device_id = config.device_id;
            je.actor_ids = {config.owner};
            je.seq = next_seq++;
            je.type = event_type;
            je.objects = {new_hash};
            je.payload_json = nlohmann::json{
                {"file_id", file_id.to_string()},
                {"path", ev.rel_path},
            }
                                  .dump();

            items.push_back(store::CaptureCommitItem{
                std::move(je),
                std::move(entry),
                std::nullopt,
            });
        }

        if (items.empty()) {
            return std::size_t{0};
        }

        auto commit_res = db.commit_captures(items);
        if (!commit_res) {
            return commit_res.error();
        }
        return items.size();
    }

    void batch_loop(WorkspaceAgent* owner_agent) {
        bool dirty_since_checkpoint = false;
        auto last_commit_time = std::chrono::steady_clock::now();

        while (batch_running.load(std::memory_order_acquire)) {
            std::vector<capture::DebouncedEvent> batch;
            bool run_idle_checkpoint = false;
            {
                std::unique_lock lock(queue_mu);
                if (dirty_since_checkpoint) {
                    const auto due = last_commit_time + kIdleCheckpointWindow;
                    queue_cv.wait_until(lock, due, [&] {
                        return !batch_running.load(std::memory_order_acquire) ||
                               !queued_events.empty();
                    });
                    if (queued_events.empty() &&
                        std::chrono::steady_clock::now() >= due &&
                        batch_running.load(std::memory_order_acquire)) {
                        run_idle_checkpoint = true;
                        dirty_since_checkpoint = false;
                    }
                } else {
                    queue_cv.wait(lock, [&] {
                        return !batch_running.load(std::memory_order_acquire) ||
                               !queued_events.empty();
                    });
                }

                if (!batch_running.load(std::memory_order_acquire) && queued_events.empty()) {
                    break;
                }

                if (!queued_events.empty()) {
                    // Group commits every 20 ms
                    lock.unlock();
                    std::this_thread::sleep_for(kCommitBatchWindow);
                    lock.lock();
                    batch.swap(queued_events);
                }
            }

            if (!batch.empty()) {
                auto res = commit_event_batch(std::move(batch));
                if (res && res.value() > 0) {
                    dirty_since_checkpoint = true;
                    last_commit_time = std::chrono::steady_clock::now();
                    if (on_saved) {
                        on_saved(res.value());
                    }
                } else if (!res) {
                    spdlog::error("Capture commit failed: {}", res.error().message);
                }
            } else if (run_idle_checkpoint && owner_agent != nullptr) {
                auto cp = owner_agent->create_checkpoint();
                if (!cp) {
                    spdlog::warn("Idle checkpoint failed: {}", cp.error().message);
                }
            }
        }
    }
};

WorkspaceAgent::WorkspaceAgent(std::filesystem::path project_root)
    : impl_(std::make_unique<Impl>(std::move(project_root))) {}

WorkspaceAgent::~WorkspaceAgent() {
    stop_watching();
}

core::Result<ProjectConfig> WorkspaceAgent::init(std::string owner) {
    std::error_code ec;
    std::filesystem::create_directories(impl_->zwirl_dir, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create .zwirl dir: " + ec.message());
    }

    auto obj_res = impl_->objects.init();
    if (!obj_res) return obj_res.error();

    auto db_res = impl_->db.open();
    if (!db_res) return db_res.error();

    ProjectConfig cfg;
    cfg.project_id = core::UuidV7::generate();
    cfg.active_workspace_id = core::UuidV7::generate();
    cfg.device_id = core::UuidV7::generate().to_string();
    cfg.owner = std::move(owner);

    auto cfg_res = write_config_toml(impl_->zwirl_dir / "config.toml", cfg);
    if (!cfg_res) return cfg_res.error();

    core::WorkspaceRecord ws;
    ws.id = cfg.active_workspace_id;
    ws.name = "main";
    ws.owner = cfg.owner;
    ws.state = "active";
    auto ws_res = impl_->db.upsert_workspace(ws);
    if (!ws_res) return ws_res.error();

    core::ChangeRecord ch;
    ch.id = core::UuidV7::generate();
    ch.workspace_id = cfg.active_workspace_id;
    ch.state = core::ChangeState::Open;
    auto ch_res = impl_->db.upsert_change(ch);
    if (!ch_res) return ch_res.error();

    impl_->config = cfg;
    impl_->next_seq = 1;
    impl_->load_ignore_rules();
    return cfg;
}

core::Result<void> WorkspaceAgent::open() {
    const auto cfg_path = impl_->zwirl_dir / "config.toml";
    auto cfg_res = read_config_toml(cfg_path);
    if (!cfg_res) return cfg_res.error();
    impl_->config = cfg_res.value();

    auto obj_res = impl_->objects.init();
    if (!obj_res) return obj_res;

    auto db_res = impl_->db.open();
    if (!db_res) return db_res;

    auto seq_res = impl_->db.next_device_seq(impl_->config.device_id);
    if (!seq_res) return seq_res.error();
    impl_->next_seq = seq_res.value();

    impl_->load_ignore_rules();
    return core::ok();
}

core::Result<std::size_t> WorkspaceAgent::scan_and_commit() {
    core::RepoLock shared_lock(impl_->zwirl_dir / "repo.lock", core::RepoLock::Mode::Shared);
    impl_->load_ignore_rules();
    auto scan_res = capture::scan_directory(impl_->project_root, impl_->ignore);
    if (!scan_res) return scan_res.error();

    auto db_stats_res = impl_->db.list_file_stats(impl_->config.active_workspace_id);
    if (!db_stats_res) return db_stats_res.error();

    auto& db_map = db_stats_res.value();

    std::vector<capture::DebouncedEvent> events;
    for (const auto& sf : scan_res.value()) {
        auto it = db_map.find(sf.rel_path);
        if (it == db_map.end()) {
            events.push_back(capture::DebouncedEvent{sf.rel_path, capture::RawEventKind::Modified});
        } else {
            // Startup scan by size and modified time, then hash in commit_event_batch if changed
            if (it->second.first != sf.size || it->second.second != sf.mtime_ns) {
                events.push_back(
                    capture::DebouncedEvent{sf.rel_path, capture::RawEventKind::Modified});
            }
            db_map.erase(it);
        }
    }

    // Remaining entries in db_map were deleted while agent was stopped
    for (const auto& [path, _] : db_map) {
        events.push_back(capture::DebouncedEvent{path, capture::RawEventKind::Deleted});
    }

    if (events.empty()) {
        return std::size_t{0};
    }

    return impl_->commit_event_batch(std::move(events));
}

core::Result<void> WorkspaceAgent::start_watching(SavedCallback on_saved) {
    if (impl_->watcher) {
        return core::ok();
    }

    impl_->on_saved = std::move(on_saved);
    impl_->batch_running.store(true, std::memory_order_release);
    impl_->batch_thread = std::thread([this] { impl_->batch_loop(this); });

    impl_->watcher = std::make_unique<capture::FileWatcher>(
        impl_->project_root,
        impl_->ignore,
        [this](std::vector<capture::DebouncedEvent> batch) {
            std::lock_guard lock(impl_->queue_mu);
            impl_->queued_events.insert(impl_->queued_events.end(),
                                        std::make_move_iterator(batch.begin()),
                                        std::make_move_iterator(batch.end()));
            impl_->queue_cv.notify_one();
        });

    auto res = impl_->watcher->start();
    if (!res) {
        stop_watching();
        return res;
    }
    return core::ok();
}

void WorkspaceAgent::stop_watching() noexcept {
    if (!impl_) return;
    if (impl_->watcher) {
        impl_->watcher->stop();
        impl_->watcher.reset();
    }
    impl_->batch_running.store(false, std::memory_order_release);
    impl_->queue_cv.notify_all();
    if (impl_->batch_thread.joinable()) {
        impl_->batch_thread.join();
    }
}

core::Result<std::size_t> WorkspaceAgent::process_events(
    std::vector<capture::DebouncedEvent> events) {
    return impl_->commit_event_batch(std::move(events));
}

namespace {

core::Result<void> write_tree_to_disk(const std::filesystem::path& project_root,
                                      const store::ObjectStore& objects,
                                      const std::vector<core::TreeEntry>& target_entries,
                                      const std::vector<core::FileEntry>& current_files) {
    std::unordered_map<std::string, core::TreeEntry> target_map;
    for (const auto& te : target_entries) {
        target_map.emplace(te.path, te);
    }

    std::unordered_map<std::string, core::Blake3Hash> current_map;
    for (const auto& cf : current_files) {
        current_map.emplace(cf.path, cf.hash);
    }

    // E1: Pre-flight type-conflict check and object pre-load before modifying any working file.
    std::error_code ec;
    for (const auto& te : target_entries) {
        const auto full = project_root / std::filesystem::path(te.path);
        if (std::filesystem::is_directory(full, ec)) {
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Cannot restore file over existing directory: " + te.path);
        }
        // Check that no parent component of te.path is currently a regular file.
        std::filesystem::path parent = std::filesystem::path(te.path).parent_path();
        while (!parent.empty()) {
            const auto pfull = project_root / parent;
            if (std::filesystem::is_regular_file(pfull, ec)) {
                return core::make_error(core::ErrorCode::InvalidArgument,
                                        "Cannot restore under existing file: " + parent.string());
            }
            parent = parent.parent_path();
        }
    }

    // E14: Write restore journal and pre-fetch all required blobs into memory/staging first.
    const auto zwirl_dir = project_root / ".zwirl";
    const auto journal_path = zwirl_dir / "restore_journal.json";
    {
        std::ofstream jout(journal_path, std::ios::trunc);
        if (jout.is_open()) {
            jout << "{\"in_progress\":true,\"target_files\":" << target_entries.size() << "}\n";
            jout.flush();
        }
    }

    struct PendingWrite {
        std::filesystem::path full;
        core::Blake3Hash hash;
        bool executable{false};
        bool is_symlink{false};
    };
    std::vector<PendingWrite> pending_writes;
    for (const auto& te : target_entries) {
        const auto full = project_root / std::filesystem::path(te.path);
        auto it = current_map.find(te.path);
        if (it != current_map.end() && it->second == te.hash &&
            (std::filesystem::exists(full, ec) || std::filesystem::is_symlink(full, ec))) {
            continue;
        }
        if (!objects.exists(te.hash)) {
            return core::make_error(core::ErrorCode::NotFound,
                                    "Missing object for " + te.path + ": " + te.hash.prefixed());
        }
        PendingWrite pw;
        pw.full = full;
        pw.hash = te.hash;
        pw.is_symlink = (te.mode & 0170000u) == 0120000u;
        pw.executable = !pw.is_symlink && ((te.mode & 0111u) != 0);
        pending_writes.push_back(std::move(pw));
    }

    // 1. Delete files that are in current workspace but not in target (leaving ignored dirs intact)
    for (const auto& cf : current_files) {
        if (target_map.find(cf.path) == target_map.end()) {
            const auto full = project_root / std::filesystem::path(cf.path);
            std::filesystem::remove(full, ec);
        }
    }

    // 2. Write only differing or missing files (streaming chunked manifests) and restore mode/symlink (R1, R2)
    for (const auto& pw : pending_writes) {
        if (pw.is_symlink) {
            auto target_res = objects.get_bytes(pw.hash);
            if (!target_res) return target_res.error();
            const std::string target_str(
                reinterpret_cast<const char*>(target_res.value().data()),
                target_res.value().size());
            std::filesystem::create_directories(pw.full.parent_path(), ec);
            std::filesystem::remove(pw.full, ec);
            const std::filesystem::path target_p(target_str);
            std::filesystem::create_symlink(target_p, pw.full, ec);
            if (ec) {
                std::filesystem::create_directory_symlink(target_p, pw.full, ec);
            }
            if (ec) {
                return core::make_error(core::ErrorCode::IoError,
                                        "Failed to restore symlink " + pw.full.string() + ": " +
                                            ec.message());
            }
            continue;
        }
        auto ex_res = store::FastCdcChunker::extract_to_file(objects, pw.hash, pw.full);
        if (!ex_res) return ex_res.error();
        if (pw.executable) {
            std::filesystem::permissions(
                pw.full,
                std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                    std::filesystem::perms::others_exec,
                std::filesystem::perm_options::add, ec);
        }
    }
    std::filesystem::remove(journal_path, ec);
    return core::ok();
}

}  // namespace

core::Result<core::SnapshotRecord> WorkspaceAgent::create_checkpoint() {
    core::RepoLock shared_lock(impl_->zwirl_dir / "repo.lock", core::RepoLock::Mode::Shared);
    auto scan_res = scan_and_commit();
    if (!scan_res) return scan_res.error();

    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }
    auto ws = *ws_res.value();

    // Fast path: if zero files changed during scan and local_head exists, reuse it immediately.
    if (scan_res.value() == 0 && ws.local_head.has_value()) {
        auto head_snap = impl_->db.get_snapshot(*ws.local_head);
        if (head_snap && head_snap.value().has_value()) {
            return *head_snap.value();
        }
    }

    auto files_res = impl_->db.list_files(ws.id);
    if (!files_res) return files_res.error();

    core::TreeObject tree;
    tree.entries.reserve(files_res.value().size());
    for (const auto& f : files_res.value()) {
        tree.entries.push_back(core::TreeEntry{f.file_id, f.path, f.hash, f.size, f.mode});
    }

    const std::string tree_json = tree.serialize();
    auto tree_hash_res = impl_->objects.put_bytes(
        std::as_bytes(std::span{tree_json.data(), tree_json.size()}));
    if (!tree_hash_res) return tree_hash_res.error();
    const auto tree_hash = tree_hash_res.value();

    // If local_head already points to the exact same tree, reuse it
    if (ws.local_head.has_value()) {
        auto head_snap = impl_->db.get_snapshot(*ws.local_head);
        if (head_snap && head_snap.value().has_value() && head_snap.value()->tree == tree_hash) {
            return *head_snap.value();
        }
    }

    auto open_ch_res = impl_->db.get_open_change(ws.id);
    if (!open_ch_res) return open_ch_res.error();
    core::UuidV7 change_id;
    if (open_ch_res.value().has_value()) {
        change_id = open_ch_res.value()->id;
    } else {
        change_id = core::UuidV7::generate();
        core::ChangeRecord ch{change_id, ws.id, std::nullopt, core::ChangeState::Open, ""};
        auto ch_res = impl_->db.upsert_change(ch);
        if (!ch_res) return ch_res.error();
    }

    std::vector<core::Blake3Hash> parents;
    if (ws.local_head.has_value()) {
        parents.push_back(*ws.local_head);
    }
    std::vector<std::string> authors{impl_->config.owner};

    const std::string snap_body = core::serialize_snapshot_body(
        tree_hash, parents, change_id, authors, core::SnapshotKind::Checkpoint);
    auto snap_id_res = impl_->objects.put_bytes(
        std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
    if (!snap_id_res) return snap_id_res.error();

    core::SnapshotRecord snap{
        snap_id_res.value(),
        tree_hash,
        std::move(parents),
        change_id,
        std::move(authors),
        core::SnapshotKind::Checkpoint,
        std::nullopt,
    };

    auto ins_res = impl_->db.insert_snapshot(snap);
    if (!ins_res) return ins_res.error();

    ws.local_head = snap.id;
    auto ws_up = impl_->db.upsert_workspace(ws);
    if (!ws_up) return ws_up.error();

    return snap;
}

core::Result<core::SnapshotRecord> WorkspaceAgent::save(
    std::string message, std::optional<core::ExecutionState> execution) {
    auto scan_res = scan_and_commit();
    if (!scan_res) return scan_res.error();

    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }
    auto ws = *ws_res.value();

    // Fast path: if zero files changed during scan and local_head exists, reuse it immediately.
    if (scan_res.value() == 0 && ws.local_head.has_value()) {
        auto head_snap = impl_->db.get_snapshot(*ws.local_head);
        if (head_snap && head_snap.value().has_value()) {
            return *head_snap.value();
        }
    }

    auto files_res = impl_->db.list_files(ws.id);
    if (!files_res) return files_res.error();

    core::TreeObject tree;
    tree.entries.reserve(files_res.value().size());
    for (const auto& f : files_res.value()) {
        tree.entries.push_back(core::TreeEntry{f.file_id, f.path, f.hash, f.size, f.mode});
    }

    const std::string tree_json = tree.serialize();
    auto tree_hash_res = impl_->objects.put_bytes(
        std::as_bytes(std::span{tree_json.data(), tree_json.size()}));
    if (!tree_hash_res) return tree_hash_res.error();

    auto open_ch_res = impl_->db.get_open_change(ws.id);
    if (!open_ch_res) return open_ch_res.error();
    core::ChangeRecord saved_change;
    if (open_ch_res.value().has_value()) {
        saved_change = *open_ch_res.value();
    } else {
        saved_change.id = core::UuidV7::generate();
        saved_change.workspace_id = ws.id;
    }
    saved_change.state = core::ChangeState::Saved;
    saved_change.message = std::move(message);
    auto up_ch = impl_->db.upsert_change(saved_change);
    if (!up_ch) return up_ch.error();

    // Open next change for subsequent edits
    core::ChangeRecord next_change;
    next_change.id = core::UuidV7::generate();
    next_change.workspace_id = ws.id;
    next_change.parent_change = saved_change.id;
    next_change.state = core::ChangeState::Open;
    auto up_next = impl_->db.upsert_change(next_change);
    if (!up_next) return up_next.error();

    std::vector<core::Blake3Hash> parents;
    if (ws.local_head.has_value()) {
        parents.push_back(*ws.local_head);
    }
    std::vector<std::string> authors{impl_->config.owner};

    // Capture dependency manifests + optional execution state into StateMetadata
    std::optional<core::Blake3Hash> state_meta_hash;
    const auto envs = detect_environments();
    if (execution.has_value() || !envs.empty()) {
        core::StateMetadata meta;
        meta.execution = std::move(execution);
        for (const auto& env : envs) {
            core::DependencySpec ds;
            ds.ecosystem = env.ecosystem;
            ds.manifest_path = env.manifest_file;
            ds.install_command = env.install_command;
            auto mh = core::Blake3Hash::from_file(impl_->project_root / env.manifest_file);
            if (mh) ds.manifest_hash = mh.value();
            meta.dependencies.push_back(std::move(ds));
        }
        const std::string meta_json = core::serialize_state_metadata(meta);
        auto mh_res = impl_->objects.put_bytes(
            std::as_bytes(std::span{meta_json.data(), meta_json.size()}));
        if (mh_res) state_meta_hash = mh_res.value();
    }

    const std::string snap_body = core::serialize_snapshot_body(
        tree_hash_res.value(), parents, saved_change.id, authors, core::SnapshotKind::Saved,
        state_meta_hash);
    auto snap_id_res = impl_->objects.put_bytes(
        std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
    if (!snap_id_res) return snap_id_res.error();

    core::SnapshotRecord snap{
        snap_id_res.value(),
        tree_hash_res.value(),
        std::move(parents),
        saved_change.id,
        std::move(authors),
        core::SnapshotKind::Saved,
        state_meta_hash,
    };

    auto ins_res = impl_->db.insert_snapshot(snap);
    if (!ins_res) return ins_res.error();

    ws.local_head = snap.id;
    auto ws_up = impl_->db.upsert_workspace(ws);
    if (!ws_up) return ws_up.error();

    return snap;
}

core::Result<LoadedState> WorkspaceAgent::load_state(
    const core::Blake3Hash& snapshot_id, bool recreate_env) {
    auto rest_res = restore(snapshot_id, std::nullopt);
    if (!rest_res) return rest_res.error();

    auto target_snap_res = impl_->db.get_snapshot(snapshot_id);
    if (!target_snap_res || !target_snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Snapshot not found");
    }
    const auto& snap = *target_snap_res.value();

    LoadedState loaded;
    loaded.snapshot = rest_res.value();

    if (snap.state_meta.has_value()) {
        auto mb = impl_->objects.get_bytes(*snap.state_meta);
        if (mb) {
            auto meta_res = core::deserialize_state_metadata(mb.value());
            if (meta_res) {
                loaded.state_metadata = std::move(meta_res.value());
                if (recreate_env) {
                    bool all_ok = true;
                    for (const auto& dep : loaded.state_metadata->dependencies) {
                        if (dep.install_command.empty()) continue;
                        const std::string cmd =
                            "cd \"" + impl_->project_root.string() + "\" && " + dep.install_command;
                        if (std::system(cmd.c_str()) != 0) {
                            all_ok = false;
                        }
                    }
                    loaded.env_recreated = all_ok && !loaded.state_metadata->dependencies.empty();
                }
            }
        }
    }

    return loaded;
}

core::Result<core::WorkspaceRecord> WorkspaceAgent::fork_workspace_from_snapshot(
    const core::Blake3Hash& snapshot_id, std::string name, std::string owner) {
    auto existing = impl_->db.get_workspace_by_name(name);
    if (!existing) return existing.error();
    if (existing.value().has_value()) {
        return core::make_error(core::ErrorCode::AlreadyExists,
                                "Workspace already exists: " + name);
    }

    auto snap_res = impl_->db.get_snapshot(snapshot_id);
    if (!snap_res || !snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Snapshot not found for fork");
    }

    auto cp_res = create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto cur_files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!cur_files_res) return cur_files_res.error();

    auto tb = impl_->objects.get_bytes(snap_res.value()->tree);
    if (!tb) return tb.error();
    auto target_tree = core::TreeObject::deserialize(tb.value());
    if (!target_tree) return target_tree.error();

    auto write_res = write_tree_to_disk(
        impl_->project_root, impl_->objects, target_tree.value().entries, cur_files_res.value());
    if (!write_res) return write_res.error();

    core::WorkspaceRecord ws;
    ws.id = core::UuidV7::generate();
    ws.name = std::move(name);
    ws.owner = std::move(owner);
    ws.base = snapshot_id;
    ws.local_head = snapshot_id;
    ws.state = "active";

    auto up_ws = impl_->db.upsert_workspace(ws);
    if (!up_ws) return up_ws.error();

    std::vector<core::FileEntry> new_files;
    new_files.reserve(target_tree.value().entries.size());
    for (const auto& te : target_tree.value().entries) {
        new_files.push_back(core::FileEntry{
            te.file_id, ws.id, te.path, te.hash, te.size, 0, te.mode});
    }
    auto rep_res = impl_->db.replace_workspace_files(ws.id, new_files);
    if (!rep_res) return rep_res.error();

    core::ChangeRecord ch;
    ch.id = core::UuidV7::generate();
    ch.workspace_id = ws.id;
    ch.state = core::ChangeState::Open;
    auto up_ch = impl_->db.upsert_change(ch);
    if (!up_ch) return up_ch.error();

    impl_->config.active_workspace_id = ws.id;
    auto cfg_res = write_config_toml(impl_->zwirl_dir / "config.toml", impl_->config);
    if (!cfg_res) return cfg_res.error();

    return ws;
}

core::Result<std::vector<GraphNode>> WorkspaceAgent::snapshot_graph() {
    auto snaps_res = impl_->db.list_all_snapshots();
    if (!snaps_res) return snaps_res.error();

    auto ws_res = impl_->db.list_workspaces();
    if (!ws_res) return ws_res.error();

    std::unordered_map<std::string, std::vector<std::string>> head_map;
    for (const auto& ws : ws_res.value()) {
        if (ws.local_head.has_value()) {
            head_map[ws.local_head->prefixed()].push_back(ws.name);
        }
    }

    std::vector<GraphNode> out;
    out.reserve(snaps_res.value().size());
    for (const auto& s : snaps_res.value()) {
        GraphNode node;
        node.snapshot_id = s.id;
        node.parents = s.parents;
        node.change_id = s.change_id;
        node.kind = s.kind;
        node.authors = s.authors;
        node.has_state_meta = s.state_meta.has_value();
        if (auto it = head_map.find(s.id.prefixed()); it != head_map.end()) {
            node.workspace_heads = it->second;
        }
        out.push_back(std::move(node));
    }
    return out;
}

core::Result<core::WorkspaceRecord> WorkspaceAgent::start_workspace(
    std::string name, std::string owner) {
    auto existing = impl_->db.get_workspace_by_name(name);
    if (!existing) return existing.error();
    if (existing.value().has_value()) {
        return core::make_error(core::ErrorCode::AlreadyExists,
                                "Workspace already exists: " + name);
    }

    auto cp_res = create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto cur_files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!cur_files_res) return cur_files_res.error();

    core::WorkspaceRecord ws;
    ws.id = core::UuidV7::generate();
    ws.name = std::move(name);
    ws.owner = std::move(owner);
    ws.base = cp_res.value().id;
    ws.local_head = cp_res.value().id;
    ws.state = "active";

    auto up_ws = impl_->db.upsert_workspace(ws);
    if (!up_ws) return up_ws.error();

    // Copy file view for the new workspace without copying objects
    std::vector<core::FileEntry> new_files = cur_files_res.value();
    for (auto& f : new_files) {
        f.workspace_id = ws.id;
    }
    auto rep_res = impl_->db.replace_workspace_files(ws.id, new_files);
    if (!rep_res) return rep_res.error();

    core::ChangeRecord ch;
    ch.id = core::UuidV7::generate();
    ch.workspace_id = ws.id;
    ch.state = core::ChangeState::Open;
    auto up_ch = impl_->db.upsert_change(ch);
    if (!up_ch) return up_ch.error();

    impl_->config.active_workspace_id = ws.id;
    auto cfg_res = write_config_toml(impl_->zwirl_dir / "config.toml", impl_->config);
    if (!cfg_res) return cfg_res.error();

    return ws;
}

core::Result<core::WorkspaceRecord> WorkspaceAgent::switch_workspace(std::string_view name) {
    auto target_res = impl_->db.get_workspace_by_name(name);
    if (!target_res) return target_res.error();
    if (!target_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Workspace not found: " + std::string(name));
    }
    const auto target_ws = *target_res.value();

    if (target_ws.id == impl_->config.active_workspace_id) {
        return target_ws;
    }

    // 1. Checkpoint current workspace before switching
    auto cp_res = create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto cur_files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!cur_files_res) return cur_files_res.error();

    // 2. Load target workspace's tree from local_head (or its files view)
    std::vector<core::TreeEntry> target_entries;
    if (target_ws.local_head.has_value()) {
        auto snap_res = impl_->db.get_snapshot(*target_ws.local_head);
        if (!snap_res || !snap_res.value().has_value()) {
            return core::make_error(core::ErrorCode::NotFound, "Target workspace head missing");
        }
        auto tree_bytes = impl_->objects.get_bytes(snap_res.value()->tree);
        if (!tree_bytes) return tree_bytes.error();
        auto tree_res = core::TreeObject::deserialize(tree_bytes.value());
        if (!tree_res) return tree_res.error();
        target_entries = std::move(tree_res.value().entries);
    } else {
        auto tf_res = impl_->db.list_files(target_ws.id);
        if (!tf_res) return tf_res.error();
        for (const auto& f : tf_res.value()) {
            target_entries.push_back(core::TreeEntry{f.file_id, f.path, f.hash, f.size, f.mode});
        }
    }

    // 3. Write only differing files and leave ignored folders in place
    auto write_res = write_tree_to_disk(
        impl_->project_root, impl_->objects, target_entries, cur_files_res.value());
    if (!write_res) return write_res.error();

    // 4. Update active workspace in config.toml
    impl_->config.active_workspace_id = target_ws.id;
    auto cfg_res = write_config_toml(impl_->zwirl_dir / "config.toml", impl_->config);
    if (!cfg_res) return cfg_res.error();

    return target_ws;
}

core::Result<std::vector<core::WorkspaceRecord>> WorkspaceAgent::list_workspaces() {
    return impl_->db.list_workspaces();
}

core::Result<std::vector<LogEntry>> WorkspaceAgent::log(std::size_t limit) {
    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }

    std::vector<LogEntry> entries;
    std::optional<core::Blake3Hash> cur = ws_res.value()->local_head;
    while (cur.has_value() && entries.size() < limit) {
        auto snap_res = impl_->db.get_snapshot(*cur);
        if (!snap_res) return snap_res.error();
        if (!snap_res.value().has_value()) break;

        const auto& snap = *snap_res.value();
        auto ch_res = impl_->db.get_change(snap.change_id);
        std::optional<core::ChangeRecord> ch =
            (ch_res && ch_res.value().has_value()) ? ch_res.value() : std::nullopt;

        entries.push_back(LogEntry{snap, std::move(ch)});
        cur = snap.parents.empty() ? std::nullopt : std::optional<core::Blake3Hash>{snap.parents[0]};
    }
    return entries;
}

core::Result<core::SnapshotRecord> WorkspaceAgent::restore(
    const core::Blake3Hash& snapshot_id, std::optional<std::string_view> only_path) {
    auto cp_res = create_checkpoint();
    if (!cp_res) return cp_res.error();

    auto target_snap_res = impl_->db.get_snapshot(snapshot_id);
    if (!target_snap_res) return target_snap_res.error();
    if (!target_snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Snapshot not found");
    }

    auto tree_bytes = impl_->objects.get_bytes(target_snap_res.value()->tree);
    if (!tree_bytes) return tree_bytes.error();
    auto target_tree_res = core::TreeObject::deserialize(tree_bytes.value());
    if (!target_tree_res) return target_tree_res.error();

    auto cur_files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!cur_files_res) return cur_files_res.error();

    std::vector<core::TreeEntry> desired_entries;
    if (only_path.has_value()) {
        // Keep all current files, replacing/restoring only `only_path`
        bool found_in_target = false;
        std::optional<core::TreeEntry> target_entry;
        for (const auto& te : target_tree_res.value().entries) {
            if (te.path == *only_path) {
                found_in_target = true;
                target_entry = te;
                break;
            }
        }
        for (const auto& cf : cur_files_res.value()) {
            if (cf.path == *only_path) {
                continue;
            }
            desired_entries.push_back(core::TreeEntry{cf.file_id, cf.path, cf.hash, cf.size, cf.mode});
        }
        if (found_in_target) {
            desired_entries.push_back(*target_entry);
        }
    } else {
        desired_entries = std::move(target_tree_res.value().entries);
    }

    auto write_res = write_tree_to_disk(
        impl_->project_root, impl_->objects, desired_entries, cur_files_res.value());
    if (!write_res) return write_res.error();

    std::vector<core::FileEntry> new_files;
    new_files.reserve(desired_entries.size());
    for (const auto& te : desired_entries) {
        new_files.push_back(core::FileEntry{
            te.file_id, impl_->config.active_workspace_id, te.path, te.hash, te.size, 0, te.mode});
    }
    auto rep_res = impl_->db.replace_workspace_files(impl_->config.active_workspace_id, new_files);
    if (!rep_res) return rep_res.error();

    // Record restore as a new change and snapshot (never erases history)
    core::TreeObject new_tree{std::move(desired_entries)};
    const std::string new_tree_json = new_tree.serialize();
    auto new_tree_hash = impl_->objects.put_bytes(
        std::as_bytes(std::span{new_tree_json.data(), new_tree_json.size()}));
    if (!new_tree_hash) return new_tree_hash.error();

    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }
    auto ws = *ws_res.value();

    core::ChangeRecord ch;
    ch.id = core::UuidV7::generate();
    ch.workspace_id = ws.id;
    ch.state = core::ChangeState::Saved;
    ch.message = "Restore " + snapshot_id.prefixed();
    auto up_ch = impl_->db.upsert_change(ch);
    if (!up_ch) return up_ch.error();

    std::vector<core::Blake3Hash> parents;
    if (ws.local_head.has_value()) parents.push_back(*ws.local_head);
    std::vector<std::string> authors{impl_->config.owner};

    const std::string snap_body = core::serialize_snapshot_body(
        new_tree_hash.value(), parents, ch.id, authors, core::SnapshotKind::Restore);
    auto snap_id_res = impl_->objects.put_bytes(
        std::as_bytes(std::span{snap_body.data(), snap_body.size()}));
    if (!snap_id_res) return snap_id_res.error();

    core::SnapshotRecord snap{
        snap_id_res.value(),
        new_tree_hash.value(),
        std::move(parents),
        ch.id,
        std::move(authors),
        core::SnapshotKind::Restore,
        std::nullopt,
    };
    auto ins_res = impl_->db.insert_snapshot(snap);
    if (!ins_res) return ins_res.error();

    ws.local_head = snap.id;
    auto ws_up = impl_->db.upsert_workspace(ws);
    if (!ws_up) return ws_up.error();

    return snap;
}

core::Result<core::SnapshotRecord> WorkspaceAgent::undo() {
    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    if (!ws_res || !ws_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Active workspace not found");
    }
    if (!ws_res.value()->local_head.has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Nothing to undo");
    }

    auto head_res = impl_->db.get_snapshot(*ws_res.value()->local_head);
    if (!head_res || !head_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Head snapshot not found");
    }
    if (head_res.value()->parents.empty()) {
        return core::make_error(core::ErrorCode::NotFound, "No parent snapshot to undo to");
    }

    return restore(head_res.value()->parents[0], std::nullopt);
}

core::Result<std::vector<DiffEntry>> WorkspaceAgent::diff(
    std::optional<core::Blake3Hash> from_snap, std::optional<core::Blake3Hash> to_snap) {
    auto load_tree_map = [&](const core::Blake3Hash& snap_id)
        -> core::Result<std::map<std::string, core::Blake3Hash>> {
        auto s = impl_->db.get_snapshot(snap_id);
        if (!s || !s.value().has_value()) {
            return core::make_error(core::ErrorCode::NotFound, "Snapshot not found");
        }
        auto bytes = impl_->objects.get_bytes(s.value()->tree);
        if (!bytes) return bytes.error();
        auto tree = core::TreeObject::deserialize(bytes.value());
        if (!tree) return tree.error();
        std::map<std::string, core::Blake3Hash> m;
        for (const auto& e : tree.value().entries) {
            m.emplace(e.path, e.hash);
        }
        return m;
    };

    std::map<std::string, core::Blake3Hash> left;
    std::map<std::string, core::Blake3Hash> right;

    if (from_snap.has_value()) {
        auto l_res = load_tree_map(*from_snap);
        if (!l_res) return l_res.error();
        left = std::move(l_res.value());
    } else {
        auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
        if (ws_res && ws_res.value().has_value() && ws_res.value()->local_head.has_value()) {
            auto l_res = load_tree_map(*ws_res.value()->local_head);
            if (!l_res) return l_res.error();
            left = std::move(l_res.value());
        }
    }

    if (to_snap.has_value()) {
        auto r_res = load_tree_map(*to_snap);
        if (!r_res) return r_res.error();
        right = std::move(r_res.value());
    } else {
        auto scan_res = scan_and_commit();
        if (!scan_res) return scan_res.error();
        auto files_res = impl_->db.list_files(impl_->config.active_workspace_id);
        if (!files_res) return files_res.error();
        for (const auto& f : files_res.value()) {
            right.emplace(f.path, f.hash);
        }
    }

    std::vector<DiffEntry> diffs;
    for (const auto& [path, hash] : left) {
        auto it = right.find(path);
        if (it == right.end()) {
            diffs.push_back(DiffEntry{path, DiffKind::Deleted});
        } else if (it->second != hash) {
            diffs.push_back(DiffEntry{path, DiffKind::Modified});
        }
    }
    for (const auto& [path, _] : right) {
        if (left.find(path) == left.end()) {
            diffs.push_back(DiffEntry{path, DiffKind::Added});
        }
    }
    return diffs;
}

core::Result<void> WorkspaceAgent::resolve_conflict(
    const core::UuidV7& conflict_id, std::string_view choice) {
    auto conflicts_res = impl_->db.list_conflicts("open");
    if (!conflicts_res) return conflicts_res.error();

    std::optional<store::MetaDb::ConflictRecord> target;
    for (const auto& c : conflicts_res.value()) {
        if (c.id == conflict_id) {
            target = c;
            break;
        }
    }
    if (!target.has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Open conflict not found");
    }

    std::optional<core::Blake3Hash> chosen_hash;
    if (choice == "ours") {
        chosen_hash = target->ours;
    } else if (choice == "theirs") {
        chosen_hash = target->theirs;
    } else if (choice == "base") {
        chosen_hash = target->base;
    } else if (choice != "current") {
        return core::make_error(core::ErrorCode::InvalidArgument,
                                "Choice must be 'ours', 'theirs', 'base', or 'current'");
    }

    auto files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!files_res) return files_res.error();

    std::optional<core::FileEntry> file_entry;
    for (const auto& f : files_res.value()) {
        if (f.file_id == target->file_id) {
            file_entry = f;
            break;
        }
    }

    if (choice != "current" && file_entry.has_value()) {
        const auto full = impl_->project_root / std::filesystem::path(file_entry->path);
        std::error_code ec;
        if (!chosen_hash.has_value()) {
            std::filesystem::remove(full, ec);
        } else {
            auto bytes_res = impl_->objects.get_bytes(*chosen_hash);
            if (!bytes_res) return bytes_res.error();
            if (full.has_parent_path()) {
                std::filesystem::create_directories(full.parent_path(), ec);
            }
            std::ofstream out(full, std::ios::binary | std::ios::trunc);
            if (!out) {
                return core::make_error(core::ErrorCode::IoError, "Failed to write resolved file");
            }
            if (!bytes_res.value().empty()) {
                out.write(reinterpret_cast<const char*>(bytes_res.value().data()),
                          static_cast<std::streamsize>(bytes_res.value().size()));
            }
            out.flush();
        }
    }

    auto scan_res = scan_and_commit();
    if (!scan_res) return scan_res.error();

    return impl_->db.update_conflict_status(conflict_id, "resolved");
}

core::Result<std::vector<AnnotatedLine>> WorkspaceAgent::annotate(std::string_view path) {
    auto hist_res = log(200);
    if (!hist_res) return hist_res.error();
    if (hist_res.value().empty()) {
        return core::make_error(core::ErrorCode::NotFound, "No snapshots in history");
    }

    auto read_file_lines = [&](const core::SnapshotRecord& snap) -> std::vector<std::string> {
        auto tb = impl_->objects.get_bytes(snap.tree);
        if (!tb) return {};
        auto tree = core::TreeObject::deserialize(tb.value());
        if (!tree) return {};
        for (const auto& e : tree.value().entries) {
            if (e.path == path) {
                auto fb = impl_->objects.get_bytes(e.hash);
                if (!fb) return {};
                const std::string text(reinterpret_cast<const char*>(fb.value().data()),
                                       fb.value().size());
                std::vector<std::string> lines;
                std::size_t start = 0;
                while (start < text.size()) {
                    const std::size_t nl = text.find('\n', start);
                    if (nl == std::string::npos) {
                        lines.push_back(text.substr(start));
                        break;
                    }
                    lines.push_back(text.substr(start, nl - start));
                    start = nl + 1;
                }
                return lines;
            }
        }
        return {};
    };

    const auto& head_entry = hist_res.value().front();
    const auto head_lines = read_file_lines(head_entry.snapshot);
    std::vector<AnnotatedLine> out;
    out.reserve(head_lines.size());
    for (std::size_t i = 0; i < head_lines.size(); ++i) {
        out.push_back(AnnotatedLine{
            i + 1,
            head_entry.snapshot.change_id,
            head_entry.snapshot.authors.empty() ? "unknown" : head_entry.snapshot.authors[0],
            head_lines[i],
        });
    }

    // Walk backwards from newest to oldest to find the earliest snapshot where each line was introduced
    for (std::size_t h_idx = 1; h_idx < hist_res.value().size(); ++h_idx) {
        const auto& older = hist_res.value()[h_idx];
        const auto older_lines = read_file_lines(older.snapshot);
        if (older_lines.empty()) break;

        for (std::size_t i = 0; i < out.size(); ++i) {
            if (i < older_lines.size() && older_lines[i] == out[i].text) {
                out[i].change_id = older.snapshot.change_id;
                out[i].author =
                    older.snapshot.authors.empty() ? "unknown" : older.snapshot.authors[0];
            }
        }
    }

    return out;
}

core::Result<void> WorkspaceAgent::create_tag(
    std::string_view name, std::optional<core::Blake3Hash> snapshot_id) {
    core::Blake3Hash target;
    if (snapshot_id.has_value()) {
        target = *snapshot_id;
    } else {
        auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
        if (!ws_res || !ws_res.value().has_value() || !ws_res.value()->local_head.has_value()) {
            return core::make_error(core::ErrorCode::NotFound, "No local head snapshot to tag");
        }
        target = *ws_res.value()->local_head;
    }
    return impl_->db.create_tag(name, target);
}

core::Result<std::vector<store::MetaDb::TagRecord>> WorkspaceAgent::list_tags() {
    return impl_->db.list_tags();
}

core::Result<std::optional<core::Blake3Hash>> WorkspaceAgent::bisect(
    const core::Blake3Hash& good_snap,
    const core::Blake3Hash& bad_snap,
    const std::function<bool(const core::SnapshotRecord&)>& predicate) {
    // Collect chain from bad_snap back to good_snap
    std::vector<core::SnapshotRecord> chain;
    std::optional<core::Blake3Hash> cur = bad_snap;
    bool found_good = false;
    while (cur.has_value()) {
        auto s = impl_->db.get_snapshot(*cur);
        if (!s || !s.value().has_value()) break;
        chain.push_back(*s.value());
        if (*cur == good_snap) {
            found_good = true;
            break;
        }
        cur = s.value()->parents.empty()
                  ? std::nullopt
                  : std::optional<core::Blake3Hash>{s.value()->parents[0]};
    }
    if (!found_good || chain.size() < 2) {
        return std::optional<core::Blake3Hash>{std::nullopt};
    }

    // Reverse so index 0 = good_snap, index N-1 = bad_snap
    std::reverse(chain.begin(), chain.end());
    std::size_t lo = 0;
    std::size_t hi = chain.size() - 1;
    while (lo + 1 < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (predicate(chain[mid])) {
            lo = mid;  // mid is still good
        } else {
            hi = mid;  // mid is bad
        }
    }
    return std::optional<core::Blake3Hash>{chain[hi].id};
}

std::vector<EnvSuggestion> WorkspaceAgent::detect_environments() const {
    std::vector<EnvSuggestion> out;
    std::error_code ec;
    if (std::filesystem::exists(impl_->project_root / "package.json", ec)) {
        out.push_back(EnvSuggestion{"node", "package.json", "npm install"});
    }
    if (std::filesystem::exists(impl_->project_root / "requirements.txt", ec)) {
        out.push_back(EnvSuggestion{"python", "requirements.txt", "pip install -r requirements.txt"});
    } else if (std::filesystem::exists(impl_->project_root / "pyproject.toml", ec)) {
        out.push_back(EnvSuggestion{"python", "pyproject.toml", "pip install -e ."});
    }
    if (std::filesystem::exists(impl_->project_root / "Cargo.toml", ec)) {
        out.push_back(EnvSuggestion{"rust", "Cargo.toml", "cargo fetch"});
    }
    if (std::filesystem::exists(impl_->project_root / "vcpkg.json", ec)) {
        out.push_back(EnvSuggestion{"cpp-vcpkg", "vcpkg.json", "vcpkg install"});
    }
    return out;
}

core::Result<AgentStatus> WorkspaceAgent::status() {
    auto files_res = impl_->db.list_files(impl_->config.active_workspace_id);
    if (!files_res) return files_res.error();

    auto ws_res = impl_->db.get_workspace(impl_->config.active_workspace_id);
    std::string ws_name = "main";
    std::optional<core::Blake3Hash> local_head;
    if (ws_res && ws_res.value().has_value()) {
        ws_name = ws_res.value()->name;
        local_head = ws_res.value()->local_head;
    }

    std::lock_guard lock(impl_->state_mu);
    return AgentStatus{
        impl_->config,
        std::move(ws_name),
        local_head,
        files_res.value().size(),
        impl_->next_seq > 0 ? impl_->next_seq - 1 : 0,
    };
}

store::ObjectStore& WorkspaceAgent::objects() {
    return impl_->objects;
}

store::MetaDb& WorkspaceAgent::db() {
    return impl_->db;
}

const ProjectConfig& WorkspaceAgent::config() const noexcept {
    return impl_->config;
}

const std::filesystem::path& WorkspaceAgent::project_root() const noexcept {
    return impl_->project_root;
}

core::Result<void> WorkspaceAgent::set_remote(std::string remote_url, std::string branch) {
    impl_->config.remote_url = std::move(remote_url);
    impl_->config.remote_branch = std::move(branch);
    return write_config_toml(impl_->zwirl_dir / "config.toml", impl_->config);
}

}  // namespace zwirl::agent
