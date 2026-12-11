#include "zwirl/git/git_host.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdio>

namespace zwirl::git {

namespace {

core::Result<std::string> run_git_cmd(
    const std::filesystem::path& repo_dir, std::string_view args) {
    const std::string cmd =
        repo_dir.empty()
            ? ("git " + std::string(args) + " 2>&1")
            : ("git -C \"" + repo_dir.string() + "\" " + std::string(args) + " 2>&1");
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

std::string build_auth_url(const GitRemoteConfig& cfg) {
    if (cfg.token.empty() || !cfg.remote_url.starts_with("https://")) {
        return cfg.remote_url;
    }
    const std::string rest = cfg.remote_url.substr(8);
    if (cfg.provider == GitProvider::GitLab) {
        return "https://oauth2:" + cfg.token + "@" + rest;
    }
    return "https://x-access-token:" + cfg.token + "@" + rest;
}

}  // namespace

GitProvider GitHostAdapter::detect_provider(std::string_view remote_url) noexcept {
    if (remote_url.find("github.com") != std::string_view::npos) {
        return GitProvider::GitHub;
    }
    if (remote_url.find("gitlab.com") != std::string_view::npos) {
        return GitProvider::GitLab;
    }
    if (remote_url.find("codeberg.org") != std::string_view::npos) {
        return GitProvider::Codeberg;
    }
    return GitProvider::GenericGit;
}

std::string_view GitHostAdapter::provider_name(GitProvider p) noexcept {
    switch (p) {
        case GitProvider::GitHub: return "github";
        case GitProvider::GitLab: return "gitlab";
        case GitProvider::Codeberg: return "codeberg";
        case GitProvider::GenericGit: return "git";
    }
    return "git";
}

std::string GitHostAdapter::api_base_url(GitProvider p) {
    switch (p) {
        case GitProvider::GitHub: return "https://api.github.com";
        case GitProvider::GitLab: return "https://gitlab.com/api/v4";
        case GitProvider::Codeberg: return "https://codeberg.org/api/v1";
        case GitProvider::GenericGit: return "";
    }
    return "";
}

GitPullRequestSpec GitHostAdapter::build_pull_request_spec(
    GitProvider provider,
    std::string_view owner,
    std::string_view repo,
    std::string_view head_branch,
    std::string_view base_branch,
    std::string_view title,
    std::string_view body) {
    if (provider == GitProvider::GitLab) {
        return GitPullRequestSpec{
            api_base_url(provider) + "/projects/" + std::string(owner) + "%2F" +
                std::string(repo) + "/merge_requests",
            nlohmann::json{
                {"source_branch", head_branch},
                {"target_branch", base_branch},
                {"title", title},
                {"description", body},
            }
                .dump(),
        };
    }

    // GitHub and Codeberg (Forgejo/Gitea v1 API) share the same PR endpoint shape
    return GitPullRequestSpec{
        api_base_url(provider) + "/repos/" + std::string(owner) + "/" + std::string(repo) +
            "/pulls",
        nlohmann::json{
            {"title", title},
            {"head", head_branch},
            {"base", base_branch},
            {"body", body},
        }
            .dump(),
    };
}

core::Result<GitPushResult> GitHostAdapter::push_snapshot(
    agent::WorkspaceAgent& agent,
    const core::Blake3Hash& snapshot_id,
    const std::filesystem::path& git_mirror_dir,
    const GitRemoteConfig& cfg,
    std::string_view message) {
    auto exp = GitBridge::export_snapshot(agent, snapshot_id, git_mirror_dir, message);
    if (!exp) return exp.error();

    const std::string auth_url = build_auth_url(cfg);
    if (!run_git_cmd(git_mirror_dir, "remote get-url origin").ok()) {
        auto add_r = run_git_cmd(git_mirror_dir, "remote add origin \"" + auth_url + "\"");
        if (!add_r) return add_r.error();
    } else {
        auto set_r = run_git_cmd(git_mirror_dir, "remote set-url origin \"" + auth_url + "\"");
        if (!set_r) return set_r.error();
    }

    // Fetch remote branch first to detect external pushes (never force-push over them)
    auto fetch_r = run_git_cmd(git_mirror_dir, "fetch origin " + cfg.branch);
    if (fetch_r.ok()) {
        // Check if origin/<branch> is an ancestor of HEAD; if not, remote has external commits
        auto anc = run_git_cmd(
            git_mirror_dir, "merge-base --is-ancestor origin/" + cfg.branch + " HEAD");
        if (!anc.ok()) {
            return GitPushResult{exp.value().commit_oid, true};
        }
    }

    auto push_r = run_git_cmd(git_mirror_dir, "push -u origin HEAD:" + cfg.branch);
    if (!push_r) return push_r.error();

    return GitPushResult{exp.value().commit_oid, false};
}

core::Result<GitImportResult> GitHostAdapter::fetch_and_import(
    agent::WorkspaceAgent& agent,
    const std::filesystem::path& git_mirror_dir,
    const GitRemoteConfig& cfg) {
    std::error_code ec;
    const std::string auth_url = build_auth_url(cfg);

    if (!std::filesystem::exists(git_mirror_dir / ".git", ec)) {
        std::filesystem::create_directories(git_mirror_dir, ec);
        auto clone_r = run_git_cmd(
            {}, "clone -b " + cfg.branch + " \"" + auth_url + "\" \"" +
                    git_mirror_dir.string() + "\"");
        if (!clone_r) return clone_r.error();
    } else {
        auto set_r = run_git_cmd(git_mirror_dir, "remote set-url origin \"" + auth_url + "\"");
        if (!set_r) return set_r.error();
        auto fetch_r = run_git_cmd(git_mirror_dir, "fetch origin " + cfg.branch);
        if (!fetch_r) return fetch_r.error();
        auto co_r = run_git_cmd(git_mirror_dir, "checkout -B " + cfg.branch + " origin/" + cfg.branch);
        if (!co_r) return co_r.error();
    }

    // Sync files from git_mirror_dir (excluding .git) into agent working tree
    const auto& ws_root = agent.project_root();
    for (const auto& entry : std::filesystem::recursive_directory_iterator(git_mirror_dir, ec)) {
        const auto rel = std::filesystem::relative(entry.path(), git_mirror_dir, ec);
        if (ec || rel.empty()) continue;
        const std::string rel_s = rel.generic_string();
        if (rel_s == ".git" || rel_s.starts_with(".git/")) continue;
        if (entry.is_directory(ec)) continue;
        const auto dst = ws_root / rel;
        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        std::filesystem::copy_file(
            entry.path(), dst, std::filesystem::copy_options::overwrite_existing, ec);
    }

    return GitBridge::import_head(agent, git_mirror_dir);
}

}  // namespace zwirl::git
