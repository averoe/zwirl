#include "zwirl/agent/ipc.hpp"
#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/capture/hooks.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/git/git_bridge.hpp"
#include "zwirl/git/git_host.hpp"
#include "zwirl/sync/http_hub.hpp"
#include "zwirl/sync/hub.hpp"
#include "zwirl/sync/sync_engine.hpp"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <set>
#include <thread>

namespace {

std::atomic<bool> g_stop_requested{false};

void signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}

std::string_view diff_kind_str(zwirl::agent::DiffKind k) noexcept {
    switch (k) {
        case zwirl::agent::DiffKind::Added: return "added";
        case zwirl::agent::DiffKind::Modified: return "modified";
        case zwirl::agent::DiffKind::Deleted: return "deleted";
    }
    return "modified";
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"Zwirl — local-first, offline-first version control"};

    bool json_output = false;
    app.add_flag("--json", json_output, "Emit machine-readable JSON output");

    std::string path_arg = ".";
    app.add_option("-C,--path", path_arg, "Project root directory");

    auto* init_cmd = app.add_subcommand("init", "Initialize a new Zwirl project");
    std::string owner = "local";
    init_cmd->add_option("--owner", owner, "Workspace owner identifier");

    auto* status_cmd = app.add_subcommand("status", "Show workspace status");
    auto* watch_cmd = app.add_subcommand("watch", "Run the local capture agent for this project");
    auto* doctor_cmd = app.add_subcommand("doctor", "Verify object hashes and database integrity");

    auto* save_cmd = app.add_subcommand("save", "Save a named snapshot of the current change");
    save_cmd->alias("commit");
    std::string save_msg;
    std::string save_exec_cmd;
    save_cmd->add_option("message", save_msg, "Change message")->required();
    save_cmd->add_option("--exec", save_exec_cmd, "Optional command to run and record execution state");

    auto* start_cmd = app.add_subcommand("start", "Create and switch to a new workspace");
    std::string start_name;
    std::string start_from_snap;
    std::string start_owner = "local";
    start_cmd->add_option("name", start_name, "Workspace name")->required();
    start_cmd->add_option("--from", start_from_snap, "Fork from specific snapshot hash");
    start_cmd->add_option("--owner", start_owner, "Workspace owner")->default_val("local");

    auto* load_cmd = app.add_subcommand("load", "Load a saved state (code, execution, dependencies)");
    std::string load_snap;
    bool load_recreate_env = false;
    load_cmd->add_option("snapshot", load_snap, "Snapshot hash")->required();
    load_cmd->add_flag("--recreate-env", load_recreate_env, "Recreate dependency environment");

    auto* graph_cmd = app.add_subcommand("graph", "Display the snapshot DAG tree across workspaces");

    auto* switch_cmd = app.add_subcommand("switch", "Switch to an existing workspace");
    std::string switch_name;
    switch_cmd->add_option("name", switch_name, "Workspace name")->required();

    auto* workspaces_cmd = app.add_subcommand("workspaces", "List all workspaces");
    workspaces_cmd->alias("branches");

    auto* log_cmd = app.add_subcommand("log", "Show snapshot history");
    std::size_t log_limit = 20;
    log_cmd->add_option("-n,--limit", log_limit, "Maximum snapshots to show");

    auto* diff_cmd = app.add_subcommand("diff", "Show changes between snapshots or working tree");
    std::string diff_from;
    std::string diff_to;
    diff_cmd->add_option("--from", diff_from, "Base snapshot hash");
    diff_cmd->add_option("--to", diff_to, "Target snapshot hash");

    auto* restore_cmd = app.add_subcommand("restore", "Restore a snapshot (or single path)");
    std::string restore_snap;
    std::string restore_path;
    restore_cmd->add_option("snapshot", restore_snap, "Snapshot hash")->required();
    restore_cmd->add_option("file", restore_path, "Optional file path");

    auto* undo_cmd = app.add_subcommand("undo", "Undo the last snapshot operation");

    std::string hub_dir_arg;
    app.add_option("--hub", hub_dir_arg, "Local hub directory path");

    auto* share_cmd = app.add_subcommand("share", "Sync local workspace to hub");
    auto* fetch_cmd = app.add_subcommand("fetch", "Fetch a remote workspace head without modifying files");
    std::string fetch_ws_id;
    fetch_cmd->add_option("workspace_id", fetch_ws_id, "Remote workspace UUID")->required();

    auto* review_cmd = app.add_subcommand("review", "Review a fetched snapshot");
    std::string review_snap_id;
    review_cmd->add_option("snapshot", review_snap_id, "Snapshot hash")->required();

    auto* pull_cmd = app.add_subcommand("pull", "Pull from Git remote or a fetched Hub snapshot");
    std::string pull_snap_id;
    std::string pull_base_id;
    std::vector<std::string> pull_paths;
    std::string pull_remote_arg;
    std::string pull_branch_arg;
    pull_cmd->add_option("snapshot", pull_snap_id, "Optional remote snapshot hash");
    pull_cmd->add_option("--base", pull_base_id, "Common base snapshot hash");
    pull_cmd->add_option("--path", pull_paths, "Optional selected file paths");
    pull_cmd->add_option("--remote", pull_remote_arg, "Git remote URL override");
    pull_cmd->add_option("--branch", pull_branch_arg, "Git remote branch override");

    auto* remote_cmd = app.add_subcommand("remote", "Set or show the remote Git URL");
    std::string remote_url_arg;
    std::string remote_branch_arg = "main";
    remote_cmd->add_option("url", remote_url_arg, "Remote repository URL (GitHub/GitLab/Codeberg)");
    remote_cmd->add_option("--branch", remote_branch_arg, "Remote branch")->default_val("main");

    auto* push_cmd = app.add_subcommand("push", "Push current snapshot to GitHub/GitLab/Codeberg");
    std::string push_remote_arg;
    std::string push_branch_arg;
    push_cmd->add_option("remote", push_remote_arg, "Optional remote URL override");
    push_cmd->add_option("--branch", push_branch_arg, "Optional remote branch override");

    auto* conflicts_cmd = app.add_subcommand("conflicts", "List open conflicts");
    auto* resolve_cmd = app.add_subcommand("resolve", "Resolve an open conflict");
    std::string resolve_id;
    std::string resolve_choice;
    resolve_cmd->add_option("conflict_id", resolve_id, "Conflict UUID")->required();
    resolve_cmd->add_option("choice", resolve_choice, "ours | theirs | base | current")->required();

    auto* land_cmd = app.add_subcommand("land", "Land workspace onto protected shared line");
    bool land_confirm_interference = false;
    std::string land_check_cmd;
    land_cmd->add_flag("--confirm-interference", land_confirm_interference,
                       "Confirm interference warnings");
    land_cmd->add_option("--check", land_check_cmd, "Build/test gate command");

    auto* annotate_cmd = app.add_subcommand("annotate", "Show line-by-line change and author");
    std::string annotate_path;
    annotate_cmd->add_option("file", annotate_path, "File path")->required();

    auto* tag_cmd = app.add_subcommand("tag", "Create or list immutable snapshot tags");
    std::string tag_name;
    tag_cmd->add_option("name", tag_name, "Tag name (omit to list tags)");

    auto* env_cmd = app.add_subcommand("env", "Detect project dependency environments");

    auto* gc_cmd = app.add_subcommand("gc", "Garbage collect unreachable objects");

    auto* bisect_cmd = app.add_subcommand("bisect", "Binary search snapshots for a regression");
    std::string bisect_good;
    std::string bisect_bad;
    std::string bisect_cmd_str;
    bisect_cmd->add_option("--good", bisect_good, "Known good snapshot hash")->required();
    bisect_cmd->add_option("--bad", bisect_bad, "Known bad snapshot hash")->required();
    bisect_cmd->add_option("--run", bisect_cmd_str, "Test command (0 = good, non-zero = bad)")->required();

    auto* connect_cmd = app.add_subcommand("connect", "Export, import, push, or pull via Git host");
    std::string connect_dir;
    std::string connect_mode = "export";
    std::string connect_remote;
    std::string connect_branch = "main";
    std::string connect_provider;
    connect_cmd->add_option("git_dir", connect_dir, "Git mirror repository path")->required();
    connect_cmd->add_option("--mode", connect_mode, "export | import | push | pull")
        ->default_val("export");
    connect_cmd->add_option("--remote", connect_remote, "Remote URL (GitHub/GitLab/Codeberg)");
    connect_cmd->add_option("--branch", connect_branch, "Remote branch")->default_val("main");
    connect_cmd->add_option("--provider", connect_provider, "github | gitlab | codeberg");

    auto* clone_cmd = app.add_subcommand("clone", "Clone a Git repository or Zwirl workspace");
    std::string clone_target;
    std::string clone_branch = "main";
    clone_cmd->add_option("target", clone_target, "Git URL (GitHub/GitLab/Codeberg) or workspace UUID")
        ->required();
    clone_cmd->add_option("--branch", clone_branch, "Branch to clone")->default_val("main");

    std::string hub_token;
    app.add_option("--token", hub_token, "Hub Bearer auth token");

    app.require_subcommand(1);
    CLI11_PARSE(app, argc, argv);

    const std::filesystem::path root = std::filesystem::absolute(path_arg);

    auto open_hub = [&]() -> std::unique_ptr<zwirl::sync::SyncHub> {
        if (hub_dir_arg.starts_with("http://")) {
            std::string rest = hub_dir_arg.substr(7);
            const auto colon = rest.find(':');
            std::string host = (colon == std::string::npos) ? rest : rest.substr(0, colon);
            std::uint16_t port =
                (colon == std::string::npos)
                    ? std::uint16_t{7432}
                    : static_cast<std::uint16_t>(std::stoul(rest.substr(colon + 1)));
            return std::make_unique<zwirl::sync::HttpSyncHub>(std::move(host), port, hub_token);
        }
        const std::filesystem::path hpath =
            hub_dir_arg.empty() ? (root / ".zwirl" / "hub") : std::filesystem::absolute(hub_dir_arg);
        auto hub = std::make_unique<zwirl::sync::LocalHub>(hpath);
        (void)hub->init();
        return hub;
    };

    if (*init_cmd) {
        zwirl::agent::WorkspaceAgent agent(root);
        auto res = agent.init(owner);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        auto scan_res = agent.scan_and_commit();
        const auto& cfg = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"project_id", cfg.project_id.to_string()},
                {"workspace_id", cfg.active_workspace_id.to_string()},
                {"device_id", cfg.device_id},
                {"initial_files", scan_res ? scan_res.value() : 0},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Initialized Zwirl project " << cfg.project_id.to_string()
                      << " (workspace " << cfg.active_workspace_id.to_string() << ")\n";
        }
        return 0;
    }

    if (*clone_cmd) {
        auto wid = zwirl::core::UuidV7::parse(clone_target);
        if (!wid.ok()) {
            // Treat as Git URL (GitHub / GitLab / Codeberg / local git repo)
            zwirl::agent::WorkspaceAgent agent(root);
            auto init_r = agent.init(owner);
            if (!init_r) {
                std::cerr << "Error: " << init_r.error().message << "\n";
                return 1;
            }
            (void)agent.set_remote(clone_target, clone_branch);
            zwirl::git::GitRemoteConfig rcfg;
            rcfg.remote_url = clone_target;
            rcfg.branch = clone_branch;
            rcfg.token = hub_token;
            rcfg.provider = zwirl::git::GitHostAdapter::detect_provider(clone_target);
            const auto mirror_dir = root / ".zwirl" / "git-mirror";
            auto imp_r = zwirl::git::GitHostAdapter::fetch_and_import(agent, mirror_dir, rcfg);
            if (!imp_r) {
                std::cerr << "Error: " << imp_r.error().message << "\n";
                return 1;
            }
            std::cout << "Cloned " << clone_target << " into " << root.string() << "\n";
            return 0;
        }
        zwirl::agent::WorkspaceAgent agent(root);
        auto init_r = agent.init(owner);
        if (!init_r) {
            std::cerr << "Error: " << init_r.error().message << "\n";
            return 1;
        }
        auto base_r = agent.save("clone base");
        if (!base_r) {
            std::cerr << "Error: " << base_r.error().message << "\n";
            return 1;
        }
        auto hub = open_hub();
        auto fetched = zwirl::sync::SyncEngine::fetch(agent, *hub, wid.value());
        if (!fetched) {
            std::cerr << "Error: " << fetched.error().message << "\n";
            return 1;
        }
        auto pulled = zwirl::sync::SyncEngine::pull(agent, *hub, fetched.value().id, base_r.value().id);
        if (!pulled || !pulled.value().synced) {
            std::cerr << "Error: clone pull failed\n";
            return 1;
        }
        std::cout << "Cloned workspace " << clone_target << "\n";
        return 0;
    }

    zwirl::agent::WorkspaceAgent agent(root);
    auto open_res = agent.open();
    if (!open_res) {
        std::cerr << "Error: " << open_res.error().message << "\n";
        return 1;
    }

    if (*status_cmd) {
        auto st_res = agent.status();
        if (!st_res) {
            std::cerr << "Error: " << st_res.error().message << "\n";
            return 1;
        }
        const auto& st = st_res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"project_id", st.config.project_id.to_string()},
                {"workspace_id", st.config.active_workspace_id.to_string()},
                {"workspace_name", st.workspace_name},
                {"local_head", st.local_head ? st.local_head->prefixed() : ""},
                {"device_id", st.config.device_id},
                {"tracked_files", st.tracked_files},
                {"last_seq", st.last_seq},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Project:       " << st.config.project_id.to_string() << "\n"
                      << "Workspace:     " << st.workspace_name << " ("
                      << st.config.active_workspace_id.to_string() << ")\n"
                      << "Head:          " << (st.local_head ? st.local_head->prefixed() : "(none)")
                      << "\n"
                      << "Tracked files: " << st.tracked_files << "\n"
                      << "Journal seq:   " << st.last_seq << "\n";
        }
        return 0;
    }

    if (*save_cmd) {
        zwirl::capture::HookRunner hooks(root / ".zwirl");
        auto h_res = hooks.run("pre_save", root);
        if (!h_res) {
            std::cerr << "Error: " << h_res.error().message << "\n";
            return 1;
        }
        std::optional<zwirl::core::ExecutionState> exec_state;
        if (!save_exec_cmd.empty()) {
            const std::string cmd = "cd \"" + root.string() + "\" && " + save_exec_cmd;
            const int rc = std::system(cmd.c_str());
            zwirl::core::ExecutionState es;
            es.command = save_exec_cmd;
            es.exit_code = rc;
            es.working_dir = root.string();
            exec_state = std::move(es);
        }
        auto res = agent.save(save_msg, std::move(exec_state));
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& snap = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"snapshot_id", snap.id.prefixed()},
                {"change_id", snap.change_id.to_string()},
                {"message", save_msg},
                {"state_meta", snap.state_meta ? snap.state_meta->prefixed() : ""},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Saved " << snap.id.prefixed() << ": " << save_msg << "\n";
        }
        return 0;
    }

    if (*start_cmd) {
        zwirl::core::Result<zwirl::core::WorkspaceRecord> res =
            start_from_snap.empty()
                ? agent.start_workspace(start_name, start_owner)
                : [&]() -> zwirl::core::Result<zwirl::core::WorkspaceRecord> {
                      auto h = zwirl::core::Blake3Hash::parse(start_from_snap);
                      if (!h) return h.error();
                      return agent.fork_workspace_from_snapshot(h.value(), start_name, start_owner);
                  }();
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{
                {"workspace_id", res.value().id.to_string()},
                {"name", res.value().name},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Switched to new workspace '" << res.value().name << "'\n";
        }
        return 0;
    }

    if (*load_cmd) {
        auto h = zwirl::core::Blake3Hash::parse(load_snap);
        if (!h) {
            std::cerr << "Error: " << h.error().message << "\n";
            return 1;
        }
        auto res = agent.load_state(h.value(), load_recreate_env);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& loaded = res.value();
        if (json_output) {
            nlohmann::json j{
                {"snapshot_id", loaded.snapshot.id.prefixed()},
                {"env_recreated", loaded.env_recreated},
            };
            if (loaded.state_metadata.has_value()) {
                if (loaded.state_metadata->execution.has_value()) {
                    j["execution"] = {
                        {"command", loaded.state_metadata->execution->command},
                        {"exit_code", loaded.state_metadata->execution->exit_code},
                    };
                }
                nlohmann::json deps = nlohmann::json::array();
                for (const auto& d : loaded.state_metadata->dependencies) {
                    deps.push_back({{"ecosystem", d.ecosystem}, {"manifest", d.manifest_path}});
                }
                j["dependencies"] = std::move(deps);
            }
            std::cout << j.dump(2) << "\n";
        } else {
            std::cout << "Loaded state " << loaded.snapshot.id.prefixed() << "\n";
            if (loaded.state_metadata.has_value()) {
                if (loaded.state_metadata->execution.has_value()) {
                    std::cout << "  Execution: " << loaded.state_metadata->execution->command
                              << " (exit " << loaded.state_metadata->execution->exit_code << ")\n";
                }
                for (const auto& d : loaded.state_metadata->dependencies) {
                    std::cout << "  Dependency: " << d.ecosystem << " (" << d.manifest_path
                              << ")\n";
                }
            }
        }
        return 0;
    }

    if (*graph_cmd) {
        auto res = agent.snapshot_graph();
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& n : res.value()) {
                nlohmann::json pa = nlohmann::json::array();
                for (const auto& p : n.parents) pa.push_back(p.prefixed());
                arr.push_back({{"snapshot_id", n.snapshot_id.prefixed()},
                               {"parents", std::move(pa)},
                               {"kind", zwirl::core::to_string(n.kind)},
                               {"authors", n.authors},
                               {"workspace_heads", n.workspace_heads},
                               {"has_state_meta", n.has_state_meta}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& n : res.value()) {
                std::cout << "* " << n.snapshot_id.prefixed().substr(0, 15) << " ["
                          << zwirl::core::to_string(n.kind) << "]";
                if (!n.workspace_heads.empty()) {
                    std::cout << " (";
                    for (std::size_t i = 0; i < n.workspace_heads.size(); ++i) {
                        if (i > 0) std::cout << ", ";
                        std::cout << n.workspace_heads[i];
                    }
                    std::cout << ")";
                }
                if (n.has_state_meta) std::cout << " [state]";
                std::cout << "\n";
            }
        }
        return 0;
    }

    if (*switch_cmd) {
        auto res = agent.switch_workspace(switch_name);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{
                {"workspace_id", res.value().id.to_string()},
                {"name", res.value().name},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Switched to workspace '" << res.value().name << "'\n";
        }
        return 0;
    }

    if (*log_cmd) {
        auto res = agent.log(log_limit);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& entry : res.value()) {
                arr.push_back(nlohmann::json{
                    {"snapshot_id", entry.snapshot.id.prefixed()},
                    {"kind", zwirl::core::to_string(entry.snapshot.kind)},
                    {"change_id", entry.snapshot.change_id.to_string()},
                    {"message", entry.change ? entry.change->message : ""},
                });
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& entry : res.value()) {
                std::cout << entry.snapshot.id.prefixed() << " ["
                          << zwirl::core::to_string(entry.snapshot.kind) << "]";
                if (entry.change && !entry.change->message.empty()) {
                    std::cout << " " << entry.change->message;
                }
                std::cout << "\n";
            }
        }
        return 0;
    }

    if (*diff_cmd) {
        std::optional<zwirl::core::Blake3Hash> from_h;
        std::optional<zwirl::core::Blake3Hash> to_h;
        if (!diff_from.empty()) {
            auto r = zwirl::core::Blake3Hash::parse(diff_from);
            if (!r) {
                std::cerr << "Error: " << r.error().message << "\n";
                return 1;
            }
            from_h = r.value();
        }
        if (!diff_to.empty()) {
            auto r = zwirl::core::Blake3Hash::parse(diff_to);
            if (!r) {
                std::cerr << "Error: " << r.error().message << "\n";
                return 1;
            }
            to_h = r.value();
        }
        auto res = agent.diff(from_h, to_h);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& d : res.value()) {
                arr.push_back(nlohmann::json{{"path", d.path}, {"kind", diff_kind_str(d.kind)}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& d : res.value()) {
                std::cout << diff_kind_str(d.kind) << "\t" << d.path << "\n";
            }
        }
        return 0;
    }

    if (*restore_cmd) {
        auto h = zwirl::core::Blake3Hash::parse(restore_snap);
        if (!h) {
            std::cerr << "Error: " << h.error().message << "\n";
            return 1;
        }
        std::optional<std::string_view> only;
        if (!restore_path.empty()) {
            only = restore_path;
        }
        auto res = agent.restore(h.value(), only);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{{"snapshot_id", res.value().id.prefixed()}}.dump(2) << "\n";
        } else {
            std::cout << "Restored as " << res.value().id.prefixed() << "\n";
        }
        return 0;
    }

    if (*undo_cmd) {
        auto res = agent.undo();
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{{"snapshot_id", res.value().id.prefixed()}}.dump(2) << "\n";
        } else {
            std::cout << "Undid last operation -> " << res.value().id.prefixed() << "\n";
        }
        return 0;
    }

    if (*watch_cmd) {
        auto scan_res = agent.scan_and_commit();
        if (!scan_res) {
            std::cerr << "Error: startup scan failed: " << scan_res.error().message << "\n";
            return 1;
        }
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);

        zwirl::agent::IpcServer ipc(
            zwirl::agent::default_ipc_endpoint(root),
            [&agent](std::string_view req) {
                return zwirl::agent::handle_agent_ipc_request(agent, req);
            });
        auto ipc_res = ipc.start();
        if (!ipc_res) {
            spdlog::warn("IPC server failed to start: {}", ipc_res.error().message);
        }

        auto start_res = agent.start_watching([json_output](std::size_t count) {
            if (json_output) {
                std::cout << nlohmann::json{{"event", "saved"}, {"count", count}}.dump() << "\n"
                          << std::flush;
            } else {
                std::cout << "Saved locally (" << count << " events)\n" << std::flush;
            }
        });
        if (!start_res) {
            std::cerr << "Error: " << start_res.error().message << "\n";
            return 1;
        }
        while (!g_stop_requested.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
        agent.stop_watching();
        ipc.stop();
        return 0;
    }

    if (*doctor_cmd) {
        auto db_ok = agent.db().integrity_check();
        if (!db_ok) {
            std::cerr << "Database check failed: " << db_ok.error().message << "\n";
            return 1;
        }
        auto files_res = agent.db().list_files(agent.config().active_workspace_id);
        if (!files_res) {
            std::cerr << "Error listing files: " << files_res.error().message << "\n";
            return 1;
        }
        std::size_t verified = 0;
        std::size_t failed = 0;
        for (const auto& f : files_res.value()) {
            auto v = agent.objects().verify(f.hash);
            if (v) {
                ++verified;
            } else {
                ++failed;
                std::cerr << "Corrupt/missing object for " << f.path << ": " << v.error().message
                          << "\n";
            }
        }
        if (json_output) {
            std::cout << nlohmann::json{
                {"db_integrity", "ok"},
                {"objects_verified", verified},
                {"objects_failed", failed},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Database: ok\nObjects verified: " << verified
                      << ", failed: " << failed << "\n";
        }
        return failed == 0 ? 0 : 1;
    }

    // open_hub moved above clone_cmd

    if (*share_cmd) {
        auto hub = open_hub();
        auto res = zwirl::sync::SyncEngine::sync_workspace(agent, *hub);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& r = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"synced", r.synced},
                {"had_conflicts", r.had_conflicts},
                {"new_head", r.new_head ? r.new_head->prefixed() : ""},
                {"conflicts", r.conflicts.size()},
                {"secret_warnings", r.secret_warnings.size()},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << (r.synced ? "Synced" : "Sync paused (conflicts)") << "\n";
            for (const auto& sw : r.secret_warnings) {
                std::cout << "Warning: potential secret (" << sw.rule_name << ") on line "
                          << sw.line << ": " << sw.redacted_preview << "\n";
            }
        }
        return r.had_conflicts ? 2 : 0;
    }

    if (*fetch_cmd) {
        auto wid = zwirl::core::UuidV7::parse(fetch_ws_id);
        if (!wid) {
            std::cerr << "Error: " << wid.error().message << "\n";
            return 1;
        }
        auto hub = open_hub();
        auto res = zwirl::sync::SyncEngine::fetch(agent, *hub, wid.value());
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{{"fetched_snapshot", res.value().id.prefixed()}}.dump(2)
                      << "\n";
        } else {
            std::cout << "Fetched " << res.value().id.prefixed() << "\n";
        }
        return 0;
    }

    if (*review_cmd) {
        auto sid = zwirl::core::Blake3Hash::parse(review_snap_id);
        if (!sid) {
            std::cerr << "Error: " << sid.error().message << "\n";
            return 1;
        }
        auto res = zwirl::sync::SyncEngine::review(agent, sid.value());
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json diffs = nlohmann::json::array();
            for (const auto& d : res.value().diffs) {
                diffs.push_back({{"path", d.path}, {"kind", diff_kind_str(d.kind)}});
            }
            nlohmann::json warns = nlohmann::json::array();
            for (const auto& w : res.value().interference_warnings) {
                warns.push_back({{"symbol", w.symbol},
                                 {"removed_in", w.removed_or_renamed_in},
                                 {"used_in", w.used_in}});
            }
            std::cout << nlohmann::json{
                {"snapshot", res.value().target_snapshot.prefixed()},
                {"diffs", std::move(diffs)},
                {"interference_warnings", std::move(warns)},
            }
                             .dump(2)
                      << "\n";
        } else {
            for (const auto& d : res.value().diffs) {
                std::cout << diff_kind_str(d.kind) << "\t" << d.path << "\n";
            }
            for (const auto& w : res.value().interference_warnings) {
                std::cout << "Interference warning: symbol '" << w.symbol << "' changed in "
                          << w.removed_or_renamed_in << " and used in " << w.used_in << "\n";
            }
        }
        return 0;
    }

    if (*workspaces_cmd) {
        auto res = agent.list_workspaces();
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& ws : res.value()) {
                arr.push_back({{"id", ws.id.to_string()},
                               {"name", ws.name},
                               {"active", ws.id == agent.config().active_workspace_id}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& ws : res.value()) {
                const bool active = (ws.id == agent.config().active_workspace_id);
                std::cout << (active ? "* " : "  ") << ws.name << "\n";
            }
        }
        return 0;
    }

    if (*remote_cmd) {
        if (remote_url_arg.empty()) {
            if (agent.config().remote_url.empty()) {
                std::cout << "(no remote configured)\n";
            } else {
                std::cout << agent.config().remote_url << " (" << agent.config().remote_branch
                          << ")\n";
            }
            return 0;
        }
        auto res = agent.set_remote(remote_url_arg, remote_branch_arg);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Remote set to " << remote_url_arg << " (" << remote_branch_arg << ")\n";
        return 0;
    }

    if (*push_cmd) {
        const std::string url =
            push_remote_arg.empty() ? agent.config().remote_url : push_remote_arg;
        const std::string branch =
            push_branch_arg.empty() ? agent.config().remote_branch : push_branch_arg;
        if (url.empty()) {
            std::cerr << "Error: no remote configured. Run `zwirl remote <url>` first.\n";
            return 1;
        }
        auto st = agent.status();
        if (!st || !st.value().local_head.has_value()) {
            auto saved = agent.save("push snapshot");
            if (!saved) {
                std::cerr << "Error: " << saved.error().message << "\n";
                return 1;
            }
            st = agent.status();
        }
        zwirl::git::GitRemoteConfig rcfg;
        rcfg.remote_url = url;
        rcfg.branch = branch;
        rcfg.token = hub_token;
        rcfg.provider = zwirl::git::GitHostAdapter::detect_provider(url);

        const auto mirror_dir = root / ".zwirl" / "git-mirror";
        auto res = zwirl::git::GitHostAdapter::push_snapshot(
            agent, *st.value().local_head, mirror_dir, rcfg, "Zwirl push");
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (res.value().external_push_detected) {
            std::cerr << "Remote has newer commits. Run `zwirl pull` first to merge safely.\n";
            return 2;
        }
        std::cout << "Pushed " << res.value().commit_oid << " to "
                  << zwirl::git::GitHostAdapter::provider_name(rcfg.provider) << " (" << branch
                  << ")\n";
        return 0;
    }

    if (*pull_cmd) {
        if (pull_snap_id.empty()) {
            // Pull from configured Git remote (GitHub / GitLab / Codeberg)
            const std::string url =
                pull_remote_arg.empty() ? agent.config().remote_url : pull_remote_arg;
            const std::string branch =
                pull_branch_arg.empty() ? agent.config().remote_branch : pull_branch_arg;
            if (url.empty()) {
                std::cerr << "Error: no remote configured and no snapshot hash provided.\n";
                return 1;
            }
            zwirl::git::GitRemoteConfig rcfg;
            rcfg.remote_url = url;
            rcfg.branch = branch;
            rcfg.token = hub_token;
            rcfg.provider = zwirl::git::GitHostAdapter::detect_provider(url);
            const auto mirror_dir = root / ".zwirl" / "git-mirror";
            auto res = zwirl::git::GitHostAdapter::fetch_and_import(agent, mirror_dir, rcfg);
            if (!res) {
                std::cerr << "Error: " << res.error().message << "\n";
                return 1;
            }
            std::cout << "Pulled and imported " << res.value().snapshot.id.prefixed() << "\n";
            return 0;
        }
        auto sid = zwirl::core::Blake3Hash::parse(pull_snap_id);
        auto bid = zwirl::core::Blake3Hash::parse(pull_base_id);
        if (!sid || !bid) {
            std::cerr << "Error: invalid snapshot hash\n";
            return 1;
        }
        auto hub = open_hub();
        auto res = zwirl::sync::SyncEngine::pull(agent, *hub, sid.value(), bid.value(), pull_paths);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            std::cout << nlohmann::json{
                {"pulled", res.value().synced},
                {"had_conflicts", res.value().had_conflicts},
                {"new_head", res.value().new_head ? res.value().new_head->prefixed() : ""},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << (res.value().synced ? "Pulled cleanly" : "Pull has conflicts") << "\n";
        }
        return res.value().had_conflicts ? 2 : 0;
    }

    if (*conflicts_cmd) {
        auto res = agent.db().list_conflicts("open");
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& c : res.value()) {
                arr.push_back({{"id", c.id.to_string()},
                               {"kind", c.kind},
                               {"file_id", c.file_id.to_string()},
                               {"status", c.status}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& c : res.value()) {
                std::cout << c.id.to_string() << "\t" << c.kind << "\t" << c.status << "\n";
            }
        }
        return 0;
    }

    if (*resolve_cmd) {
        auto cid = zwirl::core::UuidV7::parse(resolve_id);
        if (!cid) {
            std::cerr << "Error: " << cid.error().message << "\n";
            return 1;
        }
        auto res = agent.resolve_conflict(cid.value(), resolve_choice);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Resolved conflict " << resolve_id << " (" << resolve_choice << ")\n";
        return 0;
    }

    if (*land_cmd) {
        auto hub = open_hub();
        zwirl::sync::LandingPolicy policy;
        policy.confirm_interference = land_confirm_interference;
        policy.check_command = land_check_cmd;
        auto res = zwirl::sync::SyncEngine::land(agent, *hub, policy);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& r = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"landed", r.landed},
                {"blocked_reason", r.blocked_reason},
                {"new_shared_head", r.new_shared_head ? r.new_shared_head->prefixed() : ""},
            }
                             .dump(2)
                      << "\n";
        } else {
            if (r.landed) {
                std::cout << "Landed " << r.new_shared_head->prefixed() << "\n";
            } else {
                std::cout << "Landing blocked: " << r.blocked_reason << "\n";
            }
        }
        return r.landed ? 0 : 2;
    }

    if (*annotate_cmd) {
        auto res = agent.annotate(annotate_path);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& l : res.value()) {
                arr.push_back({{"line", l.line_number},
                               {"change_id", l.change_id.to_string()},
                               {"author", l.author},
                               {"text", l.text}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& l : res.value()) {
                std::cout << l.change_id.to_string().substr(0, 8) << " (" << l.author << ") "
                          << l.line_number << ": " << l.text << "\n";
            }
        }
        return 0;
    }

    if (*tag_cmd) {
        if (tag_name.empty()) {
            auto tags = agent.list_tags();
            if (!tags) return 1;
            for (const auto& t : tags.value()) {
                std::cout << t.name << "\t" << t.snapshot_id.prefixed() << "\n";
            }
        } else {
            auto res = agent.create_tag(tag_name);
            if (!res) {
                std::cerr << "Error: " << res.error().message << "\n";
                return 1;
            }
            std::cout << "Tagged " << tag_name << "\n";
        }
        return 0;
    }

    if (*env_cmd) {
        auto envs = agent.detect_environments();
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& e : envs) {
                arr.push_back({{"ecosystem", e.ecosystem},
                               {"manifest", e.manifest_file},
                               {"install_command", e.install_command}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& e : envs) {
                std::cout << e.ecosystem << " (" << e.manifest_file << "): " << e.install_command
                          << " [requires approval]\n";
            }
        }
        return 0;
    }

    if (*gc_cmd) {
        std::set<zwirl::core::Blake3Hash> reachable;
        auto hist = agent.log(10000);
        if (hist) {
            for (const auto& entry : hist.value()) {
                reachable.insert(entry.snapshot.id);
                reachable.insert(entry.snapshot.tree);
                auto tb = agent.objects().get_bytes(entry.snapshot.tree);
                if (tb) {
                    auto tree = zwirl::core::TreeObject::deserialize(tb.value());
                    if (tree) {
                        for (const auto& te : tree.value().entries) reachable.insert(te.hash);
                    }
                }
            }
        }
        auto tags = agent.list_tags();
        if (tags) {
            for (const auto& t : tags.value()) reachable.insert(t.snapshot_id);
        }
        auto removed = agent.objects().gc(reachable);
        if (!removed) {
            std::cerr << "Error: " << removed.error().message << "\n";
            return 1;
        }
        std::cout << "Garbage collected " << removed.value() << " unreachable objects\n";
        return 0;
    }

    if (*bisect_cmd) {
        auto g = zwirl::core::Blake3Hash::parse(bisect_good);
        auto b = zwirl::core::Blake3Hash::parse(bisect_bad);
        if (!g || !b) {
            std::cerr << "Error: invalid snapshot hash\n";
            return 1;
        }
        auto res = agent.bisect(g.value(), b.value(), [&](const zwirl::core::SnapshotRecord& s) {
            (void)agent.restore(s.id);
            const std::string cmd = "cd \"" + root.string() + "\" && " + bisect_cmd_str;
            return std::system(cmd.c_str()) == 0;
        });
        if (!res || !res.value().has_value()) {
            std::cerr << "Bisect could not isolate a breaking snapshot\n";
            return 1;
        }
        std::cout << "First bad snapshot: " << res.value()->prefixed() << "\n";
        return 0;
    }

    if (*connect_cmd) {
        if (connect_mode == "push" || connect_mode == "pull") {
            if (connect_remote.empty()) {
                std::cerr << "Error: --remote is required for push/pull\n";
                return 1;
            }
            zwirl::git::GitRemoteConfig rcfg;
            rcfg.remote_url = connect_remote;
            rcfg.branch = connect_branch;
            rcfg.token = hub_token;
            if (connect_provider == "github") rcfg.provider = zwirl::git::GitProvider::GitHub;
            else if (connect_provider == "gitlab") rcfg.provider = zwirl::git::GitProvider::GitLab;
            else if (connect_provider == "codeberg") rcfg.provider = zwirl::git::GitProvider::Codeberg;
            else rcfg.provider = zwirl::git::GitHostAdapter::detect_provider(connect_remote);

            if (connect_mode == "push") {
                auto st = agent.status();
                if (!st || !st.value().local_head.has_value()) {
                    std::cerr << "Error: no local head snapshot to push\n";
                    return 1;
                }
                auto res = zwirl::git::GitHostAdapter::push_snapshot(
                    agent, *st.value().local_head, connect_dir, rcfg, "Zwirl push");
                if (!res) {
                    std::cerr << "Error: " << res.error().message << "\n";
                    return 1;
                }
                if (res.value().external_push_detected) {
                    std::cerr << "External commits detected on remote; pull and reconcile first\n";
                    return 2;
                }
                std::cout << "Pushed commit " << res.value().commit_oid << " to "
                          << zwirl::git::GitHostAdapter::provider_name(rcfg.provider) << "\n";
            } else {
                auto res = zwirl::git::GitHostAdapter::fetch_and_import(agent, connect_dir, rcfg);
                if (!res) {
                    std::cerr << "Error: " << res.error().message << "\n";
                    return 1;
                }
                std::cout << "Pulled and imported snapshot " << res.value().snapshot.id.prefixed()
                          << "\n";
            }
            return 0;
        }

        if (connect_mode == "export") {
            auto st = agent.status();
            if (!st || !st.value().local_head.has_value()) {
                std::cerr << "Error: no local head snapshot to export\n";
                return 1;
            }
            auto res = zwirl::git::GitBridge::export_snapshot(
                agent, *st.value().local_head, connect_dir, "Zwirl export");
            if (!res) {
                std::cerr << "Error: " << res.error().message << "\n";
                return 1;
            }
            std::cout << "Exported Git commit " << res.value().commit_oid << "\n";
        } else {
            auto res = zwirl::git::GitBridge::import_head(agent, connect_dir);
            if (!res) {
                std::cerr << "Error: " << res.error().message << "\n";
                return 1;
            }
            std::cout << "Imported snapshot " << res.value().snapshot.id.prefixed() << "\n";
        }
        return 0;
    }

    return 0;
}
