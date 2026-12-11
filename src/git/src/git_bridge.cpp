#include "zwirl/git/git_bridge.hpp"

#include "zwirl/core/snapshot.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace zwirl::git {

namespace {

core::Result<std::string> run_git(const std::filesystem::path& repo_dir, std::string_view args) {
    const std::string cmd = "git -C \"" + repo_dir.string() + "\" " + std::string(args) + " 2>&1";
#ifdef _WIN32
    std::FILE* pipe = _popen(cmd.c_str(), "r");
#else
    std::FILE* pipe = ::popen(cmd.c_str(), "r");
#endif
    if (pipe == nullptr) {
        return core::make_error(core::ErrorCode::IoError, "Failed to invoke git");
    }

    std::string output;
    std::array<char, 512> buf{};
    while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
        output += buf.data();
    }

#ifdef _WIN32
    const int rc = _pclose(pipe);
#else
    const int rc = ::pclose(pipe);
#endif
    if (rc != 0) {
        return core::make_error(core::ErrorCode::InternalError,
                                "git failed (" + std::to_string(rc) + "): " + output);
    }
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
    }
    return output;
}

}  // namespace

core::Result<GitExportResult> GitBridge::export_snapshot(
    agent::WorkspaceAgent& agent,
    const core::Blake3Hash& snapshot_id,
    const std::filesystem::path& git_repo_dir,
    std::string_view message) {
    auto snap_res = agent.db().get_snapshot(snapshot_id);
    if (!snap_res || !snap_res.value().has_value()) {
        return core::make_error(core::ErrorCode::NotFound, "Snapshot not found for Git export");
    }
    const auto& snap = *snap_res.value();

    auto tb = agent.objects().get_bytes(snap.tree);
    if (!tb) return tb.error();
    auto tree_res = core::TreeObject::deserialize(tb.value());
    if (!tree_res) return tree_res.error();

    std::error_code ec;
    std::filesystem::create_directories(git_repo_dir, ec);
    if (!std::filesystem::exists(git_repo_dir / ".git", ec)) {
        auto init_r = run_git(git_repo_dir, "init");
        if (!init_r) return init_r.error();
        (void)run_git(git_repo_dir, "config user.name \"Zwirl\"");
        (void)run_git(git_repo_dir, "config user.email \"zwirl@local\"");
    }

    for (const auto& entry : tree_res.value().entries) {
        auto fb = agent.objects().get_bytes(entry.hash);
        if (!fb) return fb.error();
        const auto dst = git_repo_dir / std::filesystem::path(entry.path);
        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!fb.value().empty()) {
            out.write(reinterpret_cast<const char*>(fb.value().data()),
                      static_cast<std::streamsize>(fb.value().size()));
        }
    }

    auto add_r = run_git(git_repo_dir, "add -A");
    if (!add_r) return add_r.error();

    const std::string full_msg = std::string(message) + "\n\nZwirl-Change-Id: " +
                                 snap.change_id.to_string();
    const auto msg_file = git_repo_dir / ".git" / "ZWIRL_COMMIT_MSG";
    {
        std::ofstream m_out(msg_file, std::ios::binary | std::ios::trunc);
        m_out << full_msg;
    }

    auto commit_r = run_git(git_repo_dir, "commit --allow-empty -F \"" + msg_file.string() + "\"");
    if (!commit_r) return commit_r.error();

    auto oid_r = run_git(git_repo_dir, "rev-parse HEAD");
    if (!oid_r) return oid_r.error();

    return GitExportResult{oid_r.value(), snap.change_id};
}

core::Result<GitImportResult> GitBridge::import_head(
    agent::WorkspaceAgent& agent, const std::filesystem::path& git_repo_dir) {
    auto msg_r = run_git(git_repo_dir, "log -1 --pretty=%B");
    if (!msg_r) return msg_r.error();

    std::optional<core::UuidV7> change_id;
    std::istringstream iss(msg_r.value());
    std::string line;
    std::string summary;
    while (std::getline(iss, line)) {
        if (summary.empty() && !line.empty()) summary = line;
        constexpr std::string_view kTrailer = "Zwirl-Change-Id:";
        if (line.starts_with(kTrailer)) {
            std::string val = line.substr(kTrailer.size());
            while (!val.empty() && val.front() == ' ') val.erase(val.begin());
            auto parsed = core::UuidV7::parse(val);
            if (parsed) change_id = parsed.value();
        }
    }

    auto snap_r = agent.save(summary.empty() ? "Imported from Git" : summary);
    if (!snap_r) return snap_r.error();

    return GitImportResult{snap_r.value(), change_id};
}

}  // namespace zwirl::git
