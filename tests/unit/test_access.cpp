// The access model.
//
// The headline case is the LAST one: inmation's own release notes for 1.108
// record audit entries carrying the wrong group for a user who holds several
// profiles. Effective-permission resolution across multiple profiles is
// evidently hard enough that the vendor ships it wrong, so it is driven here
// from a table rather than asserted through a scenario - including the case
// their defect describes.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <vector>

#include "otgate/access/effective.hpp"
#include "otgate/access/permission.hpp"

using namespace otgate;
using namespace otgate::access;

namespace {

[[nodiscard]] ObjectPath path(std::string_view text) {
    auto parsed = ObjectPath::parse(text);
    REQUIRE(parsed.hasValue());
    return *parsed;
}

[[nodiscard]] AccessControlEntry allow(std::string profile, std::string_view at,
                                       Permission permissions, bool inherited = true) {
    AccessControlEntry entry;
    entry.profile = std::move(profile);
    entry.path = path(at);
    entry.permissions = permissions;
    entry.effect = AceEffect::Allow;
    entry.inherited = inherited;
    return entry;
}

[[nodiscard]] AccessControlEntry deny(std::string profile, std::string_view at,
                                      Permission permissions, bool inherited = true) {
    AccessControlEntry entry = allow(std::move(profile), at, permissions, inherited);
    entry.effect = AceEffect::Deny;
    return entry;
}

[[nodiscard]] Identity who(std::string user, std::vector<ProfileName> profiles) {
    Identity identity;
    identity.user = std::move(user);
    identity.profiles = std::move(profiles);
    identity.channel = "test";
    return identity;
}

}  // namespace

TEST_CASE("permissions print and parse through one table", "[access]") {
    SECTION("a set round-trips") {
        const Permission set =
            Permission::Browse | Permission::ReadValue | Permission::WriteValue;
        const std::string text = permissionNames(set);
        CHECK(text == "Browse|ReadValue|WriteValue");

        const auto parsed = parsePermissions(text);
        REQUIRE(parsed.has_value());
        CHECK(*parsed == set);
    }

    SECTION("None round-trips") {
        CHECK(permissionNames(Permission::None) == "None");
        const auto parsed = parsePermissions("None");
        REQUIRE(parsed.has_value());
        CHECK(*parsed == Permission::None);
    }

    SECTION("every named set round-trips, so a named set cannot drift from its bits") {
        for (const Permission set :
             {readOnlyAccess(), operatorAccess(), engineerAccess(), fullAccess()}) {
            const auto parsed = parsePermissions(permissionNames(set));
            REQUIRE(parsed.has_value());
            CHECK(*parsed == set);
        }
    }

    SECTION("a typo is refused, not partially applied") {
        // The dangerous failure is a permission string that parses to SOMETHING
        // when it was meant to be something else. "ReadVale" must not become
        // None and then read as "no permissions configured".
        CHECK_FALSE(parsePermissions("ReadVale").has_value());
        CHECK_FALSE(parsePermissions("ReadValue|Wrte").has_value());
        CHECK_FALSE(parsePermissions("ReadValue||WriteValue").has_value());
        CHECK_FALSE(parsePermissions("ReadValue|").has_value());
    }

    SECTION("contains wants EVERY bit, not any") {
        const Permission held = Permission::ReadValue;
        CHECK(contains(held, Permission::ReadValue));
        CHECK_FALSE(contains(held, Permission::ReadValue | Permission::ReadHistory));
    }
}

TEST_CASE("an identity with no profiles holds nothing", "[access]") {
    // Deny by default, and specifically: an unauthenticated or
    // not-yet-provisioned caller gets nothing rather than everything. The
    // opposite default is the one that ships in a product and is discovered by
    // a customer.
    const std::vector<AccessControlEntry> entries{
        allow("Engineers", "/", fullAccess()),
    };

    const Decision decision =
        effectivePermissions(who("nobody", {}), path("/Core1/Tag"), entries);
    CHECK(decision.granted == Permission::None);
    CHECK_FALSE(decision.decidedBy.has_value());
    CHECK(decision.contributingProfiles.empty());
}

