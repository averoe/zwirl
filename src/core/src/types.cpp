#include "zwirl/core/types.hpp"

namespace zwirl::core {

std::string_view to_string(ChangeState state) noexcept {
    switch (state) {
        case ChangeState::Open: return "open";
        case ChangeState::Saved: return "saved";
        case ChangeState::Shared: return "shared";
        case ChangeState::InReview: return "in_review";
        case ChangeState::Landed: return "landed";
        case ChangeState::Abandoned: return "abandoned";
    }
    return "open";
}

std::string_view to_string(SnapshotKind kind) noexcept {
    switch (kind) {
        case SnapshotKind::Checkpoint: return "checkpoint";
        case SnapshotKind::Saved: return "saved";
        case SnapshotKind::Merge: return "merge";
        case SnapshotKind::Landing: return "landing";
        case SnapshotKind::Restore: return "restore";
    }
    return "checkpoint";
}

std::string_view to_string(EventType type) noexcept {
    switch (type) {
        case EventType::FileCreated: return "FileCreated";
        case EventType::FileModified: return "FileModified";
        case EventType::FileDeleted: return "FileDeleted";
        case EventType::FileRenamed: return "FileRenamed";
        case EventType::WorkspaceCreated: return "WorkspaceCreated";
        case EventType::ChangeSaved: return "ChangeSaved";
        case EventType::CheckpointCreated: return "CheckpointCreated";
    }
    return "FileModified";
}

}  // namespace zwirl::core
