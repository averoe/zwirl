#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class ModelStage {
    None,
    Staging,
    Production,
    Archived,
};

std::string model_stage_to_string(ModelStage s);
ModelStage model_stage_from_string(const std::string& s);

struct ModelVersionRecord {
    std::string model_name;
    std::uint32_t version{1};
    std::string run_id;
    std::string artifact_ref;
    std::string content_hash;
    ModelStage stage{ModelStage::None};
    std::string model_card_md;
    std::string created_by;
    std::uint64_t created_at_ms{0};
};

struct PromotionRequest {
    std::string request_id;
    std::string model_name;
    std::uint32_t version{1};
    ModelStage target_stage{ModelStage::Staging};
    std::string requested_by;
    std::string approved_by;
    std::string status;  // "pending", "approved", "rejected"
    std::string reason;
    std::uint64_t created_at_ms{0};
    std::uint64_t decided_at_ms{0};
};

struct RegistryAuditEntry {
    std::int64_t id{0};
    std::string actor;
    std::string action;
    std::string target;
    std::string detail;
    std::string prev_hash;
    std::string entry_hash;
    std::uint64_t timestamp_ms{0};
};

class ModelRegistry {
public:
    ModelRegistry() = default;
    ~ModelRegistry();

    ModelRegistry(const ModelRegistry&) = delete;
    ModelRegistry& operator=(const ModelRegistry&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    /// Registers an immutable model version (`v1`, `v2`, ...).
    core::Result<ModelVersionRecord> register_version(const std::string& model_name,
                                                      const std::string& run_id,
                                                      const std::string& artifact_ref,
                                                      const std::string& content_hash,
                                                      const std::string& actor,
                                                      const std::string& model_card_md = "");

    core::Result<void> set_alias(const std::string& model_name,
                                 const std::string& alias,
                                 std::uint32_t version,
                                 const std::string& actor);

    core::Result<void> set_user_role(const std::string& username,
                                     const std::string& role,
                                     const std::string& actor = "system");
    core::Result<std::string> get_user_role(const std::string& username) const;

    /// Requests stage promotion (e.g. to Staging or Production).
    core::Result<PromotionRequest> request_promotion(const std::string& model_name,
                                                     std::uint32_t version,
                                                     ModelStage target_stage,
                                                     const std::string& requested_by,
                                                     const std::string& reason = "");

    /// Approves a promotion request. Enforces separation of duties (approver != requester)
    /// and optional RBAC approver role check (`role == "maintainer" || role == "admin"`).
    core::Result<PromotionRequest> approve_promotion(const std::string& request_id,
                                                     const std::string& approver,
                                                     const std::string& approver_role,
                                                     bool gate_passed = true);

    /// Resolves `name:vN`, `name@alias`, `name@production`, `name@staging`, or `name` (latest).
    core::Result<ModelVersionRecord> fetch_model(const std::string& ref) const;

    core::Result<std::vector<RegistryAuditEntry>> audit_log() const;
    core::Result<bool> verify_audit_chain() const;

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
    void append_audit(const std::string& actor,
                      const std::string& action,
                      const std::string& target,
                      const std::string& detail);
};

}  // namespace zwirl::ml
