#include "zwirl/capture/secret_scan.hpp"

#include <regex>
#include <string>

namespace zwirl::capture {

std::vector<SecretFinding> SecretScanner::scan(std::string_view content) {
    struct Pattern {
        const char* name;
        std::regex re;
    };

    static const std::vector<Pattern> kPatterns = {
        {"private_key", std::regex(R"(-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----)")},
        {"aws_access_key", std::regex(R"(\bAKIA[0-9A-Z]{16}\b)")},
        {"github_token", std::regex(R"(\bgh[pousr]_[A-Za-z0-9_]{36,}\b)")},
        {"slack_token", std::regex(R"(\bxox[baprs]-[0-9A-Za-z-]{10,}\b)")},
        {"generic_secret",
         std::regex(R"(\b(api_key|secret_key|password|token)\s*[:=]\s*["'][A-Za-z0-9/+=_-]{16,}["'])",
                    std::regex_constants::icase)},
    };

    std::vector<SecretFinding> findings;
    std::size_t line_no = 1;
    std::size_t start = 0;

    while (start < content.size()) {
        const std::size_t nl = content.find('\n', start);
        const std::string_view line = (nl == std::string_view::npos)
                                          ? content.substr(start)
                                          : content.substr(start, nl - start);
        const std::string line_str(line);
        for (const auto& p : kPatterns) {
            std::smatch m;
            if (std::regex_search(line_str, m, p.re)) {
                std::string match_s = m.str(0);
                std::string preview = match_s.size() > 8
                                          ? match_s.substr(0, 4) + "..." +
                                                match_s.substr(match_s.size() - 4)
                                          : "****";
                findings.push_back(SecretFinding{p.name, line_no, std::move(preview)});
            }
        }
        if (nl == std::string_view::npos) break;
        start = nl + 1;
        ++line_no;
    }

    return findings;
}

}  // namespace zwirl::capture
