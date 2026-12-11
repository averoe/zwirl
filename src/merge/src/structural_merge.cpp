#include "zwirl/merge/structural_merge.hpp"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

extern "C" {
const TSLanguage* tree_sitter_json(void);
const TSLanguage* tree_sitter_java(void);
const TSLanguage* tree_sitter_typescript(void);
const TSLanguage* tree_sitter_python(void);
}

namespace zwirl::merge {

namespace {

struct TsParserGuard {
    TSParser* parser{nullptr};
    TsParserGuard() : parser(ts_parser_new()) {}
    ~TsParserGuard() {
        if (parser != nullptr) ts_parser_delete(parser);
    }
    TsParserGuard(const TsParserGuard&) = delete;
    TsParserGuard& operator=(const TsParserGuard&) = delete;
};

struct TsTreeGuard {
    TSTree* tree{nullptr};
    explicit TsTreeGuard(TSTree* t) : tree(t) {}
    ~TsTreeGuard() {
        if (tree != nullptr) ts_tree_delete(tree);
    }
    TsTreeGuard(const TsTreeGuard&) = delete;
    TsTreeGuard& operator=(const TsTreeGuard&) = delete;
};

std::uint64_t fnv1a_64(std::string_view sv, std::uint64_t seed = 14695981039346656037ULL) {
    std::uint64_t h = seed;
    for (char c : sv) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

std::uint64_t hash_combine(std::uint64_t a, std::uint64_t b) {
    return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
}

std::string normalize_ws(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    bool in_ws = false;
    for (char c : sv) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!in_ws && !out.empty()) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(c);
            in_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string extract_signature(LanguageId lang, TSNode node, std::string_view src) {
    const std::string_view kind(ts_node_type(node));

    if (lang == LanguageId::Json) {
        if (kind == "pair") {
            TSNode key_node = ts_node_child_by_field_name(node, "key", 3);
            if (!ts_node_is_null(key_node)) {
                const uint32_t s = ts_node_start_byte(key_node);
                const uint32_t e = ts_node_end_byte(key_node);
                return "json_key:" + std::string(src.substr(s, e - s));
            }
        }
        return {};
    }

    if (lang == LanguageId::Java) {
        if (kind == "import_declaration") {
            const uint32_t s = ts_node_start_byte(node);
            const uint32_t e = ts_node_end_byte(node);
            return "java_import:" + normalize_ws(src.substr(s, e - s));
        }
        if (kind == "method_declaration" || kind == "constructor_declaration") {
            TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
            TSNode params_node = ts_node_child_by_field_name(node, "parameters", 10);
            std::string sig = std::string(kind) + ":";
            if (!ts_node_is_null(name_node)) {
                sig += src.substr(ts_node_start_byte(name_node),
                                  ts_node_end_byte(name_node) - ts_node_start_byte(name_node));
            }
            if (!ts_node_is_null(params_node)) {
                sig += normalize_ws(
                    src.substr(ts_node_start_byte(params_node),
                               ts_node_end_byte(params_node) - ts_node_start_byte(params_node)));
            }
            return sig;
        }
        if (kind == "class_declaration" || kind == "interface_declaration" ||
            kind == "enum_declaration") {
            TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(name_node)) {
                return std::string(kind) + ":" +
                       std::string(src.substr(
                           ts_node_start_byte(name_node),
                           ts_node_end_byte(name_node) - ts_node_start_byte(name_node)));
            }
        }
    }

    if (lang == LanguageId::TypeScript) {
        if (kind == "import_specifier") {
            const uint32_t s = ts_node_start_byte(node);
            const uint32_t e = ts_node_end_byte(node);
            return "ts_import:" + normalize_ws(src.substr(s, e - s));
        }
        if (kind == "property_signature" || kind == "method_signature") {
            TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(name_node)) {
                return "ts_member:" +
                       std::string(src.substr(
                           ts_node_start_byte(name_node),
                           ts_node_end_byte(name_node) - ts_node_start_byte(name_node)));
            }
        }
    }

    if (lang == LanguageId::Python) {
        if (kind == "dotted_name" || kind == "aliased_import") {
            const uint32_t s = ts_node_start_byte(node);
            const uint32_t e = ts_node_end_byte(node);
            return "py_import:" + normalize_ws(src.substr(s, e - s));
        }
    }

