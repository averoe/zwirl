#include "zwirl/agent/ipc.hpp"
#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/capture/hooks.hpp"
#include "zwirl/core/snapshot.hpp"
#include "zwirl/ml/alerts.hpp"
#include "zwirl/ml/artifacts.hpp"
#include "zwirl/ml/artifacts.hpp"
#include "zwirl/ml/diagnostics.hpp"
#include "zwirl/ml/distributed.hpp"
#include "zwirl/ml/health_bundle.hpp"
#include "zwirl/ml/importers.hpp"
#include "zwirl/ml/job_queue.hpp"
#include "zwirl/ml/telemetry.hpp"
#include "zwirl/ml/tui.hpp"
#include "zwirl/ml/reconstruct.hpp"
#include "zwirl/ml/registry.hpp"
#include "zwirl/ml/regression_gate.hpp"
#include "zwirl/ml/results_table.hpp"
#include "zwirl/ml/run_manager.hpp"
#include "zwirl/ml/sweep.hpp"
#include "zwirl/sync/http_hub.hpp"
#include "zwirl/sync/hub.hpp"
#include "zwirl/sync/sync_engine.hpp"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>

namespace {

std::atomic<bool> g_stop_requested{false};

void signal_handler(int) {
    g_stop_requested.store(true, std::memory_order_release);
}

std::string handle_ml_ipc(zwirl::agent::WorkspaceAgent& agent,
                          zwirl::ml::RunManager& runs,
                          std::string_view req_json) {
    const auto req = nlohmann::json::parse(req_json, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return nlohmann::json{{"ok", false}, {"error", "invalid JSON"}}.dump();
    }

    const std::string method = req.value("method", "");
    if (method == "ml.log_metric") {
        const std::string run_id = req.value("run_id", "");
        const std::string name = req.value("name", "");
        const std::int64_t step = req.value("step", std::int64_t{0});
        const double value = req.value("value", 0.0);
        const std::int64_t ts = req.value(
            "timestamp_ms",
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        zwirl::ml::MetricPoint pt{step, ts, value};
        auto res = runs.metrics().append(run_id, name, std::span{&pt, 1});
        if (!res) return nlohmann::json{{"ok", false}, {"error", res.error().message}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }

    if (method == "ml.set_params") {
        const std::string run_id = req.value("run_id", "");
        const std::string params = req.contains("params") ? req["params"].dump() : "{}";
        auto res = runs.set_run_params(run_id, params);
        if (!res) return nlohmann::json{{"ok", false}, {"error", res.error().message}}.dump();
        return nlohmann::json{{"ok", true}}.dump();
    }

    if (method == "ml.register_checkpoint") {
        const std::string run_id = req.value("run_id", "");
        const std::int64_t step = req.value("step", std::int64_t{0});
        const std::string path = req.value("path", "");
        const double metric = req.value("metric_value", 0.0);
        auto res = runs.register_checkpoint(agent, run_id, step, path, metric);
        if (!res) return nlohmann::json{{"ok", false}, {"error", res.error().message}}.dump();
        return nlohmann::json{
            {"ok", true},
            {"result",
             {{"id", res.value().id},
              {"hash", res.value().hash.prefixed()},
              {"step", res.value().step}}},
        }
            .dump();
    }

    return zwirl::agent::handle_agent_ipc_request(agent, req_json);
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"Zwirl — local-first ML experiment versioning, checkpointing, and reconstruction"};
    app.set_version_flag("-V,--version", "0.2.2");

    bool json_output = false;
    app.add_flag("--json", json_output, "Emit machine-readable JSON output");

    std::string path_arg = ".";
    app.add_option("-C,--path", path_arg, "Project root directory");

    std::string hub_dir_arg;
    app.add_option("--hub", hub_dir_arg, "Optional hub directory or http://host:port");

    std::string hub_token;
    app.add_option("--token", hub_token, "Hub Bearer auth token");

    // 1. Project & Agent lifecycle
    auto* init_cmd = app.add_subcommand("init", "Initialize a Zwirl ML project in this directory");
    std::string owner = "local";
    init_cmd->add_option("--owner", owner, "Researcher/owner identifier");

    auto* status_cmd = app.add_subcommand("status", "Show project, workspace, and recent run status");
    auto* watch_cmd = app.add_subcommand("watch", "Run the Zwirl ML background agent & IPC server");
    bool watch_tui = false;
    int watch_sample_ms = 2000;
    watch_cmd->add_flag("--tui", watch_tui, "Render live terminal dashboard while watching");
    watch_cmd->add_option("--sample-ms", watch_sample_ms, "Telemetry sampling interval in ms")->default_val(2000);

    auto* top_cmd = app.add_subcommand("top", "Live terminal dashboard (sparklines, GPU/queue, alerts)");
    std::string top_run_id;
    bool top_once = false;
    bool top_ascii = false;
    int top_refresh_ms = 1000;
    top_cmd->add_option("--run", top_run_id, "Focus on a specific run ID");
    top_cmd->add_flag("--once", top_once, "Render one frame and exit");
    top_cmd->add_flag("--ascii", top_ascii, "Use ASCII-only sparklines");
    top_cmd->add_option("--refresh", top_refresh_ms, "Refresh interval in ms")->default_val(1000);

    auto* health_cmd = app.add_subcommand("health", "Check store, segment, and environment health");
    health_cmd->alias("doctor");
    bool health_fix = false;
    bool health_full = false;
    std::string health_report_out;
    health_cmd->add_flag("--fix", health_fix, "Repair torn metric segments and clean temp files");
    health_cmd->add_flag("--full", health_full, "Verify all object store hashes");
    health_cmd->add_option("--report", health_report_out, "Write redacted support bundle JSON to path");

    auto* import_cmd = app.add_subcommand("import", "Idempotently import runs from MLflow, DVC, TensorBoard, W&B, or CSV");
    std::string imp_source = "mlflow";
    std::string imp_path;
    bool imp_dry_run = false;
    import_cmd->add_option("--from", imp_source, "mlflow | dvc | tensorboard | wandb | csv")->required();
    import_cmd->add_option("source_path", imp_path, "Path to source directory or file")->required();
    import_cmd->add_flag("--dry-run", imp_dry_run, "Preview import counts without writing");

    // 2. ML Runs, Tracking, Comparison, Reconstruction, Regression Gate
    auto* run_cmd = app.add_subcommand("run", "Execute and record an ML training/eval command");
    std::string run_exp = "default";
    std::string run_name;
    std::vector<std::string> run_args;
    run_cmd->add_option("--exp", run_exp, "Experiment name")->default_val("default");
    run_cmd->add_option("--name", run_name, "Optional run name");
    run_cmd->add_option("command", run_args, "Command and arguments to run")->required();

    auto* runs_cmd = app.add_subcommand("runs", "List recorded ML runs");
    runs_cmd->alias("table");
    std::string runs_exp;
    std::size_t runs_limit = 50;
    runs_cmd->add_option("--exp", runs_exp, "Filter by experiment");
    runs_cmd->add_option("-n,--limit", runs_limit, "Max runs to display")->default_val(50);

    auto* show_cmd = app.add_subcommand("show", "Inspect a run's metrics, checkpoints, and diagnostics");
    std::string show_run_id;
    show_cmd->add_option("run_id", show_run_id, "Run ID")->required();

    auto* compare_cmd = app.add_subcommand("compare", "Compare two ML runs (code, params, metrics)");
    std::string cmp_a;
    std::string cmp_b;
    compare_cmd->add_option("run_a", cmp_a, "First run ID")->required();
    compare_cmd->add_option("run_b", cmp_b, "Second run ID")->required();
    compare_cmd->add_flag("--json", json_output, "Output JSON");

    auto* reconstruct_cmd =
        app.add_subcommand("reconstruct", "Inspect or rebuild a saved state or run");
    std::string rec_target;
    bool rec_view = true;
    bool rec_resume = false;
    reconstruct_cmd->add_option("state", rec_target, "Run ID or snapshot hash")->required();
    reconstruct_cmd->add_flag("--view", rec_view, "Inspect state without executing code");
    reconstruct_cmd->add_flag("--resume", rec_resume, "Restore code and environment to resume");

    auto* gate_cmd = app.add_subcommand("gate", "CI regression gate comparing candidate vs baseline");
    std::string gate_metric;
    std::string gate_baseline;
    std::string gate_candidate;
    double gate_tol = 0.0;
    std::string gate_dir = "max";
    std::string gate_format = "text";
    std::string gate_seed_group;
    std::size_t gate_min_seeds = 1;
    gate_cmd->add_option("--metric", gate_metric, "Metric series name")->required();
    gate_cmd->add_option("--baseline", gate_baseline, "Baseline run ID or model@stage")->required();
    gate_cmd->add_option("--candidate", gate_candidate, "Candidate run ID (default: latest)");
    gate_cmd->add_option("--tolerance", gate_tol, "Allowed degradation tolerance")->default_val(0.0);
    gate_cmd->add_option("--direction", gate_dir, "min | max")->default_val("max");
    gate_cmd->add_option("--format", gate_format, "text | json | md | junit")->default_val("text");
    gate_cmd->add_option("--seed-group", gate_seed_group, "Param key for seed-aware grouping");
    gate_cmd->add_option("--min-seeds", gate_min_seeds, "Minimum seeds required")->default_val(1);

    // 2b. Results Table, Reports & Job Queue (Stages 7-10)
    auto* report_cmd = app.add_subcommand("report", "Export self-contained HTML/CSV/Markdown/LaTeX report");
    std::string report_format = "html";
    std::string report_out;
    std::string report_query;
    std::string report_sort;
    std::string report_group_by;
    std::string report_seed_metric;
    report_cmd->add_option("--format", report_format, "html | csv | md | latex")->default_val("html");
    report_cmd->add_option("-o,--output", report_out, "Output file path");
    report_cmd->add_option("--query", report_query, "Filter query (e.g. status=finished)");
    report_cmd->add_option("--sort", report_sort, "Sort column");
    report_cmd->add_option("--group-by", report_group_by, "Group runs by param for seed statistics");
    report_cmd->add_option("--seed-metric", report_seed_metric, "Metric column for seed statistics");

    auto* table_set_cmd = app.add_subcommand("table-set", "Set a manual/note cell on a run");
    std::string tset_run, tset_col, tset_val, tset_note;
    table_set_cmd->add_option("run_id", tset_run, "Run ID")->required();
    table_set_cmd->add_option("column", tset_col, "Column name")->required();
    table_set_cmd->add_option("value", tset_val, "Value")->required();
    table_set_cmd->add_option("--note", tset_note, "Optional edit note");

    auto* table_import_cmd = app.add_subcommand("table-import", "Import CSV notes/tags by run_id");
    std::string timport_file;
    table_import_cmd->add_option("file", timport_file, "CSV file path")->required();

    auto* submit_cmd = app.add_subcommand("submit", "Submit a training job to the local GPU/resource queue");
    std::vector<std::string> sub_cmd_args;
    std::string sub_name, sub_after;
    int sub_prio = 0;
    std::uint32_t sub_gpus = 1, sub_cpus = 1, sub_retries = 3;
    std::uint64_t sub_mem = 1024, sub_every = 0;
    bool sub_shell = false;
    submit_cmd->add_option("command", sub_cmd_args, "Command and arguments to execute")->required();
    submit_cmd->add_flag("--shell", sub_shell, "Execute command via system shell");
    submit_cmd->add_option("--name", sub_name, "Optional job name");
    submit_cmd->add_option("--priority", sub_prio, "Job priority (higher runs first)")->default_val(0);
    submit_cmd->add_option("--gpus", sub_gpus, "GPUs required")->default_val(1);
    submit_cmd->add_option("--cpus", sub_cpus, "CPUs required")->default_val(1);
    submit_cmd->add_option("--mem", sub_mem, "Memory MB required")->default_val(1024);
    submit_cmd->add_option("--after", sub_after, "Dependency job_id");
    submit_cmd->add_option("--every", sub_every, "Recurring interval in seconds")->default_val(0);
    submit_cmd->add_option("--retries", sub_retries, "Max retries on preemption/OOM")->default_val(3);

    auto* queue_cmd = app.add_subcommand("queue", "List or run jobs in the local resource queue");
    bool queue_run_next = false;
    queue_cmd->add_flag("--run-next", queue_run_next, "Execute the next eligible queued job");

    auto* cancel_cmd = app.add_subcommand("cancel", "Cancel a queued or running job");
    std::string cancel_job_id;
    cancel_cmd->add_option("job_id", cancel_job_id, "Job ID")->required();

    // 2c. Diagnostics, Alerts, Model Registry & Sweeps (Stages 12-16)
    auto* diagnose_cmd = app.add_subcommand("diagnose", "Run configurable diagnostics on a run");
    std::string diag_run_id;
    double diag_div = 5.0;
    diagnose_cmd->add_option("run_id", diag_run_id, "Run ID")->required();
    diagnose_cmd->add_option("--divergence", diag_div, "Loss divergence factor")->default_val(5.0);

    auto* alert_add_cmd = app.add_subcommand("alert-add", "Add an alert rule");
    std::string al_name, al_cond, al_sink = "webhook", al_target, al_secret_env;
    alert_add_cmd->add_option("--name", al_name, "Rule name")->required();
    alert_add_cmd->add_option("--condition", al_cond, "Condition e.g. 'loss > 5.0'")->required();
    alert_add_cmd->add_option("--sink", al_sink, "webhook|slack|discord|teams|smtp|desktop|command")->default_val("webhook");
    alert_add_cmd->add_option("--target", al_target, "Target ref or env var")->required();
    alert_add_cmd->add_option("--secret-env", al_secret_env, "Env var holding signing secret");

    auto* alert_list_cmd = app.add_subcommand("alert-list", "List alert rules and queued events");

    auto* model_reg_cmd = app.add_subcommand("model-register", "Register an immutable model version");
    std::string mr_name, mr_run, mr_art, mr_hash = "b3:00", mr_actor = "user", mr_card;
    model_reg_cmd->add_option("name", mr_name, "Model name")->required();
    model_reg_cmd->add_option("--run", mr_run, "Run ID")->required();
    model_reg_cmd->add_option("--artifact", mr_art, "Artifact ref")->required();
    model_reg_cmd->add_option("--hash", mr_hash, "Content hash")->default_val("b3:00");
    model_reg_cmd->add_option("--actor", mr_actor, "Actor")->default_val("user");
    model_reg_cmd->add_option("--card", mr_card, "Model card markdown");

    auto* model_fetch_cmd = app.add_subcommand("model-fetch", "Resolve and fetch a model version/stage/alias");
    std::string mf_ref;
    model_fetch_cmd->add_option("ref", mf_ref, "Model ref (e.g. clf@production or clf:v1)")->required();

    auto* model_promote_cmd = app.add_subcommand("model-promote", "Request promotion of a model version");
    std::string mp_name, mp_stage = "staging", mp_actor = "alice", mp_reason;
    std::uint32_t mp_ver = 1;
    model_promote_cmd->add_option("name", mp_name, "Model name")->required();
    model_promote_cmd->add_option("--version", mp_ver, "Version number")->required();
    model_promote_cmd->add_option("--stage", mp_stage, "staging | production | archived")->default_val("staging");
    model_promote_cmd->add_option("--actor", mp_actor, "Requester")->default_val("alice");
    model_promote_cmd->add_option("--reason", mp_reason, "Reason");

    auto* model_approve_cmd = app.add_subcommand("model-approve", "Approve a pending promotion request");
    std::string ma_req, ma_actor = "bob", ma_role;
    model_approve_cmd->add_option("request_id", ma_req, "Request ID")->required();
    model_approve_cmd->add_option("--actor", ma_actor, "Approver")->default_val("bob");
    model_approve_cmd->add_option("--role", ma_role, "Approver role (only used if no users registered)");

    auto* model_role_cmd = app.add_subcommand("model-role", "Assign a stored registry role to a user");
    std::string mrole_user, mrole_role, mrole_actor = "admin";
    model_role_cmd->add_option("username", mrole_user, "Username")->required();
    model_role_cmd->add_option("role", mrole_role, "viewer | developer | maintainer | admin")->required();
    model_role_cmd->add_option("--actor", mrole_actor, "Admin actor")->default_val("admin");

    auto* sweep_create_cmd = app.add_subcommand("sweep-create", "Create or resume a hyperparameter sweep");
    std::string sw_id, sw_metric = "val_loss", sw_dir = "min", sw_space_json = "[]";
    std::uint32_t sw_max = 10;
    sweep_create_cmd->add_option("sweep_id", sw_id, "Sweep ID")->required();
    sweep_create_cmd->add_option("--metric", sw_metric, "Objective metric")->default_val("val_loss");
    sweep_create_cmd->add_option("--direction", sw_dir, "min | max")->default_val("min");
    sweep_create_cmd->add_option("--max-trials", sw_max, "Max trials")->default_val(10);
    sweep_create_cmd->add_option("--space", sw_space_json, "JSON array of param specs")->default_val("[]");

    auto* sweep_next_cmd = app.add_subcommand("sweep-next", "Allocate next trial parameters from a sweep");
    std::string swn_id;
    sweep_next_cmd->add_option("sweep_id", swn_id, "Sweep ID")->required();

    auto* sweep_report_cmd = app.add_subcommand("sweep-report", "Report trial objective value (or intermediate step)");
    std::string swr_id;
    std::uint32_t swr_trial = 0;
    double swr_val = 0.0;
    std::int64_t swr_step = -1;
    sweep_report_cmd->add_option("sweep_id", swr_id, "Sweep ID")->required();
    sweep_report_cmd->add_option("--trial", swr_trial, "Trial index")->required();
    sweep_report_cmd->add_option("--value", swr_val, "Objective metric value")->required();
    sweep_report_cmd->add_option("--step", swr_step, "Optional intermediate step for pruning")->default_val(-1);

    auto* sweep_best_cmd = app.add_subcommand("sweep-best", "Print the best completed trial of a sweep");
    std::string swb_id;
    sweep_best_cmd->add_option("sweep_id", swb_id, "Sweep ID")->required();

    // 3. Save/Load/Checkpoint State & DAG Workspaces
    auto* save_cmd = app.add_subcommand("save", "Save a named state (code, dependencies, exec)");
    std::string save_msg;
    std::string save_exec_cmd;
    save_cmd->add_option("message", save_msg, "State description")->required();
    save_cmd->add_option("--exec", save_exec_cmd, "Optional command to run and record");

    auto* load_cmd = app.add_subcommand("load", "Load a saved state (code, execution, dependencies)");
    std::string load_snap;
    bool load_recreate_env = false;
    load_cmd->add_option("snapshot", load_snap, "Snapshot hash")->required();
    load_cmd->add_flag("--recreate-env", load_recreate_env, "Recreate dependency environment");

    auto* start_cmd = app.add_subcommand("start", "Fork a new experiment workspace");
    std::string start_name;
    std::string start_from;
    std::string start_owner = "local";
    start_cmd->add_option("name", start_name, "Workspace name")->required();
    start_cmd->add_option("--from", start_from, "Fork from specific snapshot hash");
    start_cmd->add_option("--owner", start_owner, "Owner identifier")->default_val("local");

    auto* switch_cmd = app.add_subcommand("switch", "Switch active experiment workspace");
    std::string switch_name;
    switch_cmd->add_option("name", switch_name, "Workspace name")->required();

    auto* graph_cmd = app.add_subcommand("graph", "Display the snapshot DAG across workspaces");

    auto* share_cmd = app.add_subcommand("share", "Sync local state and runs to an optional hub");
    share_cmd->add_option("--hub", hub_dir_arg, "Hub directory or http://host:port");
    share_cmd->add_option("--token", hub_token, "Hub Bearer auth token");

    auto* fetch_cmd = app.add_subcommand("fetch", "Fetch remote workspace snapshot from a hub without changing working files");
    std::string fetch_ws_id;
    fetch_cmd->add_option("--hub", hub_dir_arg, "Hub directory or http://host:port");
    fetch_cmd->add_option("--token", hub_token, "Hub Bearer auth token");
    fetch_cmd->add_option("--workspace", fetch_ws_id, "Remote workspace UUID (defaults to active workspace)");

    auto* pull_cmd = app.add_subcommand("pull", "Fetch and merge remote workspace changes from a hub");
    std::string pull_ws_id;
    pull_cmd->add_option("--hub", hub_dir_arg, "Hub directory or http://host:port");
    pull_cmd->add_option("--token", hub_token, "Hub Bearer auth token");
    pull_cmd->add_option("--workspace", pull_ws_id, "Remote workspace UUID (defaults to active workspace)");

    auto* audit_verify_cmd = app.add_subcommand("audit-verify", "Verify model registry audit hash chain");

    auto* gc_cmd = app.add_subcommand("gc", "Garbage-collect unreferenced objects in the local store");

    app.require_subcommand(1);
    CLI11_PARSE(app, argc, argv);

    std::filesystem::path root = std::filesystem::absolute(path_arg);
    if (!*init_cmd && path_arg == ".") {
        std::filesystem::path probe = root;
        std::error_code pec;
        while (!probe.empty()) {
            if (std::filesystem::is_directory(probe / ".zwirl", pec)) {
                root = probe;
                break;
            }
            const auto parent = probe.parent_path();
            if (parent == probe) break;
            probe = parent;
        }
    }

    if (*init_cmd) {
        std::error_code iec;
        if (std::filesystem::exists(root / ".zwirl" / "config.toml", iec)) {
            std::cout << "Project is already initialized in " << root.string() << "\n";
            return 0;
        }
        zwirl::agent::WorkspaceAgent agent(root);
        auto res = agent.init(owner);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        auto scan_res = agent.scan_and_commit();
        zwirl::ml::RunManager runs(root);
        (void)runs.open();

        const auto& cfg = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"project_id", cfg.project_id.to_string()},
                {"workspace_id", cfg.active_workspace_id.to_string()},
                {"initial_files", scan_res ? scan_res.value() : 0},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Initialized Zwirl ML project " << cfg.project_id.to_string() << "\n";
        }
        return 0;
    }

