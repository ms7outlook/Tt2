// Effective permissions - one pure function, and the reason it is one.
//
// inmation's own release notes for 1.108 record a defect where audit entries
// carry the WRONG GROUP for a user who holds several profiles. That is not a
// careless bug; it is the natural consequence of resolving permissions in the
// place that happens to need them and recording "the" profile as if there were
// only ever one. A user can easily hold three: one from a directory group, one
// from a site role, one granted to them by name.
//
// So resolution happens here, in a function with no I/O, no clock, no store and
// no logging, and it answers TWO questions at once:
//
//   - what may this identity do, and
//   - WHICH grant decided it.
//
// The second is not a diagnostic extra. It is what the audit entry records, and
// producing it in the same pass as the answer is what makes the two consistent
// by construction. A caller cannot record a different profile from the one that
// actually decided, because it is never told more than one.

#ifndef OTGATE_ACCESS_EFFECTIVE_HPP
#define OTGATE_ACCESS_EFFECTIVE_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "otgate/access/permission.hpp"
#include "otgate/model/object_path.hpp"

namespace otgate::access {

/// A profile's name. Permissions are granted to profiles, never to users
/// directly - so that revoking a person's access is one membership change
/// rather than a hunt through every object they were ever granted something on.
using ProfileName = std::string;

/// Whether an entry grants or refuses.
enum class AceEffect : std::uint8_t {
    Allow,
    /// Refuses, and beats any Allow that competes with it at the same level.
    /// A deny exists to carve an exception out of a broad grant, so if it lost
    /// to the grant it was written against, it would never do anything.
    Deny,
};

[[nodiscard]] std::string_view aceEffectName(AceEffect effect) noexcept;

/// One grant: a profile, a path, what is granted, and how far down it reaches.
struct AccessControlEntry {
    ProfileName profile;

    /// The object this is written on. It applies to that object, and - when
    /// `inherited` - to everything beneath it.
    ObjectPath path;

    Permission permissions{Permission::None};

    AceEffect effect{AceEffect::Allow};

    /// Whether descendants of `path` are covered.
    ///
    /// Defaults true because that is what an engineer almost always means when
    /// granting on a plant area, and because the alternative - writing an entry
    /// per tag - produces an access model nobody can review.
    bool inherited{true};

    /// Free text shown in the permission editor and copied into audit entries:
    /// why this grant exists. Not load-bearing, but an access model without it
    /// becomes unmaintainable within a year, because nobody dares remove a
    /// grant whose purpose nobody remembers.
    std::string reason;
};

/// Who is asking.
///
/// A user plus every profile they hold, from every source - granted by name,
/// via a UserGroup, via a directory group. The resolver does not care which
/// source a profile came from; it cares that it has them ALL, because the bug
/// being avoided here is exactly the one that comes from having only one.
struct Identity {
    /// Login name. Identifies the person in the audit trail.
    std::string user;

    /// Every profile held, in no particular order. Duplicates are harmless.
    std::vector<ProfileName> profiles;

    /// Set for a non-interactive caller - a Connector, a scheduled script, the
    /// Core's own bootstrap. Recorded in the audit so that "who changed this"
    /// distinguishes a person from a service acting on a person's behalf.
    bool service{false};

    /// Where the caller came in from: "opcua", "rest", "lua", "core". Recorded,
    /// never used to decide: a channel is not an authorisation.
    std::string channel;
};

/// Why an answer came out the way it did.
///
/// Carries the deciding entry, which is what the audit records. When several
/// profiles grant, `decidedBy` names the one whose grant actually contributed
/// the permission that was asked for - not an arbitrary first match.
struct Decision {
    /// Every permission the identity holds on this object.
    Permission granted{Permission::None};

    /// The profile whose entry decided the question that was asked, when one
    /// can be named. Absent when nothing was granted, or when the answer is a
    /// union to which no single profile was decisive.
    std::optional<ProfileName> decidedBy;

    /// The path the deciding entry was written on. Equal to the object's own
    /// path for an explicit grant; an ancestor when the grant was inherited.
    std::optional<ObjectPath> decidedAt;

    /// True when the deciding entry was a Deny. Distinguishes "refused by a
    /// rule somebody wrote" from "nothing granted it" - operationally very
    /// different, and the first is the one worth a clear message.
    bool deniedExplicitly{false};

    /// Every profile that contributed any permission. The fix for inmation's
    /// defect: an audit entry can record all of them rather than guess one.
    std::vector<ProfileName> contributingProfiles;
};

/// Resolve what @p identity may do to @p target, given @p entries.
///
/// THE RULES, stated once, because an access model whose behaviour lives only
/// in its tests is one nobody can reason about:
///
///  1. Only entries whose profile the identity holds are considered. Everything
///     else is ignored entirely - not denied, ignored - so adding a profile to
///     the system cannot reduce anybody's access.
///
///  2. An entry applies to @p target if its path IS the target, or if its path
///     is an ancestor and the entry is `inherited`.
///
///  3. Per profile, the NEAREST applicable entry wins. An explicit grant on a
///     tag replaces what that profile inherited from the plant area, rather
///     than adding to it. This is what makes "everything under Line1 except
///     this one valve" expressible at all.
///
///  4. Across profiles, the results are UNIONED. Holding two profiles is never
///     worse than holding either alone; a person added to a second team does
///     not lose access to the first team's plant.
///
///  5. A Deny at a profile's deciding level removes those bits from the union,
///     after it is formed. So a deny written for one profile is not silently
///     undone by a second profile the person also happens to hold - which is
///     the case a union-only model gets wrong, and the one a security review
///     asks about first.
///
///  6. Administer is never inherited (see nonInheritable). An entry granting it
///     on an ancestor contributes its other bits and not that one.
///
/// Ties - two entries for the same profile at the same path - resolve to Deny,
/// because a configuration that says both is a mistake, and the safe reading of
/// a mistake is the restrictive one.
///
/// Pure: same inputs, same outputs, no I/O, no clock, no allocation beyond the
/// result. That is what lets the multi-profile table in the tests be a table
/// rather than a scenario.
[[nodiscard]] Decision effectivePermissions(
    const Identity& identity, const ObjectPath& target,
    const std::vector<AccessControlEntry>& entries);

/// Whether @p identity may perform @p wanted on @p target.
///
/// Thin, and deliberately so: every caller goes through the same resolution as
/// every other, and the Decision it returns is what the audit entry is built
/// from. A caller that answered this question for itself would be the start of
/// a second access model.
[[nodiscard]] Decision check(const Identity& identity, const ObjectPath& target,
                             Permission wanted,
                             const std::vector<AccessControlEntry>& entries);

/// Whether a Decision satisfies @p wanted.
[[nodiscard]] inline bool allows(const Decision& decision, Permission wanted) noexcept {
    return contains(decision.granted, wanted);
}

}  // namespace otgate::access

#endif  // OTGATE_ACCESS_EFFECTIVE_HPP
