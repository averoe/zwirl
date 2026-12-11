#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::capture {

/// Evaluates Zwirl ignore rules with precedence:
/// 1. Built-in defaults (.zwirl/, node_modules/, dist/, build/, *.log, .env*, private keys)
/// 2. User global ignore file
/// 3. Project `.zwirlignore`
/// 4. Organisation policy (highest precedence, cannot be un-ignored)
class IgnoreRules {
public:
    IgnoreRules();

    /// Loads patterns from a `.zwirlignore`-format file.
    void add_file(const std::filesystem::path& path, bool locked = false);

    /// Adds a single pattern line (supports `#` comments, `!` negation, trailing `/` for dirs, `*` and `**`).
    void add_pattern(std::string_view line, bool locked = false);

    /// Returns true if `rel_path` (normalized forward-slash, relative to project root) should be ignored.
    [[nodiscard]] bool is_ignored(std::string_view rel_path, bool is_dir = false) const;

private:
    struct Rule {
        std::string pattern;
        bool dir_only{false};
        bool negated{false};
        bool anchored{false};
        bool locked{false};
    };

    std::vector<Rule> rules_;
};

/// Normalizes a path relative to `root` using forward slashes.
/// Returns empty string if `target` escapes `root`.
[[nodiscard]] std::string normalize_relative_path(
    const std::filesystem::path& root, const std::filesystem::path& target);

}  // namespace zwirl::capture