    zwirl::agent::WorkspaceAgent agent(root);
    auto open_res = agent.open();
    if (!open_res) {
        std::cerr << "Error: not a Zwirl project; run `zwirl init` ("
                  << open_res.error().message << ")\n";
        return 1;
    }

    zwirl::ml::RunManager runs(root);
    auto ml_open = runs.open();
    if (!ml_open) {
        std::cerr << "Error: " << ml_open.error().message << "\n";
        return 1;
    }

    if (*status_cmd) {
        auto st_res = agent.status();
        auto recent_runs = runs.list_runs("", 5);
        if (!st_res) {
            std::cerr << "Error: " << st_res.error().message << "\n";
            return 1;
        }
        const auto& st = st_res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"project_id", st.config.project_id.to_string()},
                {"workspace", st.workspace_name},
                {"tracked_files", st.tracked_files},
                {"recent_runs", recent_runs ? recent_runs.value().size() : 0},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Project:       " << st.config.project_id.to_string() << "\n"
                      << "Workspace:     " << st.workspace_name << "\n"
                      << "Tracked files: " << st.tracked_files << "\n"
                      << "Recent runs:   " << (recent_runs ? recent_runs.value().size() : 0) << "\n";
        }
        return 0;
    }

    if (*watch_cmd) {
        (void)agent.scan_and_commit();
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);

        zwirl::agent::IpcServer ipc(
            zwirl::agent::default_ipc_endpoint(root),
            [&agent, &runs](std::string_view req) { return handle_ml_ipc(agent, runs, req); });
        (void)ipc.start();
        auto start_res = agent.start_watching(nullptr);
        if (!start_res) {
            std::cerr << "Error: " << start_res.error().message << "\n";
            return 1;
        }

        zwirl::ml::HardwareTelemetrySampler sampler;
        std::thread telemetry_thread([&]() {
            std::int64_t step = 0;
            while (!g_stop_requested.load(std::memory_order_acquire)) {
                auto sample = sampler.sample_once();
                auto recent = runs.list_runs("", 1);
                if (recent && !recent.value().empty() &&
                    recent.value().front().status == zwirl::ml::RunStatus::Open) {
                    (void)sampler.record_and_analyze(
                        runs.metrics(), recent.value().front().run_id, step++, sample);
                }
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(std::max(250, watch_sample_ms)));
            }
        });

        if (watch_tui) {
            zwirl::ml::TuiOptions opts;
            opts.refresh_ms = std::max(250, watch_sample_ms);
            zwirl::ml::TerminalDashboard::run_loop(
                runs, root / ".zwirl", sampler, opts, g_stop_requested);
        } else {
            while (!g_stop_requested.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
            }
        }
        g_stop_requested.store(true, std::memory_order_release);
        if (telemetry_thread.joinable()) telemetry_thread.join();
        agent.stop_watching();
        ipc.stop();
        return 0;
    }

    if (*top_cmd) {
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
        zwirl::ml::HardwareTelemetrySampler sampler;
        zwirl::ml::TuiOptions opts;
        opts.focus_run_id = top_run_id;
        opts.once = top_once;
        opts.ascii_only = top_ascii;
        opts.refresh_ms = top_refresh_ms;
        zwirl::ml::TerminalDashboard::run_loop(
            runs, root / ".zwirl", sampler, opts, g_stop_requested);
        return 0;
    }

    if (*health_cmd) {
        auto rep = zwirl::ml::HealthChecker::run_deep_check(
            agent, runs, root, health_full, health_fix);
        if (!rep) {
            std::cerr << "Error: " << rep.error().message << "\n";
            return 1;
        }
        const auto& r = rep.value();
        if (!health_report_out.empty()) {
            auto bres = zwirl::ml::HealthChecker::write_support_bundle(r, root, health_report_out);
            if (!bres) {
                std::cerr << "Error: " << bres.error().message << "\n";
                return 1;
            }
            if (!json_output) {
                std::cout << "Wrote redacted support bundle to " << health_report_out << "\n";
            }
        }
        if (json_output) {
            std::cout << nlohmann::json{
                {"healthy", r.healthy},
                {"checks", r.checks},
                {"warnings", r.warnings},
                {"repaired_segments", r.repaired_segments},
                {"removed_tmp_files", r.removed_tmp_files},
                {"marked_lost_runs", r.marked_lost_runs},
                {"verified_objects", r.verified_objects},
                {"corrupt_objects", r.corrupt_objects},
            }
                             .dump(2)
                      << "\n";
        } else {
            for (const auto& c : r.checks) std::cout << "[ok] " << c << "\n";
            for (const auto& w : r.warnings) std::cout << "[warn] " << w << "\n";
            if (health_fix) {
                std::cout << "Repaired segments: " << r.repaired_segments
                          << ", removed temp files: " << r.removed_tmp_files
                          << ", marked lost runs: " << r.marked_lost_runs << "\n";
            }
        }
        return r.healthy ? 0 : 1;
    }

    if (*import_cmd) {
        if (imp_source != "mlflow" && imp_source != "dvc" && imp_source != "tensorboard" &&
            imp_source != "tb" && imp_source != "wandb" && imp_source != "csv") {
            std::cerr << "Error: unknown import source '" << imp_source
                      << "' (expected mlflow|dvc|tensorboard|wandb|csv)\n";
            return 1;
        }
        zwirl::ml::ImporterEngine imp;
        if (auto r = imp.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        auto rep = imp.import_from(agent, runs, zwirl::ml::import_source_from_string(imp_source),
                                   imp_path, imp_dry_run);
        if (!rep) {
            std::cerr << "Error: " << rep.error().message << "\n";
            return 1;
        }
        const auto& r = rep.value();
        std::cout << (r.dry_run ? "[dry-run] " : "")
                  << "Discovered=" << r.runs_discovered
                  << " Imported=" << r.runs_imported
                  << " Skipped=" << r.runs_skipped
                  << " Metrics=" << r.metrics_imported << "\n";
        return 0;
    }

    if (*run_cmd) {
        auto res = zwirl::ml::execute_ml_run(agent, runs, run_args, run_exp, run_name);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& r = res.value();
        if (json_output) {
            std::cout << nlohmann::json{
                {"run_id", r.run_id},
                {"experiment", r.experiment},
                {"status", zwirl::ml::to_string(r.status)},
                {"exit_code", r.exit_code},
                {"code_snapshot", r.code_snapshot ? r.code_snapshot->prefixed() : ""},
                {"final_seal", r.final_seal ? r.final_seal->prefixed() : ""},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Run " << r.run_id << " (" << zwirl::ml::to_string(r.status)
                      << ", exit " << r.exit_code << ")\n";
        }
        return r.exit_code;
    }

    if (*runs_cmd) {
        auto res = runs.list_runs(runs_exp, runs_limit);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        if (json_output) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& r : res.value()) {
                arr.push_back({{"run_id", r.run_id},
                               {"experiment", r.experiment},
                               {"name", r.name},
                               {"status", zwirl::ml::to_string(r.status)},
                               {"exit_code", r.exit_code},
                               {"command", r.command}});
            }
            std::cout << arr.dump(2) << "\n";
        } else {
            for (const auto& r : res.value()) {
                std::cout << r.run_id << "\t" << r.experiment << "\t"
                          << zwirl::ml::to_string(r.status) << "\t" << r.command << "\n";
            }
        }
        return 0;
    }

    if (*show_cmd) {
        auto r_res = runs.get_run(show_run_id);
        if (!r_res || !r_res.value().has_value()) {
            std::cerr << "Error: run not found: " << show_run_id << "\n";
            return 1;
        }
        const auto& r = *r_res.value();
        auto series = runs.metrics().list_series(r.run_id);
        auto cps = runs.list_checkpoints(r.run_id);
        auto diags = runs.diagnose_run(r.run_id);

        if (json_output) {
            nlohmann::json s_arr = nlohmann::json::array();
            if (series) {
                for (const auto& s : series.value()) {
                    s_arr.push_back({{"name", s.name},
                                     {"count", s.count},
                                     {"min", s.min_val},
                                     {"max", s.max_val},
                                     {"last", s.last_val}});
                }
            }
            nlohmann::json d_arr = nlohmann::json::array();
            if (diags) {
                for (const auto& d : diags.value()) {
                    d_arr.push_back({{"severity", d.severity},
                                     {"code", d.code},
                                     {"message", d.message}});
                }
            }
            std::cout << nlohmann::json{
                {"run_id", r.run_id},
                {"status", zwirl::ml::to_string(r.status)},
                {"command", r.command},
                {"code_snapshot", r.code_snapshot ? r.code_snapshot->prefixed() : ""},
                {"final_seal", r.final_seal ? r.final_seal->prefixed() : ""},
                {"series", std::move(s_arr)},
                {"checkpoints", cps ? cps.value().size() : 0},
                {"diagnostics", std::move(d_arr)},
            }
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Run:         " << r.run_id << " [" << zwirl::ml::to_string(r.status)
                      << "]\n"
                      << "Command:     " << r.command << "\n"
                      << "Snapshot:    " << (r.code_snapshot ? r.code_snapshot->prefixed() : "")
                      << "\n"
                      << "Final seal:  " << (r.final_seal ? r.final_seal->prefixed() : "") << "\n";
            if (series && !series.value().empty()) {
                std::cout << "Metrics:\n";
                for (const auto& s : series.value()) {
                    std::cout << "  " << s.name << ": last=" << s.last_val << " min=" << s.min_val
                              << " max=" << s.max_val << " (n=" << s.count << ")\n";
                }
            }
            if (diags && !diags.value().empty()) {
                std::cout << "Diagnostics:\n";
                for (const auto& d : diags.value()) {
                    std::cout << "  [" << d.severity << "] " << d.message << "\n";
                }
            }
        }
        return 0;
    }

    if (*compare_cmd) {
        auto ra = runs.get_run(cmp_a);
        auto rb = runs.get_run(cmp_b);
        if (!ra || !ra.value().has_value() || !rb || !rb.value().has_value()) {
            std::cerr << "Error: one or both runs not found\n";
            return 1;
        }
        auto sa = runs.metrics().list_series(cmp_a);
        auto sb = runs.metrics().list_series(cmp_b);
        if (json_output) {
            nlohmann::json diffs = nlohmann::json::array();
            if (sa && sb) {
                for (const auto& a : sa.value()) {
                    for (const auto& b : sb.value()) {
                        if (a.name == b.name) {
                            diffs.push_back({{"metric", a.name},
                                             {"a", a.last_val},
                                             {"b", b.last_val},
                                             {"delta", b.last_val - a.last_val}});
                        }
                    }
                }
            }
            std::cout << nlohmann::json{{"run_a", cmp_a}, {"run_b", cmp_b}, {"metrics", diffs}}
                             .dump(2)
                      << "\n";
        } else {
            std::cout << "Comparing " << cmp_a << " vs " << cmp_b << "\n";
            if (sa && sb) {
                for (const auto& a : sa.value()) {
                    for (const auto& b : sb.value()) {
                        if (a.name == b.name) {
                            std::cout << "  " << a.name << ": " << a.last_val << " vs "
                                      << b.last_val << " (delta " << (b.last_val - a.last_val)
                                      << ")\n";
                        }
                    }
                }
            }
        }
        return 0;
    }

    if (*reconstruct_cmd) {
        const auto zwirl_dir = root / ".zwirl";
        if (rec_resume) {
            auto rep_res = zwirl::ml::ReconstructEngine::resume_state(
                runs, root, zwirl_dir, rec_target);
            if (!rep_res) {
                std::cerr << "Error: " << rep_res.error().message << "\n";
                return 1;
            }
            const auto& rep = rep_res.value();
            if (json_output) {
                std::cout << nlohmann::json{
                    {"run_id", rep.run_id},
                    {"rating", zwirl::ml::repro_rating_to_string(rep.rating)},
                    {"workspace_dir", rep.workspace_dir.string()},
                    {"code_restored", rep.code_restored},
                    {"env_matched", rep.env_matched},
                    {"data_matched", rep.data_matched},
                    {"checkpoint_valid", rep.checkpoint_valid},
                    {"selected_checkpoint", rep.selected_checkpoint},
                    {"differences", rep.differences},
                }.dump(2) << "\n";
            } else {
                std::cout << "Reconstructed run: " << rep.run_id << "\n"
                          << "Rating:            " << zwirl::ml::repro_rating_to_string(rep.rating) << "\n"
                          << "Workspace:         " << rep.workspace_dir.string() << "\n"
                          << "Checkpoint:        " << (rep.selected_checkpoint.empty() ? "none" : rep.selected_checkpoint) << "\n";
                for (const auto& d : rep.differences) {
                    std::cout << "  diff: " << d << "\n";
                }
            }
            return 0;
        }
        auto view_res = zwirl::ml::ReconstructEngine::inspect_state(runs, zwirl_dir, rec_target);
        if (!view_res) {
            std::cerr << "Error: " << view_res.error().message << "\n";
            return 1;
        }
        const auto& v = view_res.value();
        std::cout << "Run " << v.run.run_id << " (" << zwirl::ml::to_string(v.run.status)
                  << ") command: " << v.run.command << "\n";
        for (const auto& s : v.metrics) {
            std::cout << "  " << s.name << ": last=" << s.last_val << " (n=" << s.count << ")\n";
        }
        std::cout << "Checkpoints: " << v.checkpoints.size() << "\n";
        return 0;
    }

    if (*gate_cmd) {
        if (gate_tol < 0.0) {
            std::cerr << "Error: --tolerance must be non-negative (got " << gate_tol << ")\n";
            return 1;
        }
        if (gate_dir != "min" && gate_dir != "max") {
            std::cerr << "Error: invalid --direction '" << gate_dir << "' (expected min|max)\n";
            return 1;
        }
        if (gate_format != "text" && gate_format != "json" && gate_format != "md" &&
            gate_format != "junit") {
            std::cerr << "Error: invalid --format '" << gate_format
                      << "' (expected text|json|md|junit)\n";
            return 1;
        }
        zwirl::ml::ModelRegistry reg;
        (void)reg.open(root / ".zwirl");
        zwirl::ml::GateRequest req;
        req.metric = gate_metric;
        req.baseline_ref = gate_baseline;
        req.candidate_ref = gate_candidate.empty() ? "latest" : gate_candidate;
        req.tolerance = gate_tol;
        req.direction = gate_dir;
        req.seed_group_param = gate_seed_group;
        req.min_seeds = gate_min_seeds;
        auto res = zwirl::ml::RegressionGate::evaluate(runs, req, &reg);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        const auto& gr = res.value();
        if (json_output || gate_format == "json") {
            std::cout << zwirl::ml::RegressionGate::format_json(gr) << "\n";
        } else if (gate_format == "md") {
            std::cout << zwirl::ml::RegressionGate::format_markdown(gr);
        } else if (gate_format == "junit") {
            std::cout << zwirl::ml::RegressionGate::format_junit_xml(gr);
        } else {
            std::cout << zwirl::ml::RegressionGate::format_text(gr);
        }
        return gr.outcome == zwirl::ml::GateOutcome::Pass ? 0 : 1;
    }

    if (*save_cmd) {
        std::optional<zwirl::core::ExecutionState> exec_state;
        if (!save_exec_cmd.empty()) {
            const std::string cmd = "cd \"" + root.string() + "\" && " + save_exec_cmd;
            const int rc = std::system(cmd.c_str());
            exec_state = zwirl::core::ExecutionState{save_exec_cmd, rc, std::nullopt, std::nullopt,
                                                     root.string()};
        }
        auto res = agent.save(save_msg, std::move(exec_state));
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Saved " << res.value().id.prefixed() << "\n";
        return 0;
    }

    if (*load_cmd) {
        std::optional<zwirl::core::Blake3Hash> target_hash;
        auto h = zwirl::core::Blake3Hash::parse(load_snap);
        if (h) {
            target_hash = h.value();
        } else {
            auto graph = agent.snapshot_graph();
            if (graph) {
                std::vector<zwirl::core::Blake3Hash> matches;
                for (const auto& node : graph.value()) {
                    const auto p = node.snapshot_id.prefixed();
                    const auto hx = node.snapshot_id.hex();
                    if (p.rfind(load_snap, 0) == 0 || hx.rfind(load_snap, 0) == 0) {
                        matches.push_back(node.snapshot_id);
                    }
                }
                if (matches.size() == 1) {
                    target_hash = matches[0];
                } else if (matches.size() > 1) {
                    std::cerr << "Error: ambiguous snapshot prefix '" << load_snap << "'\n";
                    return 1;
                }
            }
        }
        if (!target_hash) {
            std::cerr << "Error: invalid or unknown snapshot '" << load_snap << "'\n";
            return 1;
        }
        auto res = agent.load_state(*target_hash, load_recreate_env);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Saved unsaved work to recovery snapshot before restoring.\n";
        std::cout << "Loaded state " << res.value().snapshot.id.prefixed() << "\n";
        return 0;
    }

    if (*start_cmd) {
        auto res =
            start_from.empty()
                ? agent.start_workspace(start_name, start_owner)
                : [&]() -> zwirl::core::Result<zwirl::core::WorkspaceRecord> {
                      auto h = zwirl::core::Blake3Hash::parse(start_from);
                      if (!h) return h.error();
                      return agent.fork_workspace_from_snapshot(h.value(), start_name, start_owner);
                  }();
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Switched to workspace '" << res.value().name << "'\n";
        return 0;
    }

    if (*switch_cmd) {
        auto res = agent.switch_workspace(switch_name);
        if (!res) {
            std::cerr << "Error: " << res.error().message << "\n";
            return 1;
        }
        std::cout << "Switched to workspace '" << res.value().name << "'\n";
        return 0;
    }

    if (*graph_cmd) {
        auto res = agent.snapshot_graph();
        if (!res) return 1;
        for (const auto& n : res.value()) {
            std::cout << "* " << n.snapshot_id.prefixed().substr(0, 15) << " ["
                      << zwirl::core::to_string(n.kind) << "]\n";
        }
        return 0;
    }

    if (*share_cmd || *fetch_cmd || *pull_cmd) {
        auto run_with_hub = [&](auto&& fn) -> int {
            const bool is_http = (hub_dir_arg.rfind("http://", 0) == 0 ||
                                  hub_dir_arg.rfind("https://", 0) == 0);
            if (is_http) {
                std::string rest = (hub_dir_arg.rfind("https://", 0) == 0)
                                       ? hub_dir_arg.substr(8)
                                       : hub_dir_arg.substr(7);
                auto slash = rest.find('/');
                if (slash != std::string::npos) rest = rest.substr(0, slash);
                std::string host = rest;
                std::uint16_t port = (hub_dir_arg.rfind("https://", 0) == 0) ? 443 : 80;
                auto colon = rest.rfind(':');
                if (colon != std::string::npos) {
                    host = rest.substr(0, colon);
                    try {
                        port = static_cast<std::uint16_t>(std::stoul(rest.substr(colon + 1)));
                    } catch (...) {
                        std::cerr << "Error: invalid hub port in '" << hub_dir_arg << "'\n";
                        return 1;
                    }
                }
                zwirl::sync::HttpSyncHub http_hub(host, port, hub_token);
                return fn(http_hub);
            }
            const std::filesystem::path hpath =
                hub_dir_arg.empty() ? (root / ".zwirl" / "hub")
                                    : std::filesystem::absolute(hub_dir_arg);
            zwirl::sync::LocalHub hub(hpath);
            auto hub_init = hub.init();
            if (!hub_init) {
                std::cerr << "Error: " << hub_init.error().message << "\n";
                return 1;
            }
            return fn(hub);
        };

        if (*share_cmd) {
            return run_with_hub([&](zwirl::sync::SyncHub& hub) -> int {
                auto res = zwirl::sync::SyncEngine::sync_workspace(agent, hub);
                if (!res) {
                    std::cerr << "Error: " << res.error().message << "\n";
                    return 1;
                }
                std::cout << (res.value().synced ? "Synced" : "Sync paused (conflicts)") << "\n";
                return res.value().synced ? 0 : 1;
            });
        }

        const std::string target_ws_str = *fetch_cmd ? fetch_ws_id : pull_ws_id;
        zwirl::core::UuidV7 target_ws = agent.config().active_workspace_id;
        if (!target_ws_str.empty()) {
            auto parsed_ws = zwirl::core::UuidV7::parse(target_ws_str);
            if (!parsed_ws) {
                std::cerr << "Error: invalid workspace UUID: " << target_ws_str << "\n";
                return 1;
            }
            target_ws = parsed_ws.value();
        }

        return run_with_hub([&](zwirl::sync::SyncHub& hub) -> int {
            auto snap_res = zwirl::sync::SyncEngine::fetch(agent, hub, target_ws);
            if (!snap_res) {
                std::cerr << "Error: " << snap_res.error().message << "\n";
                return 1;
            }
            if (*fetch_cmd) {
                std::cout << "Fetched " << snap_res.value().id.prefixed() << "\n";
                return 0;
            }
            auto ws_rec = agent.db().get_workspace(agent.config().active_workspace_id);
            zwirl::core::Blake3Hash base_id{};
            if (ws_rec && ws_rec.value().has_value()) {
                if (ws_rec.value()->synced_head.has_value()) {
                    base_id = *ws_rec.value()->synced_head;
                } else if (ws_rec.value()->local_head.has_value()) {
                    base_id = *ws_rec.value()->local_head;
                }
            }
            auto pull_res = zwirl::sync::SyncEngine::pull(
                agent, hub, snap_res.value().id, base_id);
            if (!pull_res) {
                std::cerr << "Error: " << pull_res.error().message << "\n";
                return 1;
            }
            std::cout << (pull_res.value().had_conflicts
                              ? "Pulled with conflicts\n"
                              : "Pulled " + snap_res.value().id.prefixed() + "\n");
            return pull_res.value().had_conflicts ? 1 : 0;
        });
    }

    if (*table_set_cmd) {
        auto run_chk = runs.get_run(tset_run);
        if (!run_chk || !run_chk.value().has_value()) {
            std::cerr << "Error: run not found: " << tset_run << "\n";
            return 1;
        }
        zwirl::ml::ResultsTable tbl;
        if (auto r = tbl.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        auto r = tbl.set_manual_cell(tset_run, tset_col, tset_val, zwirl::ml::CellSource::Manual,
                                     tset_note);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Updated " << tset_run << " [" << tset_col << "] = " << tset_val << "\n";
        return 0;
    }

    if (*table_import_cmd) {
        zwirl::ml::ResultsTable tbl;
        if (auto r = tbl.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::ifstream in(timport_file);
        if (!in.is_open()) {
            std::cerr << "Error: cannot open " << timport_file << "\n";
            return 1;
        }
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto r = tbl.import_csv(runs, content);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Imported " << r.value() << " cells\n";
        return 0;
    }

    if (*report_cmd) {
        if (report_format != "html" && report_format != "csv" && report_format != "md" &&
            report_format != "latex") {
            std::cerr << "Error: unknown report format '" << report_format
                      << "' (expected html|csv|md|latex)\n";
            return 1;
        }
        zwirl::ml::ResultsTable tbl;
        if (auto r = tbl.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        auto view_res = tbl.build_table(runs, report_query, report_sort, false);
        if (!view_res) {
            std::cerr << "Error: " << view_res.error().message << "\n";
            return 1;
        }
        if (!report_sort.empty()) {
            const auto& cols = view_res.value().columns;
            if (std::find(cols.begin(), cols.end(), report_sort) == cols.end()) {
                std::cerr << "Error: unknown sort column '" << report_sort << "'\n";
                return 1;
            }
        }
        std::vector<zwirl::ml::SeedStats> seed_stats;
        if (!report_group_by.empty()) {
            seed_stats = tbl.compute_seed_stats(view_res.value().rows, report_group_by, report_seed_metric);
        }
        std::string rendered;
        if (report_format == "csv") {
            rendered = zwirl::ml::ResultsTable::export_csv(view_res.value());
        } else if (report_format == "md") {
            rendered = zwirl::ml::ResultsTable::export_markdown(view_res.value());
        } else if (report_format == "latex") {
            rendered = zwirl::ml::ResultsTable::export_latex(view_res.value());
        } else {
            rendered = zwirl::ml::ResultsTable::export_html_report(
                view_res.value(), "Zwirl ML Experiment Report", seed_stats);
        }
        if (report_out.empty()) {
            std::cout << rendered;
        } else {
            std::ofstream out(report_out, std::ios::trunc);
            out << rendered;
            std::cout << "Wrote report to " << report_out << "\n";
        }
        return 0;
    }

    if (*submit_cmd) {
        zwirl::ml::JobQueue jq;
        if (auto r = jq.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        if (!sub_after.empty()) {
            auto dep = jq.get_job(sub_after);
            if (!dep) {
                std::cerr << "Error: dependency job not found: " << sub_after << "\n";
                return 1;
            }
        }
        if (sub_gpus > 8) {
            std::cerr << "Warning: job requests " << sub_gpus
                      << " GPUs and may remain queued if local pool is smaller.\n";
        }
        zwirl::ml::JobSubmitRequest req;
        req.command_args = sub_cmd_args;
        req.use_shell = sub_shell;
        for (std::size_t i = 0; i < sub_cmd_args.size(); ++i) {
            if (i > 0) req.command += ' ';
            req.command += sub_cmd_args[i];
        }
        req.name = sub_name;
        req.priority = sub_prio;
        req.gpus_required = sub_gpus;
        req.cpus_required = sub_cpus;
        req.memory_mb_required = sub_mem;
        req.after_job_id = sub_after;
        req.every_sec = sub_every;
        req.max_retries = sub_retries;
        auto r = jq.submit(req);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Submitted job " << r.value().job_id << "\n";
        return 0;
    }

    if (*queue_cmd) {
        zwirl::ml::JobQueue jq;
        if (auto r = jq.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        if (queue_run_next) {
            zwirl::ml::ResourcePool pool;
            auto ran = jq.run_next_blocking(agent, runs, pool);
            if (!ran) {
                std::cerr << "Error: " << ran.error().message << "\n";
                return 1;
            }
            if (!ran.value().has_value()) {
                std::cout << "No eligible queued jobs.\n";
                return 0;
            }
            const auto& finished_job = *ran.value();
            std::cout << "Job " << finished_job.job_id << " finished with status "
                      << zwirl::ml::job_status_to_string(finished_job.status) << "\n";
            if (finished_job.status == zwirl::ml::JobStatus::Succeeded) return 0;
            return (finished_job.exit_code != 0) ? finished_job.exit_code : 1;
        }
        auto jobs = jq.list_jobs();
        if (!jobs) return 1;
        for (const auto& j : jobs.value()) {
            std::cout << j.job_id << " [" << zwirl::ml::job_status_to_string(j.status)
                      << "] prio=" << j.priority << " gpus=" << j.gpus_required
                      << " cmd=" << j.command << "\n";
        }
        return 0;
    }

    if (*cancel_cmd) {
        zwirl::ml::JobQueue jq;
        if (auto r = jq.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        auto r = jq.cancel_job(cancel_job_id);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Cancelled job " << cancel_job_id << "\n";
        return 0;
    }

    if (*diagnose_cmd) {
        zwirl::ml::DiagnosticsEngine diag;
        zwirl::ml::AlertManager alerts;
        if (auto r = diag.open(root / ".zwirl"); !r) return 1;
        (void)alerts.open(root / ".zwirl");
        zwirl::ml::DiagnosticConfig cfg;
        cfg.divergence_factor = diag_div;
        auto findings = diag.analyze_and_store(runs, diag_run_id, cfg, &alerts);
        if (!findings) {
            std::cerr << "Error: " << findings.error().message << "\n";
            return 1;
        }
        if (findings.value().empty()) {
            std::cout << "No issues detected for " << diag_run_id << "\n";
        } else {
            for (const auto& f : findings.value()) {
                std::cout << "[" << f.severity << "] " << f.code << ": " << f.message << "\n";
            }
        }
        return 0;
    }

    if (*alert_add_cmd) {
        if (al_sink != "webhook" && al_sink != "slack" && al_sink != "discord" &&
            al_sink != "teams" && al_sink != "smtp" && al_sink != "desktop" &&
            al_sink != "command") {
            std::cerr << "Error: unknown alert sink '" << al_sink << "'\n";
            return 1;
        }
        zwirl::ml::AlertManager alerts;
        if (auto r = alerts.open(root / ".zwirl"); !r) return 1;
        zwirl::ml::AlertRule rule;
        rule.name = al_name;
        rule.condition = al_cond;
        rule.sink = zwirl::ml::alert_sink_from_string(al_sink);
        rule.target_ref = al_target;
        rule.secret_env_var = al_secret_env;
        auto r = alerts.add_rule(rule);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Added alert rule " << r.value().rule_id << "\n";
        return 0;
    }

    if (*alert_list_cmd) {
        zwirl::ml::AlertManager alerts;
        if (auto r = alerts.open(root / ".zwirl"); !r) return 1;
        auto rules = alerts.list_rules();
        auto queue = alerts.list_queue();
        if (rules) {
            for (const auto& r : rules.value()) {
                std::cout << "Rule " << r.rule_id << ": " << r.condition << " -> "
                          << zwirl::ml::alert_sink_to_string(r.sink) << "\n";
            }
        }
        if (queue) {
            for (const auto& e : queue.value()) {
                std::cout << "Event #" << e.id << " [" << e.status << "] run=" << e.run_id << "\n";
            }
        }
        return 0;
    }

    if (*model_reg_cmd) {
        auto run_chk = runs.get_run(mr_run);
        if (!run_chk || !run_chk.value().has_value()) {
            std::cerr << "Error: run not found: " << mr_run << "\n";
            return 1;
        }
        zwirl::ml::ArtifactStore art_store;
        if (auto ar = art_store.open(root / ".zwirl"); !ar) {
            std::cerr << "Error: " << ar.error().message << "\n";
            return 1;
        }
        auto art_res = art_store.get_artifact(mr_art);
        if (!art_res) {
            std::cerr << "Error: artifact not found: " << mr_art << "\n";
            return 1;
        }
        const std::string effective_hash =
            (mr_hash == "b3:00" || mr_hash.empty()) ? art_res.value().content_hash : mr_hash;
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) return 1;
        auto r = reg.register_version(mr_name, mr_run, mr_art, effective_hash, mr_actor, mr_card);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Registered " << r.value().model_name << ":v" << r.value().version << "\n";
        return 0;
    }

    if (*model_fetch_cmd) {
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) return 1;
        auto r = reg.fetch_model(mf_ref);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        zwirl::ml::ArtifactStore art_store;
        if (art_store.open(root / ".zwirl").ok()) {
            auto art_res = art_store.get_artifact(r.value().artifact_ref);
            if (!art_res) {
                std::cerr << "Error: model artifact missing: " << r.value().artifact_ref << "\n";
                return 1;
            }
            for (const auto& f : art_res.value().files) {
                const auto blob = root / ".zwirl" / "artifacts" / "blobs" / f.sha256;
                std::error_code ec;
                if (!std::filesystem::exists(blob, ec) ||
                    std::filesystem::file_size(blob, ec) != f.size_bytes) {
                    std::cerr << "Error: corrupt or missing model blob for " << r.value().artifact_ref
                              << " (" << f.rel_path << ")\n";
                    return 1;
                }
            }
        }
        std::cout << r.value().model_name << ":v" << r.value().version
                  << " stage=" << zwirl::ml::model_stage_to_string(r.value().stage)
                  << " run=" << r.value().run_id << "\n";
        return 0;
    }

    if (*audit_verify_cmd) {
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        auto v = reg.verify_audit_chain();
        if (!v) {
            std::cerr << "Error: " << v.error().message << "\n";
            return 1;
        }
        std::cout << (v.value() ? "Audit chain OK\n" : "Audit chain TAMPERED\n");
        return v.value() ? 0 : 1;
    }

    if (*gc_cmd) {
        auto live_res = agent.db().list_all_snapshots();
        if (!live_res) {
            std::cerr << "Error: " << live_res.error().message << "\n";
            return 1;
        }
        std::set<std::string> keep;
        for (const auto& s : live_res.value()) {
            keep.insert(s.tree.hex());
            auto tb = agent.objects().get_bytes(s.tree);
            if (tb) {
                auto tree = zwirl::core::TreeObject::deserialize(tb.value());
                if (tree) {
                    for (const auto& e : tree.value().entries) {
                        keep.insert(e.hash.hex());
                    }
                }
            }
        }
        std::size_t removed = 0;
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(root / ".zwirl" / "objects", ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string shard = entry.path().parent_path().filename().string();
            const std::string rest = entry.path().filename().string();
            if (shard.size() == 2 && rest.size() == 62) {
                const std::string hex = shard + rest;
                if (keep.find(hex) == keep.end()) {
                    if (std::filesystem::remove(entry.path(), ec)) ++removed;
                }
            }
        }
        std::cout << "Garbage collected " << removed << " unreferenced objects\n";
        return 0;
    }

    if (*model_promote_cmd) {
        if (mp_stage != "staging" && mp_stage != "production" && mp_stage != "archived") {
            std::cerr << "Error: invalid stage '" << mp_stage
                      << "' (expected staging|production|archived)\n";
            return 1;
        }
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) return 1;
        auto r = reg.request_promotion(mp_name, mp_ver,
                                       zwirl::ml::model_stage_from_string(mp_stage),
                                       mp_actor, mp_reason);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Created promotion request " << r.value().request_id << "\n";
        return 0;
    }

    if (*model_role_cmd) {
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) return 1;
        auto r = reg.set_user_role(mrole_user, mrole_role, mrole_actor);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Assigned role '" << mrole_role << "' to '" << mrole_user << "'\n";
        return 0;
    }

    if (*model_approve_cmd) {
        zwirl::ml::ModelRegistry reg;
        if (auto r = reg.open(root / ".zwirl"); !r) return 1;
        auto r = reg.approve_promotion(ma_req, ma_actor, ma_role, true);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Approved " << r.value().request_id << "\n";
        return 0;
    }

    if (*sweep_create_cmd) {
        zwirl::ml::SweepController sw;
        if (auto r = sw.open(root / ".zwirl"); !r) return 1;
        std::vector<zwirl::ml::SweepParamSpec> space;
        try {
            auto arr = nlohmann::json::parse(sw_space_json);
            if (!arr.is_array()) {
                std::cerr << "Error: --space must be a JSON array\n";
                return 1;
            }
            for (const auto& item : arr) {
                zwirl::ml::SweepParamSpec p;
                p.name = item.value("name", "");
                p.type = item.value("type", "float");
                p.low = item.value("low", 0.0);
                p.high = item.value("high", 1.0);
                if (item.contains("choices")) {
                    p.choices = item["choices"].get<std::vector<std::string>>();
                }
                space.push_back(std::move(p));
            }
        } catch (const std::exception& e) {
            std::cerr << "Error: invalid --space JSON: " << e.what() << "\n";
            return 1;
        }
        auto r = sw.create_sweep(sw_id, sw_metric, sw_dir, space, sw_max);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Sweep '" << sw_id << "' ready (max_trials=" << sw_max << ")\n";
        return 0;
    }

    if (*sweep_next_cmd) {
        zwirl::ml::SweepController sw;
        if (auto r = sw.open(root / ".zwirl"); !r) return 1;
        auto r = sw.next_trial(swn_id);
        if (!r) return 1;
        if (!r.value().has_value()) {
            std::cout << "Sweep '" << swn_id << "' completed all trials\n";
        } else {
            std::cout << "Trial #" << r.value()->trial_index << ": " << r.value()->params_json << "\n";
        }
        return 0;
    }

    if (*sweep_report_cmd) {
        zwirl::ml::SweepController sw;
        if (auto r = sw.open(root / ".zwirl"); !r) return 1;
        if (swr_step >= 0) {
            auto r = sw.report_intermediate(
                swr_id, swr_trial, static_cast<std::uint64_t>(swr_step), swr_val);
            if (!r) {
                std::cerr << "Error: " << r.error().message << "\n";
                return 1;
            }
            std::cout << (r.value() ? "PRUNE\n" : "CONTINUE\n");
            return 0;
        }
        auto r = sw.complete_trial(swr_id, swr_trial, swr_val);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        std::cout << "Recorded trial #" << swr_trial << " = " << swr_val << "\n";
        return 0;
    }

    if (*sweep_best_cmd) {
        zwirl::ml::SweepController sw;
        if (auto r = sw.open(root / ".zwirl"); !r) return 1;
        auto r = sw.best_trial(swb_id);
        if (!r) {
            std::cerr << "Error: " << r.error().message << "\n";
            return 1;
        }
        if (!r.value().has_value()) {
            std::cout << "No completed trials in sweep '" << swb_id << "'\n";
            return 0;
        }
        std::cout << "Best trial #" << r.value()->trial_index
                  << " value=" << r.value()->objective_value
                  << " params=" << r.value()->params_json << "\n";
        return 0;
    }

    return 0;
}