TEST_CASE("grants are inherited down the tree", "[access]") {
    const std::vector<AccessControlEntry> entries{
        allow("Operators", "/Plant/Line1", operatorAccess()),
    };
    const Identity operatorUser = who("ada", {"Operators"});

    SECTION("the object the grant is written on") {
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant/Line1"), entries);
        CHECK(decision.granted == operatorAccess());
    }

    SECTION("a descendant, however deep") {
        const Decision decision = effectivePermissions(
            operatorUser, path("/Plant/Line1/Mixer/Temperature"), entries);
        CHECK(decision.granted == operatorAccess());
        REQUIRE(decision.decidedAt.has_value());
        CHECK(*decision.decidedAt == path("/Plant/Line1"));
    }

    SECTION("not a sibling") {
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant/Line2"), entries);
        CHECK(decision.granted == Permission::None);
    }

    SECTION("not a path that merely shares a prefix") {
        // "/Plant/Line1" must not contain "/Plant/Line10". ObjectPath compares
        // segment-wise for exactly this reason, and the access model is where
        // getting it wrong would matter most.
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant/Line10/Valve"), entries);
        CHECK(decision.granted == Permission::None);
    }

    SECTION("not an ancestor") {
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant"), entries);
        CHECK(decision.granted == Permission::None);
    }

    SECTION("a non-inherited grant covers only itself") {
        const std::vector<AccessControlEntry> local{
            allow("Operators", "/Plant/Line1", operatorAccess(), /*inherited=*/false),
        };
        CHECK(effectivePermissions(operatorUser, path("/Plant/Line1"), local).granted ==
              operatorAccess());
        CHECK(effectivePermissions(operatorUser, path("/Plant/Line1/Valve"), local)
                  .granted == Permission::None);
    }
}

TEST_CASE("the nearest entry replaces what a profile inherited", "[access]") {
    // This is the rule that makes "everything under Line1 except this valve"
    // expressible. If a nearer entry ADDED to the inherited one instead of
    // replacing it, a narrower grant could never take anything away.
    const std::vector<AccessControlEntry> entries{
        allow("Operators", "/Plant", operatorAccess()),
        allow("Operators", "/Plant/Line1/CriticalValve", readOnlyAccess()),
    };
    const Identity operatorUser = who("ada", {"Operators"});

    SECTION("the broad grant applies where nothing narrower does") {
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant/Line1/Pump"), entries);
        CHECK(decision.granted == operatorAccess());
        CHECK(contains(decision.granted, Permission::WriteValue));
    }

    SECTION("the narrow grant replaces it on its own object") {
        const Decision decision = effectivePermissions(
            operatorUser, path("/Plant/Line1/CriticalValve"), entries);
        CHECK(decision.granted == readOnlyAccess());
        CHECK_FALSE(contains(decision.granted, Permission::WriteValue));
        REQUIRE(decision.decidedAt.has_value());
        CHECK(*decision.decidedAt == path("/Plant/Line1/CriticalValve"));
    }

    SECTION("and beneath it, since the narrow grant is itself inherited") {
        const Decision decision = effectivePermissions(
            operatorUser, path("/Plant/Line1/CriticalValve/Position"), entries);
        CHECK_FALSE(contains(decision.granted, Permission::WriteValue));
    }
}