    return {};
}

CstNode build_cst(LanguageId lang,
                  const LanguageProfile& profile,
                  TSNode node,
                  std::string_view src,
                  std::uint32_t& next_id) {
    CstNode out;
    out.id = next_id++;
    out.kind = ts_node_type(node);
    const uint32_t start = ts_node_start_byte(node);
    const uint32_t end = ts_node_end_byte(node);
    out.text = std::string(src.substr(start, end - start));
    out.signature = extract_signature(lang, node, src);
    out.is_order_independent = profile.order_independent_containers.contains(out.kind);

    const uint32_t named_count = ts_node_named_child_count(node);
    if (named_count == 0) {
        out.is_leaf = true;
        out.hash = hash_combine(fnv1a_64(out.kind), fnv1a_64(out.text));
        return out;
    }

    out.children.reserve(named_count);
    out.gaps.reserve(named_count + 1);
    std::uint64_t h = fnv1a_64(out.kind);
    uint32_t cursor = start;
    for (uint32_t i = 0; i < named_count; ++i) {
        TSNode child = ts_node_named_child(node, i);
        const uint32_t c_start = ts_node_start_byte(child);
        const uint32_t c_end = ts_node_end_byte(child);
        out.gaps.emplace_back(src.substr(cursor, c_start - cursor));
        CstNode c = build_cst(lang, profile, child, src, next_id);
        h = hash_combine(h, c.hash);
        out.children.push_back(std::move(c));
        cursor = c_end;
    }
    out.gaps.emplace_back(src.substr(cursor, end - cursor));
    out.hash = h;
    return out;
}

// GumTree matching: maps node id in `a` -> node id in `b`
struct TreeMapping {
    std::unordered_map<std::uint32_t, std::uint32_t> a_to_b;
    std::unordered_map<std::uint32_t, std::uint32_t> b_to_a;

