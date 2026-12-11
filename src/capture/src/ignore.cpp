#include "zwirl/capture/ignore.hpp"

#include <algorithm>
#include <fstream>
#include <string>

namespace zwirl::capture {

namespace {

bool glob_match(std::string_view pattern, std::string_view text) {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;

    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star_p = p++;
            star_t = t;
        } else if (star_p != std::string_view::npos) {
            p = star_p + 1;
            t = ++star_t;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

std::string_view trim(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

}  // namespace

IgnoreRules::IgnoreRules() {
    // `.zwirl/` is always locked-ignored
    add_pattern(".zwirl/", true);
    add_pattern(".git/", false);
    add_pattern("node_modules/", false);
    add_pattern("dist/", false);
    add_pattern("build/", false);
    add_pattern(".cache/", false);
    add_pattern("coverage/", false);
    add_pattern("*.log", false);
    add_pattern(".env", false);
    add_pattern(".env.*", false);
    add_pattern("*.pem", false);
    add_pattern("*.key", false);
    add_pattern("id_rsa*", false);
    add_pattern("id_ed25519*", false);
}

void IgnoreRules::add_file(const std::filesystem::path& path, bool locked) {
    std::ifstream in(path);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        add_pattern(line, locked);
    }
}

void IgnoreRules::add_pattern(std::string_view line, bool locked) {
    line = trim(line);
    if (line.empty() || line.front() == '#') {
        return;
    }

    Rule rule;
    rule.locked = locked;
    if (line.front() == '!') {
        rule.negated = true;
        line.remove_prefix(1);
    }
    if (line.empty()) return;

    if (line.back() == '/') {
        rule.dir_only = true;
        line.remove_suffix(1);
    }
    if (line.empty()) return;

    if (line.front() == '/') {
        rule.anchored = true;
        line.remove_prefix(1);
    } else if (line.find('/') != std::string_view::npos) {
        rule.anchored = true;
    }

    rule.pattern = std::string(line);
    rules_.push_back(std::move(rule));
}

bool IgnoreRules::is_ignored(std::string_view rel_path, bool is_dir) const {
    while (rel_path.starts_with('/')) {
        rel_path.remove_prefix(1);
    }
    if (rel_path.empty()) return false;

    // Check every path prefix (e.g. `node_modules` in `node_modules/a.js`)
    // so directory ignores apply to all descendants.
    bool ignored = false;
    bool locked_ignored = false;

    for (const auto& rule : rules_) {
        if (rule.negated && locked_ignored) {
            continue;
        }

        bool matched = false;
        if (rule.anchored) {
            if (rule.dir_only) {
                matched = (is_dir && glob_match(rule.pattern, rel_path)) ||
                          (rel_path.size() > rule.pattern.size() &&
                           rel_path[rule.pattern.size()] == '/' &&
                           glob_match(rule.pattern, rel_path.substr(0, rule.pattern.size())));
            } else {
                matched = glob_match(rule.pattern, rel_path);
            }
        } else {
            // Match against basename or any directory segment
            std::size_t start = 0;
            while (start <= rel_path.size()) {
                const std::size_t slash = rel_path.find('/', start);
                const bool seg_is_dir = (slash != std::string_view::npos) || is_dir;
                const std::string_view seg = (slash == std::string_view::npos)
                                                 ? rel_path.substr(start)
                                                 : rel_path.substr(start, slash - start);

                if ((!rule.dir_only || seg_is_dir) && glob_match(rule.pattern, seg)) {
                    matched = true;
                    break;
                }
                if (slash == std::string_view::npos) break;
                start = slash + 1;
            }
        }

        if (matched) {
            ignored = !rule.negated;
            if (rule.locked && ignored) {
                locked_ignored = true;
            }
        }
    }

    return ignored;
}

std::string normalize_relative_path(
    const std::filesystem::path& root, const std::filesystem::path& target) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty()) {
        return {};
    }
    std::string s = rel.generic_string();
    if (s == "." || s == ".." || s.starts_with("../")) {
        return {};
    }
    return s;
}

}  // namespace zwirl::capture