TEST_CASE("a deny beats an allow", "[access]") {
    const Identity operatorUser = who("ada", {"Operators"});

    SECTION("at the same path") {
        const std::vector<AccessControlEntry> entries{
            allow("Operators", "/Plant", operatorAccess()),
            deny("Operators", "/Plant", Permission::WriteValue),
        };
        const Decision decision =
            effectivePermissions(operatorUser, path("/Plant"), entries);
        // A contradiction at one level reads as a refusal of everything it
        // named, which is the restrictive reading of a configuration mistake.
        CHECK_FALSE(contains(decision.granted, Permission::WriteValue));
    }

    SECTION("written deeper than the grant") {
        const std::vector<AccessControlEntry> entries{
            allow("Operators", "/Plant", operatorAccess()),
            deny("Operators", "/Plant/Line1/CriticalValve", Permission::WriteValue),
        };
        const Decision decision = effectivePermissions(
            operatorUser, path("/Plant/Line1/CriticalValve"), entries);
        CHECK_FALSE(contains(decision.granted, Permission::WriteValue));
        CHECK(decision.deniedExplicitly);
        REQUIRE(decision.decidedBy.has_value());
        CHECK(*decision.decidedBy == "Operators");
    }

    SECTION("a refusal by rule is distinguishable from nothing granted") {
        // Operationally very different: one is a deliberate exception somebody
        // wrote and can explain, the other is a missing grant. An access model
        // that reports both as "no" makes the first impossible to support.
        const std::vector<AccessControlEntry> denied{
            allow("Operators", "/Plant", operatorAccess()),
            deny("Operators", "/Plant/Valve", Permission::WriteValue),
        };
        CHECK(effectivePermissions(operatorUser, path("/Plant/Valve"), denied)
                  .deniedExplicitly);

        const std::vector<AccessControlEntry> ungranted{
            allow("Operators", "/Elsewhere", operatorAccess()),
        };
        CHECK_FALSE(effectivePermissions(operatorUser, path("/Plant/Valve"), ungranted)
                        .deniedExplicitly);
    }
}

TEST_CASE("Administer is never acquired by inheritance", "[access]") {
    // The bit that lets its holder grant itself the others. Acquiring it
    // because somebody once wrote it on a broad path is a privilege escalation
    // nobody reviews, because nothing in a UI shows it happening.
    const std::vector<AccessControlEntry> entries{
        allow("Admins", "/", fullAccess()),
    };
    const Identity admin = who("root", {"Admins"});

    SECTION("honoured where it is written") {
        const Decision decision = effectivePermissions(admin, path("/"), entries);
        CHECK(contains(decision.granted, Permission::Administer));
    }

    SECTION("stripped where it would have been inherited") {
        const Decision decision =
            effectivePermissions(admin, path("/Plant/Line1"), entries);
        CHECK_FALSE(contains(decision.granted, Permission::Administer));
        // Everything else still arrives, so this is a carve-out and not a
        // blanket refusal of inherited grants.
        CHECK(contains(decision.granted, Permission::ModifyConfig));
        CHECK(contains(decision.granted, Permission::ModifyHistory));
    }

    SECTION("and is held on a subtree when written on that subtree") {
        const std::vector<AccessControlEntry> scoped{
            allow("SiteAdmins", "/Plant/Line1", fullAccess()),
        };
        CHECK(contains(effectivePermissions(who("siteadmin", {"SiteAdmins"}),
                                            path("/Plant/Line1"), scoped)
                           .granted,
                       Permission::Administer));
    }
}

// ---------------------------------------------------------------------------
// The multi-profile table - the case inmation 1.108 gets wrong
// ---------------------------------------------------------------------------

