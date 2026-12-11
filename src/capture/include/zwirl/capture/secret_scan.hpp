#pragma once

#include "zwirl/core/error.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace zwirl::capture {

struct SecretFinding {
    std::string rule_name;
    std::size_t line{0};
    std::string redacted_preview;
};

/// Scans text content for accidental secrets (private keys, cloud/VCS tokens).
class SecretScanner {
public:
    [[nodiscard]] static std::vector<SecretFinding> scan(std::string_view content);
};

}  // namespace zwirl::capture
