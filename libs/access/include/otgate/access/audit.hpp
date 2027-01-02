// The audit trail.
//
// Every configuration change and every data access, recorded as a structured
// entry in the repository. In a regulated plant this is not a feature, it is
// the thing an inspector reads, so two properties matter more than convenience:
//
//   - An entry is written for a REFUSED attempt as well as a permitted one. An
//     audit trail that records only successes cannot answer "did anybody try",
//     which is the question asked after an incident.
//
//   - An entry names every profile that contributed to the decision, and the
//     one that authorised the operation. Resolved in access::check, in the same
//     pass that produced the answer, so the two cannot disagree - see
//     effective.hpp for why that is worth insisting on.
//
// Three reviewer roles, as inmation has:
//
//   Administrator          - reads everything
//   SystemWideReviewer     - reads everything, changes nothing
//   LimitedReviewer        - reads only entries for objects they may read
//
// The third is the one with teeth: an auditor for one production line must not
// learn the rest of the plant's structure from the audit trail, which would
// otherwise be a way around the Browse permission.

#ifndef OTGATE_ACCESS_AUDIT_HPP
#define OTGATE_ACCESS_AUDIT_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "otgate/access/effective.hpp"
#include "otgate/access/permission.hpp"
#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/object_path.hpp"
#include "otgate/model/timestamp.hpp"

namespace otgate::access {

/// What was attempted.
///
/// Numeric values are persisted and appear in stored entries, so they are
/// assigned explicitly and must never be renumbered.
enum class AuditAction : std::uint8_t {
    /// Model writes.
    Create = 1,
    Update = 2,
    Delete = 3,
    Move = 4,
    SetState = 5,

    /// Model reads. Recorded because reading a plant's configuration is how an
    /// attacker learns its register map; a plant that cares will want these,
    /// and one that does not can filter them out at query time rather than be
    /// unable to get them at all.
    ReadConfig = 10,
    Browse = 11,

    /// Value access.
    ReadValue = 20,
    WriteValue = 21,
    ReadHistory = 22,
    ModifyHistory = 23,

    /// Operations on the access model itself. Always recorded, whatever the
    /// configuration says about the rest: a change to who may do what is the
    /// one thing an audit trail must never be configurable enough to omit.
    GrantPermission = 30,
    RevokePermission = 31,

    /// Session lifecycle.
    Authenticate = 40,
    AuthenticateFailed = 41,

    /// Alarms and scripts, for the steps that add them.
    Acknowledge = 50,
    Execute = 51,
};

[[nodiscard]] std::string_view auditActionName(AuditAction action) noexcept;

/// Whether this action is one whose recording cannot be switched off.
///
/// Changes to the access model, and authentication outcomes. Everything else is
/// subject to policy; these are not, because a system where an administrator
/// can quietly stop recording administrator actions has no audit trail at all,
/// only a log.
[[nodiscard]] constexpr bool alwaysAudited(AuditAction action) noexcept {
    switch (action) {
        case AuditAction::GrantPermission:
        case AuditAction::RevokePermission:
        case AuditAction::Authenticate:
        case AuditAction::AuthenticateFailed: return true;
        default: return false;
    }
}

/// One recorded event.
struct AuditEntry {
    /// When the attempt was made, from the Core's clock.
    Timestamp at;

    AuditAction action{AuditAction::ReadConfig};

    /// Who. Copied from the Identity rather than referenced, so that deleting a
    /// user does not erase what they did.
    std::string user;
    bool service{false};

    /// Which channel the caller came in on: "opcua", "rest", "lua", "core".
    /// Recorded, never used to decide anything.
    std::string channel;

    /// What was touched.
    ObjectPath path;
    std::optional<ObjectId> objectId;

    /// Whether it was allowed. A refused attempt is an entry, not a silence.
    bool permitted{false};

    /// The permission the operation needed.
    Permission required{Permission::None};

    /// What the identity actually held on that object.
    Permission granted{Permission::None};

    /// The profile that authorised the operation, when it was permitted, or the
    /// one whose Deny refused it. Produced by access::check.
    std::optional<ProfileName> decidedBy;

    /// The path the deciding grant was written on - an ancestor when inherited.
    /// Without this, "granted via Engineers" does not say WHERE, and an
    /// administrator cannot find the entry to change.
    std::optional<ObjectPath> decidedAt;

    /// Every profile that contributed. The fix for inmation 1.108's defect:
    /// recorded in full rather than collapsed to a guess.
    std::vector<ProfileName> contributingProfiles;