    void link(std::uint32_t a_id, std::uint32_t b_id) {
        a_to_b[a_id] = b_id;
        b_to_a[b_id] = a_id;
    }
};

void collect_subtree_ids(const CstNode& n, std::vector<const CstNode*>& out) {
    out.push_back(&n);
    for (const auto& c : n.children) {
        collect_subtree_ids(c, out);
    }
}

void link_subtree_recursive(const CstNode& a, const CstNode& b, TreeMapping& map) {
    map.link(a.id, b.id);
    if (a.children.size() == b.children.size()) {
        for (std::size_t i = 0; i < a.children.size(); ++i) {
            if (a.children[i].hash == b.children[i].hash) {
                link_subtree_recursive(a.children[i], b.children[i], map);
            }
        }
    }
}

void collect_leaf_hashes(const CstNode& n, std::vector<std::uint64_t>& out) {
    if (n.is_leaf) {
        out.push_back(n.hash);
        return;
    }
    for (const auto& c : n.children) {
        collect_leaf_hashes(c, out);
    }
}

double leaf_dice_similarity(const CstNode& a, const CstNode& b) {
    std::vector<std::uint64_t> la;
    std::vector<std::uint64_t> lb;
    collect_leaf_hashes(a, la);
    collect_leaf_hashes(b, lb);
    if (la.empty() && lb.empty()) return 1.0;
    if (la.empty() || lb.empty()) return 0.0;
    std::sort(la.begin(), la.end());
    std::sort(lb.begin(), lb.end());
    std::size_t common = 0;
    std::size_t ia = 0;
    std::size_t ib = 0;
    while (ia < la.size() && ib < lb.size()) {
        if (la[ia] == lb[ib]) {
            ++common;
            ++ia;
            ++ib;
        } else if (la[ia] < lb[ib]) {
            ++ia;
        } else {
            ++ib;
        }
    }
    return (2.0 * static_cast<double>(common)) / static_cast<double>(la.size() + lb.size());
}

TreeMapping gumtree_match(const CstNode& a, const CstNode& b) {
    TreeMapping map;
    map.link(a.id, b.id);  // Roots always match

    // Phase 1: Top-down exact subtree match by hash (largest subtrees first)
    std::vector<const CstNode*> nodes_a;
    std::vector<const CstNode*> nodes_b;
    collect_subtree_ids(a, nodes_a);
    collect_subtree_ids(b, nodes_b);

    std::unordered_map<std::uint64_t, std::vector<const CstNode*>> b_by_hash;
    for (const auto* nb : nodes_b) {
        b_by_hash[nb->hash].push_back(nb);
    }

    // Sort nodes_a by subtree text length descending (largest first)
    std::sort(nodes_a.begin(), nodes_a.end(), [](const CstNode* x, const CstNode* y) {
        return x->text.size() > y->text.size();
    });

    for (const auto* na : nodes_a) {
        if (map.a_to_b.contains(na->id)) continue;
        auto it = b_by_hash.find(na->hash);
        if (it == b_by_hash.end()) continue;
        for (const auto* nb : it->second) {
            if (!map.b_to_a.contains(nb->id) && na->kind == nb->kind) {
                link_subtree_recursive(*na, *nb, map);
                break;
            }
        }
    }

    // Phase 2: Bottom-up similarity match for unmatched internal nodes of same kind/signature
    for (const auto* na : nodes_a) {
        if (map.a_to_b.contains(na->id) || na->is_leaf) continue;
        const CstNode* best = nullptr;
        double best_sim = 0.5;
        for (const auto* nb : nodes_b) {
            if (map.b_to_a.contains(nb->id) || nb->is_leaf || nb->kind != na->kind) continue;
            if (!na->signature.empty() && na->signature == nb->signature) {
                best = nb;
                break;
            }
            const double sim = leaf_dice_similarity(*na, *nb);
            if (sim >= best_sim) {
                best_sim = sim;
                best = nb;
            }
        }
        if (best != nullptr) {
            map.link(na->id, best->id);
        }
    }

    return map;
}

bool is_order_independent_member(const LanguageProfile& profile, const CstNode& parent,
                                 const CstNode& child) {
    if (!parent.is_order_independent) return false;
    if (profile.ordered_member_exceptions.contains(child.kind)) return false;
    return true;
}

std::string print_cst(LanguageId lang, const CstNode& node) {
    if (node.is_leaf || node.children.empty() || !node.text.empty()) {
        return node.text;
    }

    if (lang == LanguageId::Json) {
        if (node.kind == "document") {
            std::string out;
            for (const auto& c : node.children) {
                out += print_cst(lang, c);
            }
            return out;
        }
        if (node.kind == "object") {
            if (node.children.empty()) return "{}";
            std::string out = "{\n";
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += "  " + print_cst(lang, node.children[i]);
                if (i + 1 < node.children.size()) out += ",";
                out += "\n";
            }
            out += "}";
            return out;
        }
        if (node.kind == "array") {
            if (node.children.empty()) return "[]";
            std::string out = "[\n";
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += "  " + print_cst(lang, node.children[i]);
                if (i + 1 < node.children.size()) out += ",";
                out += "\n";
            }
            out += "]";
            return out;
        }
    }

    if (lang == LanguageId::Java) {
        if (node.kind == "program") {
            std::string out;
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += print_cst(lang, node.children[i]);
                if (i + 1 < node.children.size()) out += "\n";
            }
            out += "\n";
            return out;
        }
        if (node.kind == "class_body" || node.kind == "interface_body") {
            std::string out = "{\n";
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += "  " + print_cst(lang, node.children[i]) + "\n";
                if (i + 1 < node.children.size()) out += "\n";
            }
            out += "}";
            return out;
        }
    }

    if (lang == LanguageId::TypeScript) {
        if (node.kind == "named_imports") {
            std::string out = "{ ";
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += print_cst(lang, node.children[i]);
                if (i + 1 < node.children.size()) out += ", ";
            }
            out += " }";
            return out;
        }
        if (node.kind == "object_type" || node.kind == "interface_body") {
            std::string out = "{\n";
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                out += "  " + print_cst(lang, node.children[i]) + ";\n";
            }
            out += "}";
            return out;
        }
    }

    if (lang == LanguageId::Python) {
        if (node.kind == "import_from_statement" && !node.children.empty()) {
            std::string out = "from " + print_cst(lang, node.children[0]) + " import ";
            for (std::size_t i = 1; i < node.children.size(); ++i) {
                out += print_cst(lang, node.children[i]);
                if (i + 1 < node.children.size()) out += ", ";
            }
            return out;
        }
    }

    if (node.gaps.size() == node.children.size() + 1) {
        std::string out = node.gaps[0];
        for (std::size_t i = 0; i < node.children.size(); ++i) {
            out += print_cst(lang, node.children[i]);
            out += node.gaps[i + 1];
        }
        return out;
    }

    std::string out;
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        out += print_cst(lang, node.children[i]);
        if (i + 1 < node.children.size()) out += "\n";
    }
    return out;
}

