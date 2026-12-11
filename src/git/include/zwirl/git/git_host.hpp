#pragma once

#include "zwirl/agent/workspace_agent.hpp"
#include "zwirl/core/error.hpp"
#include "zwirl/git/git_bridge.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace zwirl::git {

enum class GitProvider {
    GitHub,
    GitLab,
    Codeberg,
    GenericGit
};

struct GitRemoteConfig {
    GitProvider provider{GitProvider::GenericGit};
    std::string remote_url;
    std::string branch{"main"};
    std::string token;  // Optional personal access token (never logged)
};

struct GitPushResult {
    std::string commit_oid;
    bool external_push_detected{false};
};

struct GitPullRequestSpec {
    std::string api_url;
    std::string payload_json;
};

/// Unified Git host adapter supporting GitHub, GitLab, Codeberg, and generic Git remotes
/// per Zwirl design Section 15 ("Providers: GitHub first, others through the same adapter").
class GitHostAdapter {
public:
    [[nodiscard]] static GitProvider detect_provider(std::string_view remote_url) noexcept;
    [[nodiscard]] static std::string_view provider_name(GitProvider p) noexcept;
    [[nodiscard]] static std::string api_base_url(GitProvider p);

    /// Builds provider-specific PR/MR REST endpoint and JSON payload.
    [[nodiscard]] static GitPullRequestSpec build_pull_request_spec(
        GitProvider provider,
        std::string_view owner,
        std::string_view repo,
        std::string_view head_branch,
        std::string_view base_branch,
        std::string_view title,
        std::string_view body);

    /// Exports `snapshot_id` into `git_mirror_dir` and pushes to `cfg.remote_url`.
    /// Never force-pushes over external commits: if the remote has diverged, sets
    /// `external_push_detected = true` and returns without overwriting remote history.
    [[nodiscard]] static core::Result<GitPushResult> push_snapshot(
        agent::WorkspaceAgent& agent,
        const core::Blake3Hash& snapshot_id,
        const std::filesystem::path& git_mirror_dir,
        const GitRemoteConfig& cfg,
        std::string_view message);

    /// Fetches `cfg.branch` from `cfg.remote_url` into `git_mirror_dir` and imports HEAD
    /// into Zwirl (preserving `Zwirl-Change-Id` trailers).
    [[nodiscard]] static core::Result<GitImportResult> fetch_and_import(
        agent::WorkspaceAgent& agent,
        const std::filesystem::path& git_mirror_dir,
        const GitRemoteConfig& cfg);
};

}  // namespace zwirl::git