    /// The outcome of the operation itself, once permitted. A permitted write
    /// that then failed at the device is a different event from a refused one,
    /// and an audit trail that conflates them sends an investigation the wrong
    /// way.
    StatusCode outcome{StatusCode::Good};

    /// For a configuration change: a short description of what changed. Not the
    /// whole object - the model store holds that, versioned - but enough to
    /// read the trail without cross-referencing.
    std::string detail;
};

/// Build the entry for one decision. Pure, so that what gets recorded is a
/// function of what was decided rather than of what the caller remembered to
/// pass.
[[nodiscard]] AuditEntry auditFor(const Identity& identity, AuditAction action,
                                  const ObjectPath& path, Permission required,
                                  const Decision& decision, Timestamp at);

/// Who may read which entries.
enum class ReviewerRole : std::uint8_t {
    /// No audit access at all. The default.
    None = 0,
    /// Reads only entries for objects they themselves may read.
    Limited = 1,
    /// Reads every entry, changes nothing.
    SystemWide = 2,
    /// Reads everything, and may administer the trail (retention, export).
    Administrator = 3,
};

[[nodiscard]] std::string_view reviewerRoleName(ReviewerRole role) noexcept;

/// Whether @p role may read an entry concerning @p path, given what the
/// reviewer's own identity can see.
///
/// The Limited case is the one that matters: filtering happens here rather than
/// at each query site, so a new query surface cannot forget it. It is a FILTER
/// and not an error - an entry a limited reviewer may not see is absent from
/// their results, because returning "access denied" for a specific path would
/// itself disclose that the path exists.
[[nodiscard]] bool mayReview(ReviewerRole role, const Identity& reviewer,
                             const ObjectPath& entryPath,
                             const std::vector<AccessControlEntry>& entries);

/// Where entries go.
///
/// An interface so the Core can hold one of these without knowing whether it
/// writes to MongoDB, to a file, or to a vector in a test. The Core must not be
/// able to continue when auditing fails - see the note on `record`.
class AuditSink {
public:
    virtual ~AuditSink() = default;

    AuditSink() = default;
    AuditSink(const AuditSink&) = delete;
    AuditSink& operator=(const AuditSink&) = delete;
    AuditSink(AuditSink&&) = delete;
    AuditSink& operator=(AuditSink&&) = delete;

    /// Record one entry.
    ///
    /// Returns a Status, and callers must honour it: if an entry for an
    /// always-audited action cannot be written, the operation it describes must
    /// not proceed. A permission change that happened but was not recorded is
    /// indistinguishable, afterwards, from one that was made secretly.
    [[nodiscard]] virtual Status record(const AuditEntry& entry) = 0;

    /// Flush anything buffered. Called on shutdown, and before a caller relies
    /// on an entry being durable.
    [[nodiscard]] virtual Status flush() = 0;
};

/// Criteria for reading the trail back.
struct AuditQuery {
    std::optional<Timestamp> from;
    std::optional<Timestamp> to;
    std::optional<std::string> user;
    std::optional<AuditAction> action;

    /// Restrict to a subtree, inclusive.
    std::optional<ObjectPath> under;

    /// Only refused attempts. The first thing anybody asks the trail after an
    /// incident, so it is a first-class filter rather than a client-side scan.
    std::optional<bool> permittedOnly;

    std::size_t limit{0};  ///< 0 means unlimited
};

/// Reading the trail back. Separate from AuditSink because the writer and the
/// reader have different permissions: the Core writes and never reads, a
/// reviewer reads and never writes.
class AuditReader {
public:
    virtual ~AuditReader() = default;

    AuditReader() = default;
    AuditReader(const AuditReader&) = delete;
    AuditReader& operator=(const AuditReader&) = delete;
    AuditReader(AuditReader&&) = delete;
    AuditReader& operator=(AuditReader&&) = delete;

    /// Entries matching @p query, oldest first.
    ///
    /// The implementation applies @p role and @p reviewer through `mayReview`
    /// before returning anything, so a Limited reviewer cannot widen their view
    /// by crafting a query.
    [[nodiscard]] virtual Result<std::vector<AuditEntry>> read(
        const AuditQuery& query, ReviewerRole role, const Identity& reviewer,
        const std::vector<AccessControlEntry>& entries) = 0;
};

}  // namespace otgate::access

#endif  // OTGATE_ACCESS_AUDIT_HPP