bool merge_nodes_3dm(LanguageId lang,
                     const LanguageProfile& profile,
                     const CstNode& base,
                     const CstNode& ours,
                     const CstNode& theirs,
                     const TreeMapping& map_bo,
                     const TreeMapping& map_bt,
                     CstNode& out,
                     std::string& conflict_reason,
                     std::chrono::steady_clock::time_point deadline) {
    if (std::chrono::steady_clock::now() > deadline) {
        conflict_reason = "structural merge timeout";
        return false;
    }

    // Fast path: unchanged or identical on both sides
    if (ours.hash == theirs.hash) {
        out = ours;
        return true;
    }
    if (ours.hash == base.hash) {
        out = theirs;
        return true;
    }
    if (theirs.hash == base.hash) {
        out = ours;
        return true;
    }

    if (base.is_leaf || ours.is_leaf || theirs.is_leaf || base.kind != ours.kind ||
        base.kind != theirs.kind) {
        conflict_reason = "conflicting leaf edit at " + base.kind;
        return false;
    }

    out.kind = base.kind;
    out.is_order_independent = base.is_order_independent;
    out.gaps = base.gaps;
    out.text.clear();  // Reconstruct from merged children

    if (base.is_order_independent) {
        // 3DM order-independent merge:
        // Keep surviving matched nodes (recursively merged), plus insertions from BOTH sides,
        // rejecting duplicate signatures with differing hashes!
        std::unordered_map<std::uint32_t, const CstNode*> ours_by_id;
        std::unordered_map<std::uint32_t, const CstNode*> theirs_by_id;
        for (const auto& c : ours.children) ours_by_id[c.id] = &c;
        for (const auto& c : theirs.children) theirs_by_id[c.id] = &c;

        std::unordered_set<std::uint32_t> consumed_ours;
        std::unordered_set<std::uint32_t> consumed_theirs;
        std::unordered_map<std::string, std::size_t> sig_to_index;

        auto append_member = [&](CstNode member) -> bool {
            if (!member.signature.empty()) {
                auto it = sig_to_index.find(member.signature);
                if (it != sig_to_index.end()) {
                    if (out.children[it->second].hash == member.hash) {
                        return true;  // Identical duplicate -> keep once
                    }
                    conflict_reason = "duplicate signature conflict: " + member.signature;
                    return false;
                }
                sig_to_index[member.signature] = out.children.size();
            }
            out.children.push_back(std::move(member));
            return true;
        };

        // 1. Process base children in order
        for (const auto& bc : base.children) {
            if (!is_order_independent_member(profile, base, bc)) {
                // Ordered exception inside container (e.g., Java field): require unchanged on >=1 side
                auto o_it = map_bo.a_to_b.find(bc.id);
                auto t_it = map_bt.a_to_b.find(bc.id);
                const CstNode* oc =
                    (o_it != map_bo.a_to_b.end() && ours_by_id.contains(o_it->second))
                        ? ours_by_id.at(o_it->second)
                        : nullptr;
                const CstNode* tc =
                    (t_it != map_bt.a_to_b.end() && theirs_by_id.contains(t_it->second))
                        ? theirs_by_id.at(t_it->second)
                        : nullptr;
                if (oc) consumed_ours.insert(oc->id);
                if (tc) consumed_theirs.insert(tc->id);
                if (!oc && !tc) continue;
                if (oc && !tc) {
                    if (oc->hash == bc.hash) continue;
                    conflict_reason = "delete/edit conflict on ordered member";
                    return false;
                }
                if (tc && !oc) {
                    if (tc->hash == bc.hash) continue;
                    conflict_reason = "delete/edit conflict on ordered member";
                    return false;
                }
                CstNode merged_child;
                if (!merge_nodes_3dm(lang, profile, bc, *oc, *tc, map_bo, map_bt, merged_child,
                                     conflict_reason, deadline)) {
                    return false;
                }
                out.children.push_back(std::move(merged_child));
                continue;
            }

            auto o_it = map_bo.a_to_b.find(bc.id);
            auto t_it = map_bt.a_to_b.find(bc.id);
            const CstNode* oc =
                (o_it != map_bo.a_to_b.end() && ours_by_id.contains(o_it->second))
                    ? ours_by_id.at(o_it->second)
                    : nullptr;
            const CstNode* tc =
                (t_it != map_bt.a_to_b.end() && theirs_by_id.contains(t_it->second))
                    ? theirs_by_id.at(t_it->second)
                    : nullptr;

            if (oc) consumed_ours.insert(oc->id);
            if (tc) consumed_theirs.insert(tc->id);

            if (!oc && !tc) continue;  // Both deleted
            if (oc && !tc) {
                if (oc->hash == bc.hash) continue;  // Deleted in theirs, unchanged in ours
                conflict_reason = "delete/edit conflict on " + bc.signature;
                return false;
            }
            if (tc && !oc) {
                if (tc->hash == bc.hash) continue;  // Deleted in ours, unchanged in theirs
                conflict_reason = "delete/edit conflict on " + bc.signature;
                return false;
            }

            CstNode merged_child;
            if (!merge_nodes_3dm(lang, profile, bc, *oc, *tc, map_bo, map_bt, merged_child,
                                 conflict_reason, deadline)) {
                return false;
            }
            if (!append_member(std::move(merged_child))) return false;
        }

        // 2. Append new insertions from ours
        for (const auto& oc : ours.children) {
            if (!consumed_ours.contains(oc.id)) {
                if (!append_member(oc)) return false;
            }
        }
        // 3. Append new insertions from theirs
        for (const auto& tc : theirs.children) {
            if (!consumed_theirs.contains(tc.id)) {
                if (!append_member(tc)) return false;
            }
        }
        return true;
    }

    // Ordered container: only merge if child counts match 1:1 with base (or one side unchanged)
    if (base.children.size() == ours.children.size() &&
        base.children.size() == theirs.children.size()) {
        out.children.reserve(base.children.size());
        for (std::size_t i = 0; i < base.children.size(); ++i) {
            CstNode merged_child;
            if (!merge_nodes_3dm(lang, profile, base.children[i], ours.children[i],
                                 theirs.children[i], map_bo, map_bt, merged_child, conflict_reason,
                                 deadline)) {
                return false;
            }
            out.children.push_back(std::move(merged_child));
        }
        return true;
    }

    conflict_reason = "structural mismatch in ordered container " + base.kind;
    return false;
}

}  // namespace