TEST_CASE("multiple profiles union, and the audit names the right one", "[access]") {
    // A realistic shape: a person picks up one profile from a directory group
    // (site-wide read), one from a team (write on their own line), and one
    // granted by name (a temporary exception). All three apply at once.
    const std::vector<AccessControlEntry> entries{
        allow("SiteReaders", "/Plant", readOnlyAccess()),
        allow("Line1Team", "/Plant/Line1", operatorAccess()),
        allow("ada-temporary", "/Plant/Line2/Mixer", Permission::WriteValue),
    };

    SECTION("holding two profiles is never worse than holding either alone") {
        const Identity both = who("ada", {"SiteReaders", "Line1Team"});
        const Decision decision =
            effectivePermissions(both, path("/Plant/Line1/Pump"), entries);

        const Decision readerOnly = effectivePermissions(
            who("ada", {"SiteReaders"}), path("/Plant/Line1/Pump"), entries);
        const Decision teamOnly = effectivePermissions(
            who("ada", {"Line1Team"}), path("/Plant/Line1/Pump"), entries);

        CHECK(contains(decision.granted, readerOnly.granted));
        CHECK(contains(decision.granted, teamOnly.granted));
        CHECK(decision.granted == (readerOnly.granted | teamOnly.granted));
    }

    SECTION("every contributing profile is recorded, not just one") {
        // THIS is the fix for the defect. An audit entry built from this
        // Decision can say "granted via SiteReaders and Line1Team" rather than
        // picking one and being wrong about it half the time.
        const Identity both = who("ada", {"SiteReaders", "Line1Team"});
        const Decision decision =
            effectivePermissions(both, path("/Plant/Line1/Pump"), entries);

        REQUIRE(decision.contributingProfiles.size() == 2);
        CHECK(decision.contributingProfiles[0] == "Line1Team");
        CHECK(decision.contributingProfiles[1] == "SiteReaders");
    }

    SECTION("a profile that grants nothing here is not recorded as contributing") {
        // ada-temporary grants on Line2 only. On a Line1 object it must not
        // appear in the audit as having had anything to do with the decision.
        const Identity all = who("ada", {"SiteReaders", "Line1Team", "ada-temporary"});
        const Decision decision =
            effectivePermissions(all, path("/Plant/Line1/Pump"), entries);

        CHECK(decision.contributingProfiles.size() == 2);
        for (const auto& profile : decision.contributingProfiles) {
            CHECK(profile != "ada-temporary");
        }
    }

    SECTION("the profile that permitted THIS operation is the one named") {
        // The heart of it. ada holds three profiles. Only Line1Team grants
        // WriteValue on a Line1 tag. An audit entry for that write must name
        // Line1Team - not SiteReaders, which also applies here and grants her
        // plenty, just not this.
        const Identity all = who("ada", {"SiteReaders", "Line1Team", "ada-temporary"});
        const Decision decision =
            check(all, path("/Plant/Line1/Pump"), Permission::WriteValue, entries);

        REQUIRE(allows(decision, Permission::WriteValue));
        REQUIRE(decision.decidedBy.has_value());
        CHECK(*decision.decidedBy == "Line1Team");
        REQUIRE(decision.decidedAt.has_value());
        CHECK(*decision.decidedAt == path("/Plant/Line1"));
    }

    SECTION("and on Line2 the same user's write is attributed to the exception") {
        // Same user, same permission, different object - and therefore a
        // different profile is responsible. A resolver that cached "ada writes
        // via Line1Team" would record this one wrong.
        const Identity all = who("ada", {"SiteReaders", "Line1Team", "ada-temporary"});
        const Decision decision =
            check(all, path("/Plant/Line2/Mixer"), Permission::WriteValue, entries);

        REQUIRE(allows(decision, Permission::WriteValue));
        REQUIRE(decision.decidedBy.has_value());
        CHECK(*decision.decidedBy == "ada-temporary");
    }

    SECTION("attribution follows the permission, not the deepest grant") {
        // The case that actually discriminates, and the reason the two sections
        // above are not enough: there, the profile granting the write was also
        // the deepest, so a resolver that simply named the deepest contributing
        // grant would have looked correct.
        //
        // Here they are deliberately opposed. SiteWriters grants WriteValue on
        // the whole plant; Line1Readers grants read-only deeper, on Line1. A
        // write to a Line1 tag is permitted ONLY by SiteWriters, even though
        // Line1Readers is the nearer grant. An audit entry naming Line1Readers
        // would be precisely inmation 1.108's defect: a plausible profile the
        // user really does hold, which did not authorise this operation.
        const std::vector<AccessControlEntry> opposed{
            allow("SiteWriters", "/Plant", Permission::WriteValue),
            allow("Line1Readers", "/Plant/Line1", readOnlyAccess()),
        };
        const Identity user = who("ada", {"SiteWriters", "Line1Readers"});

        const Decision write =
            check(user, path("/Plant/Line1/Pump"), Permission::WriteValue, opposed);
        REQUIRE(allows(write, Permission::WriteValue));
        REQUIRE(write.decidedBy.has_value());
        CHECK(*write.decidedBy == "SiteWriters");
        REQUIRE(write.decidedAt.has_value());
        CHECK(*write.decidedAt == path("/Plant"));

        // And the mirror: a read on the same object is authorised by the other
        // profile, so the same user on the same tag is attributed differently
        // depending on what they did. That is the whole point.
        const Decision read =
            check(user, path("/Plant/Line1/Pump"), Permission::ReadValue, opposed);
        REQUIRE(allows(read, Permission::ReadValue));
        REQUIRE(read.decidedBy.has_value());
        CHECK(*read.decidedBy == "Line1Readers");
    }

    SECTION(
        "a read on Line1 is attributed to whichever profile suffices, "
        "deterministically") {
        // Both profiles grant ReadValue here, so either attribution would be
        // truthful. What must not happen is a different answer on different
        // runs: this string goes into an audit record.
        const Identity all = who("ada", {"SiteReaders", "Line1Team", "ada-temporary"});
        for (int attempt = 0; attempt < 16; ++attempt) {
            const Decision decision =
                check(all, path("/Plant/Line1/Pump"), Permission::ReadValue, entries);
            REQUIRE(decision.decidedBy.has_value());
            CHECK(*decision.decidedBy == "Line1Team");
        }
    }

    SECTION("a deny for one profile is not undone by another the person holds") {
        // The case a union-only model gets wrong, and the first thing a
        // security review asks about. An exception written against the team
        // profile must survive the person also being a site reader - otherwise
        // every carve-out in the system is defeated by an extra group
        // membership nobody thought about.
        std::vector<AccessControlEntry> withDeny = entries;
        withDeny.push_back(allow("SiteWriters", "/Plant", Permission::WriteValue));
        withDeny.push_back(
            deny("Line1Team", "/Plant/Line1/CriticalValve", Permission::WriteValue));

        const Identity all = who("ada", {"SiteReaders", "Line1Team", "SiteWriters"});
        const Decision decision = check(all, path("/Plant/Line1/CriticalValve"),
                                        Permission::WriteValue, withDeny);

        CHECK_FALSE(allows(decision, Permission::WriteValue));
        CHECK(decision.deniedExplicitly);
        REQUIRE(decision.decidedBy.has_value());
        CHECK(*decision.decidedBy == "Line1Team");

        // And the rest of her access is untouched: a deny removes what it
        // names, not everything.
        CHECK(contains(decision.granted, Permission::ReadValue));
    }

    SECTION("a duplicated profile does not change the answer or double-count") {
        const Identity once = who("ada", {"Line1Team"});
        const Identity twice = who("ada", {"Line1Team", "Line1Team"});

        const Decision a = effectivePermissions(once, path("/Plant/Line1/Pump"), entries);
        const Decision b =
            effectivePermissions(twice, path("/Plant/Line1/Pump"), entries);

        CHECK(a.granted == b.granted);
        CHECK(b.contributingProfiles.size() == 1);
    }
}

