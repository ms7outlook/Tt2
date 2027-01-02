#include "otgate/access/effective.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace otgate::access {
namespace {

/// What one profile's nearest applicable entry said.
///
/// A vector of these rather than a map: the number of profiles one identity
/// holds is small (single digits in every real deployment), a linear scan beats
/// hashing at that size, and iteration order is then the insertion order rather
/// than something that changes between runs - which matters, because this feeds
/// an audit entry.
struct ProfileResolution {
    ProfileName profile;
    Permission permissions{Permission::None};
    AceEffect effect{AceEffect::Allow};
    ObjectPath at;
    std::size_t depth{0};

    /// Set when two entries for this profile tie at the same path with opposite
    /// effects. A configuration that grants and denies the same thing in the
    /// same place is a mistake, and the safe reading of a mistake is the
    /// restrictive one.
    bool conflicted{false};
};

/// Whether @p entry applies to @p target under rule 2.
[[nodiscard]] bool applies(const AccessControlEntry& entry, const ObjectPath& target) {
    if (entry.path == target) {
        return true;
    }
    return entry.inherited && entry.path.contains(target);
}

/// Rules 1, 2, 3 and 6: the nearest applicable entry per held profile, with
/// Administer stripped where it would have been inherited.
///
/// Shared by both public functions so that `check` attributes a decision from
/// the same pass that produced it, rather than resolving again per profile -
/// which would be quadratic, and worse, could in principle disagree with
/// itself.
[[nodiscard]] std::vector<ProfileResolution> resolvePerProfile(
    const Identity& identity, const ObjectPath& target,
    const std::vector<AccessControlEntry>& entries) {
    std::vector<ProfileResolution> resolutions;

    // Rule 1: only profiles the identity actually holds are considered.
    // Everything else is ignored rather than denied, so adding a profile to the
    // system can never reduce the access of somebody who does not hold it.
    const std::unordered_set<std::string> held{identity.profiles.begin(),
                                               identity.profiles.end()};
    if (held.empty()) {
        return resolutions;
    }

    for (const auto& entry : entries) {
        if (!held.contains(entry.profile) || !applies(entry, target)) {
            continue;
        }

        const std::size_t depth = entry.path.depth();
        const auto existing = std::find_if(resolutions.begin(), resolutions.end(),
                                           [&entry](const ProfileResolution& candidate) {
                                               return candidate.profile == entry.profile;
                                           });

        if (existing == resolutions.end()) {
            resolutions.push_back(ProfileResolution{entry.profile, entry.permissions,
                                                    entry.effect, entry.path, depth,
                                                    false});
            continue;
        }

        // Rule 3: nearest wins, where nearest means deepest path. A grant on
        // the object itself REPLACES what the profile inherited from an
        // ancestor rather than adding to it, which is what makes "everything
        // under Line1 except this valve" expressible at all.
        if (depth < existing->depth) {
            continue;
        }

        if (depth > existing->depth) {
            existing->permissions = entry.permissions;
            existing->effect = entry.effect;
            existing->at = entry.path;
            existing->depth = depth;
            existing->conflicted = false;
            continue;
        }

        // Same path, same profile. Two Allow entries are an ordinary way to
        // build a grant up from parts, so they combine; opposite effects are a
        // contradiction.
        if (existing->effect != entry.effect) {
            existing->conflicted = true;
        }
        existing->permissions |= entry.permissions;
    }

    for (auto& resolution : resolutions) {
        // Rule 6: Administer does not travel down the tree. Stripped per
        // profile, before the union, so an inherited grant contributes its
        // other bits and not that one.
        if (!(resolution.at == target)) {
            resolution.permissions &= ~nonInheritable();
        }
        if (resolution.conflicted) {
            resolution.effect = AceEffect::Deny;
        }
    }

    return resolutions;
}

/// Rules 4 and 5: union the allows, then subtract the denies.
[[nodiscard]] Decision combine(const std::vector<ProfileResolution>& resolutions) {
    Decision decision;

    Permission allowed = Permission::None;
    Permission denied = Permission::None;

    for (const auto& resolution : resolutions) {
        if (!any(resolution.permissions)) {
            continue;
        }
        if (resolution.effect == AceEffect::Deny) {
            denied |= resolution.permissions;
            continue;
        }
        allowed |= resolution.permissions;
        decision.contributingProfiles.push_back(resolution.profile);
    }

    // Rule 5: subtracted AFTER the union is formed, so a second profile the
    // person happens to hold cannot silently undo a deny written against the
    // first. A union-only model gets this wrong, and it is the case a security
    // review asks about first.
    decision.granted = allowed & ~denied;

    std::sort(decision.contributingProfiles.begin(), decision.contributingProfiles.end());
    decision.contributingProfiles.erase(std::unique(decision.contributingProfiles.begin(),
                                                    decision.contributingProfiles.end()),
                                        decision.contributingProfiles.end());

    return decision;
}

/// Pick the resolution to attribute the decision to.
///
/// @p wanted is the permission that was actually asked about, or None when the
/// caller only asked what the identity holds. Preference order:
///
///   1. a Deny that removed something - it is the entry an administrator asks
///      about first, and "refused by a rule" is operationally very different
///      from "nothing granted it";
///   2. among the rest, an entry that alone satisfies @p wanted, so that the
///      audit names the profile that permitted THIS operation rather than a
///      profile that grants the identity something else nearby;
///   3. deepest path, then profile name - deterministic, because this string
///      lands in an audit record and in test output.
[[nodiscard]] const ProfileResolution* attribute(
    const std::vector<ProfileResolution>& resolutions, Permission granted,
    Permission wanted) {
    const ProfileResolution* best = nullptr;
    bool bestDenies = false;
    bool bestSatisfies = false;

    for (const auto& resolution : resolutions) {
        if (!any(resolution.permissions)) {
            continue;
        }

        const bool denies = resolution.effect == AceEffect::Deny;
        const bool contributed = !denies && any(resolution.permissions & granted);
        if (!denies && !contributed) {
            continue;
        }

        const bool satisfies =
            !denies && any(wanted) && contains(resolution.permissions & granted, wanted);

        if (best == nullptr) {
            best = &resolution;
            bestDenies = denies;
            bestSatisfies = satisfies;
            continue;
        }

        if (denies != bestDenies) {
            if (denies) {
                best = &resolution;
                bestDenies = true;
                bestSatisfies = false;
            }
            continue;
        }

        if (satisfies != bestSatisfies) {
            if (satisfies) {
                best = &resolution;
                bestSatisfies = true;
            }
            continue;
        }

        if (resolution.depth > best->depth ||
            (resolution.depth == best->depth && resolution.profile < best->profile)) {
            best = &resolution;
        }
    }

    return best;
}

}  // namespace

std::string_view aceEffectName(AceEffect effect) noexcept {
    switch (effect) {
        case AceEffect::Allow: return "Allow";
        case AceEffect::Deny: return "Deny";
    }
    return "Allow";
}

Decision effectivePermissions(const Identity& identity, const ObjectPath& target,
                              const std::vector<AccessControlEntry>& entries) {
    return check(identity, target, Permission::None, entries);
}

Decision check(const Identity& identity, const ObjectPath& target, Permission wanted,
               const std::vector<AccessControlEntry>& entries) {
    const std::vector<ProfileResolution> resolutions =
        resolvePerProfile(identity, target, entries);
    if (resolutions.empty()) {
        return Decision{};
    }

    Decision decision = combine(resolutions);

    if (const ProfileResolution* deciding =
            attribute(resolutions, decision.granted, wanted);
        deciding != nullptr) {
        decision.decidedBy = deciding->profile;
        decision.decidedAt = deciding->at;
        decision.deniedExplicitly = deciding->effect == AceEffect::Deny;
    }

    return decision;
}

}  // namespace otgate::access
