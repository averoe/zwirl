#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "zwirl/core/error.hpp"

struct sqlite3;

namespace zwirl::ml {

enum class AlertSink {
    Webhook,
    Slack,
    Discord,
    Teams,
    Smtp,
    Desktop,
    Command,
};

std::string alert_sink_to_string(AlertSink s);
AlertSink alert_sink_from_string(const std::string& s);

struct AlertRule {
    std::string rule_id;
    std::string name;
    std::string condition;  // e.g. "loss > 5.0", "status == failed", "diagnostic == critical"
    AlertSink sink{AlertSink::Webhook};
    std::string target_ref;     // URL/channel/command or "$ENV_VAR" (never raw secret)
    std::string secret_env_var; // e.g. "ZWIRL_WEBHOOK_SECRET"
    std::uint64_t cooldown_sec{60};
    std::uint64_t last_fired_ms{0};
    bool enabled{true};
};

struct AlertEvent {
    std::int64_t id{0};
    std::string rule_id;
    std::string run_id;
    AlertSink sink{AlertSink::Webhook};
    std::string target_ref;
    std::string payload_json;
    std::string status;  // "pending", "delivered", "failed"
    std::uint32_t attempts{0};
    std::uint64_t next_attempt_ms{0};
    std::string signature_hmac;
    std::string last_error;
};

struct AlertEvalContext {
    std::string run_id;
    std::string status;
    std::string diagnostic_severity;
    std::string metric_key;
    double metric_value{0.0};
    bool has_metric{false};
};

class AlertManager {
public:
    using TransportFn = std::function<bool(const AlertEvent& ev, std::string& err_out)>;

    AlertManager() = default;
    ~AlertManager();

    AlertManager(const AlertManager&) = delete;
    AlertManager& operator=(const AlertManager&) = delete;

    core::Result<void> open(const std::filesystem::path& zwirl_dir);
    void close();

    core::Result<AlertRule> add_rule(const AlertRule& rule);
    core::Result<std::vector<AlertRule>> list_rules() const;

    /// Evaluates all enabled rules against `ctx`, respecting cooldowns, and enqueues matching alerts.
    core::Result<std::vector<AlertEvent>> evaluate_and_enqueue(const AlertEvalContext& ctx,
                                                               std::uint64_t now_override_ms = 0);

    core::Result<std::vector<AlertEvent>> list_queue(const std::string& status_filter = "") const;

    /// Attempts delivery of due pending alerts using `transport` (or offline dry-run if omitted).
    core::Result<std::size_t> deliver_pending(const TransportFn& transport,
                                              std::uint64_t now_override_ms = 0);

    /// Built-in transport supporting HTTP webhooks (Slack/Discord/Teams/Webhook), Command, and Desktop.
    static bool default_transport(const AlertEvent& ev, std::string& err_out);

    /// Redacts any secret-looking tokens or webhook credentials before logging/exporting.
    static std::string redact_secrets(const std::string& text);
    static std::string sign_payload_hex(const std::string& payload, const std::string& secret);

private:
    sqlite3* db_{nullptr};
    std::filesystem::path zwirl_dir_;

    core::Result<void> ensure_schema();
};

}  // namespace zwirl::ml
