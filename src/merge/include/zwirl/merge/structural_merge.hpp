#pragma once

#include "zwirl/core/error.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace zwirl::merge {

enum class LanguageId {
    Unknown,
    Json,
    Java,
    TypeScript,
    Python
};

enum class StructuralMergeMode {
    Off,
    SuggestOnly,
    Automatic
};

struct StructuralMergeConfig {
    StructuralMergeMode mode{StructuralMergeMode::SuggestOnly};
    std::size_t max_file_bytes{1024 * 1024};  // 1 MB default
    std::chrono::milliseconds timeout{500};   // 500 ms default
};

/// Language profile declaring order-independent containers and duplicate signature rules.
struct LanguageProfile {
    LanguageId id{LanguageId::Unknown};
    std::string name;
    std::set<std::string> order_independent_containers;
    std::set<std::string> ordered_member_exceptions;  // e.g. Java fields/initializers

    [[nodiscard]] static const LanguageProfile& for_language(LanguageId id);
    [[nodiscard]] static LanguageId detect_from_path(std::string_view path) noexcept;
};

/// Concrete Syntax Tree node used by the GumTree + 3DM structural merger.
struct CstNode {
    std::uint32_t id{0};
    std::string kind;
    std::string text;          // Full original slice (for leaves and unchanged subtrees)
    std::string signature;     // Uniqueness key for duplicate detection (e.g. JSON key, Java method sig)
    std::uint64_t hash{0};     // Structural subtree hash
    bool is_leaf{false};
    bool is_order_independent{false};
    std::vector<CstNode> children;
    std::vector<std::string> gaps;  // Source slices before/between/after named children
};

struct StructuralMergeResult {
    bool resolved{false};
    bool auto_resolved{false};
    bool fell_back{false};
    std::string fallback_reason;
    std::string merged_text;
    std::chrono::microseconds elapsed{0};
};

/// Structural merger implementing GumTree matching + 3DM fact combination +
/// formatting-preserving printing + round-trip parse verification.
class StructuralMerger {
public:
    /// Parses `source` into a CstNode tree for `lang`. Returns Error if syntax errors exist.
    [[nodiscard]] static core::Result<CstNode> parse(
        LanguageId lang, std::string_view source);

    /// Attempts a 3-way structural merge for `lang`.
    /// Falls back cleanly (`resolved = false, fell_back = true`) on parse errors,
    /// files > max_file_bytes, timeout, duplicate signature conflicts, or step-8 verification failure.
    [[nodiscard]] static StructuralMergeResult merge(
        LanguageId lang,
        std::string_view base,
        std::string_view ours,
        std::string_view theirs,
        const StructuralMergeConfig& config = {});
};

}  // namespace zwirl::merge