TEST_CASE("two entries for one profile at one path combine", "[access]") {
    // An ordinary way to build a grant up from parts - a base role plus an
    // addition - and it must not be order-dependent.
    const std::vector<AccessControlEntry> forward{
        allow("Team", "/Plant", readOnlyAccess()),
        allow("Team", "/Plant", Permission::WriteValue),
    };
    std::vector<AccessControlEntry> reversed{forward.rbegin(), forward.rend()};

    const Identity user = who("ada", {"Team"});
    const Decision a = effectivePermissions(user, path("/Plant/Tag"), forward);
    const Decision b = effectivePermissions(user, path("/Plant/Tag"), reversed);

    CHECK(a.granted == (readOnlyAccess() | Permission::WriteValue));
    CHECK(a.granted == b.granted);
}

TEST_CASE("resolution does not depend on entry order", "[access]") {
    // A resolver that took the first match rather than the nearest would pass
    // every test above and fail this one. Worth its own case because entry
    // order is whatever MongoDB returned, which is not a guarantee.
    const std::vector<AccessControlEntry> entries{
        allow("Team", "/Plant", operatorAccess()),
        allow("Team", "/Plant/Line1", readOnlyAccess()),
        deny("Team", "/Plant/Line1/Valve", Permission::ReadHistory),
    };
    std::vector<AccessControlEntry> reversed{entries.rbegin(), entries.rend()};

    const Identity user = who("ada", {"Team"});
    for (const auto& target : {"/Plant/Other", "/Plant/Line1", "/Plant/Line1/Valve"}) {
        const Decision a = effectivePermissions(user, path(target), entries);
        const Decision b = effectivePermissions(user, path(target), reversed);
        INFO("at " << target << ": " << permissionNames(a.granted) << " vs "
                   << permissionNames(b.granted));
        CHECK(a.granted == b.granted);
    }
}
