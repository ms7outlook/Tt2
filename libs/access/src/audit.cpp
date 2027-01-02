#include "otgate/access/audit.hpp"

namespace otgate::access {

std::string_view auditActionName(AuditAction action) noexcept {
    switch (action) {
        case AuditAction::Create: return "Create";
        case AuditAction::Update: return "Update";
        case AuditAction::Delete: return "Delete";
        case AuditAction::Move: return "Move";
        case AuditAction::SetState: return "SetState";
        case AuditAction::ReadConfig: return "ReadConfig";
        case AuditAction::Browse: return "Browse";
        case AuditAction::ReadValue: return "ReadValue";
        case AuditAction::WriteValue: return "WriteValue";
        case AuditAction::ReadHistory: return "ReadHistory";
        case AuditAction::ModifyHistory: return "ModifyHistory";
        case AuditAction::GrantPermission: return "GrantPermission";
        case AuditAction::RevokePermission: return "RevokePermission";
        case AuditAction::Authenticate: return "Authenticate";
        case AuditAction::AuthenticateFailed: return "AuthenticateFailed";
        case AuditAction::Acknowledge: return "Acknowledge";
        case AuditAction::Execute: return "Execute";
    }
    return "Unknown";
}

std::string_view reviewerRoleName(ReviewerRole role) noexcept {
    switch (role) {
        case ReviewerRole::None: return "None";
        case ReviewerRole::Limited: return "Limited";
        case ReviewerRole::SystemWide: return "SystemWide";
        case ReviewerRole::Administrator: return "Administrator";
    }
    return "None";
}

AuditEntry auditFor(const Identity& identity, AuditAction action, const ObjectPath& path,
                    Permission required, const Decision& decision, Timestamp at) {
    AuditEntry entry;
    entry.at = at;
    entry.action = action;
    entry.user = identity.user;
    entry.service = identity.service;
    entry.channel = identity.channel;
    entry.path = path;
    entry.required = required;
    entry.granted = decision.granted;
    entry.decidedBy = decision.decidedBy;
    entry.decidedAt = decision.decidedAt;
    entry.contributingProfiles = decision.contributingProfiles;

    // Derived from the decision rather than passed in, so a caller cannot
    // record "permitted" for an operation the resolver refused. The whole
    // reason this function exists is to make that combination unrepresentable.
    entry.permitted = contains(decision.granted, required);

    return entry;
}

bool mayReview(ReviewerRole role, const Identity& reviewer, const ObjectPath& entryPath,
               const std::vector<AccessControlEntry>& entries) {
    switch (role) {
        case ReviewerRole::None: return false;
        case ReviewerRole::SystemWide:
        case ReviewerRole::Administrator: return true;
        case ReviewerRole::Limited: break;
    }

    // A limited reviewer sees an entry only if they could read the object it
    // concerns. ReadConfig rather than Browse: an audit entry discloses what
    // somebody did to an object, which is more than the object's existence, so
    // the bar is the one that governs reading the object itself.
    //
    // Resolved through the same function as every other permission question.
    // A second rule here - "limited reviewers see their own line" expressed as
    // a path prefix, say - would be a second access model, and the first thing
    // to fall out of step with the first.
    const Decision decision = check(reviewer, entryPath, Permission::ReadConfig, entries);
    return allows(decision, Permission::ReadConfig);
}

}  // namespace otgate::access