const LanguageProfile& LanguageProfile::for_language(LanguageId id) {
    static const LanguageProfile kJson{
        LanguageId::Json,
        "json",
        {"object"},
        {},
    };
    static const LanguageProfile kJava{
        LanguageId::Java,
        "java",
        {"program", "class_body", "interface_body"},
        {"field_declaration", "static_initializer", "block"},
    };
    static const LanguageProfile kTs{
        LanguageId::TypeScript,
        "typescript",
        {"named_imports", "object_type", "interface_body"},
        {},
    };
    static const LanguageProfile kPy{
        LanguageId::Python,
        "python",
        {"import_from_statement"},
        {},
    };
    static const LanguageProfile kUnknown{LanguageId::Unknown, "unknown", {}, {}};

    switch (id) {
        case LanguageId::Json: return kJson;
        case LanguageId::Java: return kJava;
        case LanguageId::TypeScript: return kTs;
        case LanguageId::Python: return kPy;
        case LanguageId::Unknown: return kUnknown;
    }
    return kUnknown;
}

LanguageId LanguageProfile::detect_from_path(std::string_view path) noexcept {
    if (path.ends_with(".json")) return LanguageId::Json;
    if (path.ends_with(".java")) return LanguageId::Java;
    if (path.ends_with(".ts") || path.ends_with(".tsx") || path.ends_with(".js") ||
        path.ends_with(".jsx")) {
        return LanguageId::TypeScript;
    }
    if (path.ends_with(".py")) return LanguageId::Python;
    return LanguageId::Unknown;
}

core::Result<CstNode> StructuralMerger::parse(LanguageId lang, std::string_view source) {
    const TSLanguage* ts_lang = nullptr;
    switch (lang) {
        case LanguageId::Json: ts_lang = tree_sitter_json(); break;
        case LanguageId::Java: ts_lang = tree_sitter_java(); break;
        case LanguageId::TypeScript: ts_lang = tree_sitter_typescript(); break;
        case LanguageId::Python: ts_lang = tree_sitter_python(); break;
        default:
            return core::make_error(core::ErrorCode::InvalidArgument,
                                    "Tree-sitter grammar not yet loaded for language");
    }

    TsParserGuard parser;
    if (!ts_parser_set_language(parser.parser, ts_lang)) {
        return core::make_error(core::ErrorCode::InternalError,
                                "Failed to set tree-sitter language");
    }

    TsTreeGuard tree(ts_parser_parse_string(
        parser.parser, nullptr, source.data(), static_cast<uint32_t>(source.size())));
    if (tree.tree == nullptr) {
        return core::make_error(core::ErrorCode::CorruptObject, "Tree-sitter parse returned null");
    }

    TSNode root = ts_tree_root_node(tree.tree);
    if (ts_node_has_error(root)) {
        return core::make_error(core::ErrorCode::InvalidArgument, "Input contains syntax errors");
    }

    const auto& profile = LanguageProfile::for_language(lang);
    std::uint32_t next_id = 1;
    return build_cst(lang, profile, root, source, next_id);
}

StructuralMergeResult StructuralMerger::merge(
    LanguageId lang,
    std::string_view base,
    std::string_view ours,
    std::string_view theirs,
    const StructuralMergeConfig& config) {
    const auto t0 = std::chrono::steady_clock::now();
    StructuralMergeResult res;

    if (config.mode == StructuralMergeMode::Off) {
        res.fell_back = true;
        res.fallback_reason = "structural merge is off";
        return res;
    }

    if (base.size() > config.max_file_bytes || ours.size() > config.max_file_bytes ||
        theirs.size() > config.max_file_bytes) {
        res.fell_back = true;
        res.fallback_reason = "file exceeds max_file_bytes limit";
        return res;
    }

    // Step 1: Parse base, ours, theirs with tree-sitter
    auto b_tree = parse(lang, base);
    auto o_tree = parse(lang, ours);
    auto t_tree = parse(lang, theirs);
    if (!b_tree || !o_tree || !t_tree) {
        res.fell_back = true;
        res.fallback_reason = "parse error in one or more inputs";
        return res;
    }

    // Step 2: GumTree matching
    const auto map_bo = gumtree_match(b_tree.value(), o_tree.value());
    const auto map_bt = gumtree_match(b_tree.value(), t_tree.value());

    // Steps 3-6: 3DM fact combination & order-independent merge
    const auto& profile = LanguageProfile::for_language(lang);
    CstNode merged_tree;
    std::string conflict_reason;
    const auto deadline = t0 + config.timeout;

    if (!merge_nodes_3dm(lang, profile, b_tree.value(), o_tree.value(), t_tree.value(), map_bo,
                         map_bt, merged_tree, conflict_reason, deadline)) {
        res.fell_back = true;
        res.fallback_reason = std::move(conflict_reason);
        res.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0);
        return res;
    }

    // Step 7: Print result reusing original formatting for unchanged subtrees
    std::string printed = print_cst(lang, merged_tree);

    // Step 8: Parse output again and verify it has no syntax errors
    auto verify_tree = parse(lang, printed);
    if (!verify_tree) {
        res.fell_back = true;
        res.fallback_reason = "round-trip parse verification failed";
        res.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0);
        return res;
    }

    res.resolved = true;
    res.auto_resolved = (config.mode == StructuralMergeMode::Automatic);
    res.merged_text = std::move(printed);
    res.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0);
    return res;
}

}  // namespace zwirl::merge
