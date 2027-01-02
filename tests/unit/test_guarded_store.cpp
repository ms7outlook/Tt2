// The enforcement point.
//
// These tests exist to answer one question: can an operation reach the model
// without passing the guard? So they lean on the cases where a naive
// implementation leaks - a read that discloses existence through its error
// code, a recursive delete that stops halfway, a change-stream subscription
// that sees the whole plant, a query whose limit is applied before filtering.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "otgate/access/audit.hpp"
#include "otgate/access/effective.hpp"
#include "otgate/access/guarded_model_store.hpp"
#include "otgate/repository/memory_store.hpp"
#include "contract/store_contract.hpp"

using namespace otgate;
using namespace otgate::access;
using otgate::test::object;
using otgate::test::path;

namespace {

[[nodiscard]] AccessControlEntry allow(std::string profile, std::string_view at,
                                       Permission permissions) {
    AccessControlEntry entry;
    entry.profile = std::move(profile);
    entry.path = path(at);
    entry.permissions = permissions;
    entry.effect = AceEffect::Allow;
    return entry;
}

[[nodiscard]] AccessControlEntry deny(std::string profile, std::string_view at,
                                      Permission permissions) {
    AccessControlEntry entry = allow(std::move(profile), at, permissions);
    entry.effect = AceEffect::Deny;
    return entry;
}

/// Collects entries, and can be made to fail on demand so the
/// audit-failure-is-fatal rule can be exercised.
class RecordingAudit final : public AuditSink {
public:
    [[nodiscard]] Status record(const AuditEntry& entry) override {
        const std::lock_guard lock{mutex_};
        if (failing_) {
            return Status{StatusCode::BadOutOfService, "audit store is down"};
        }
        entries_.push_back(entry);
        return Status::ok();
    }

    [[nodiscard]] Status flush() override { return Status::ok(); }

    void failFromNowOn() {
        const std::lock_guard lock{mutex_};
        failing_ = true;
    }

    [[nodiscard]] std::vector<AuditEntry> entries() const {
        const std::lock_guard lock{mutex_};
        return entries_;
    }

    [[nodiscard]] std::size_t count() const {
        const std::lock_guard lock{mutex_};
        return entries_.size();
    }

    [[nodiscard]] std::vector<AuditEntry> forAction(AuditAction action) const {
        const std::lock_guard lock{mutex_};
        std::vector<AuditEntry> matching;
        for (const auto& entry : entries_) {
            if (entry.action == action) {
                matching.push_back(entry);
            }
        }
        return matching;
    }

private:
    mutable std::mutex mutex_;
    std::vector<AuditEntry> entries_;
    bool failing_{false};
};

/// The model the guard tests run against: a plant with two lines.
struct Fixture {
    repository::MemoryModelStore store;
    RecordingAudit audit;
    std::vector<AccessControlEntry> policy;

    ObjectId core;
    ObjectId line1;
    ObjectId line2;
    ObjectId pump;
    ObjectId valve;

    Fixture() {
        const auto made = [this](ObjectKind kind, std::string_view at, ObjectId parent) {
            const auto id = store.create(object(kind, at, parent));
            REQUIRE(id.hasValue());
            return *id;
        };
        core = made(ObjectKind::Core, "/Plant", ObjectId{});
        line1 = made(ObjectKind::Folder, "/Plant/Line1", core);
        line2 = made(ObjectKind::Folder, "/Plant/Line2", core);
        pump = made(ObjectKind::Variable, "/Plant/Line1/Pump", line1);
        valve = made(ObjectKind::Variable, "/Plant/Line1/Valve", line1);
    }

    [[nodiscard]] GuardedModelStore guardFor(std::vector<ProfileName> profiles,
                                             bool auditReads = false) {
        Identity identity;
        identity.user = "ada";
        identity.profiles = std::move(profiles);
        identity.channel = "test";

        GuardConfig config;
        config.identity = std::move(identity);
        config.auditReads = auditReads;

        return GuardedModelStore{store, audit, [this] { return policy; },
                                 [] { return Timestamp::now(); }, std::move(config)};
    }
};

}  // namespace

TEST_CASE("a caller with no grants can do nothing", "[access][guard]") {
    Fixture fixture;
    GuardedModelStore guard = fixture.guardFor({"Nobody"});

    CHECK_FALSE(guard.get(fixture.pump).hasValue());
    CHECK_FALSE(guard.getByPath(path("/Plant/Line1/Pump")).hasValue());
    CHECK_FALSE(
        guard.update(object(ObjectKind::Variable, "/Plant/Line1/Pump", fixture.line1))
            .isGood());
    CHECK_FALSE(guard.remove(fixture.pump, false).isGood());
    CHECK_FALSE(
        guard.create(object(ObjectKind::Variable, "/Plant/Line1/New", fixture.line1))
            .hasValue());

    const auto children = guard.children(fixture.line1);
    REQUIRE(children.hasValue());
    CHECK(children->empty());

    const auto exists = guard.exists(path("/Plant/Line1/Pump"));
    REQUIRE(exists.hasValue());
    CHECK_FALSE(*exists);

    // And the object is still there, so nothing was half-done.
    const auto direct = fixture.store.get(fixture.pump);
    CHECK(direct.hasValue());
}

TEST_CASE("a refused path read is indistinguishable from a missing one",
          "[access][guard]") {
    // The disclosure that matters. If a forbidden path returns
    // BadUserAccessDenied and a nonexistent one returns BadNodeIdUnknown, a
    // caller can map a plant they may not see by probing paths and reading the
    // error codes - the Browse permission would then be decorative.
    Fixture fixture;
    fixture.policy = {allow("Readers", "/Plant/Line2", readOnlyAccess())};
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    const auto forbidden = guard.getByPath(path("/Plant/Line1/Pump"));
    const auto missing = guard.getByPath(path("/Plant/Line2/NoSuchThing"));

    REQUIRE_FALSE(forbidden.hasValue());
    REQUIRE_FALSE(missing.hasValue());
    CHECK(forbidden.code() == missing.code());
    CHECK(forbidden.code() == StatusCode::BadNodeIdUnknown);
}

TEST_CASE("a read by id says plainly that it was refused", "[access][guard]") {
    // The mirror of the case above, and the reason they differ. A caller that
    // supplies an id already HAS the id, so there is nothing left to disclose,
    // and the honest error is the more useful one: an engineer debugging a
    // permissions problem needs to know it is a permissions problem.
    Fixture fixture;
    fixture.policy = {allow("Readers", "/Plant/Line2", readOnlyAccess())};
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    const auto refused = guard.get(fixture.pump);
    REQUIRE_FALSE(refused.hasValue());
    CHECK(refused.code() == StatusCode::BadUserAccessDenied);
}

TEST_CASE("reads are filtered, not failed", "[access][guard]") {
    // A subtree containing one forbidden object must still be browsable.
    // Failing the whole call would make a plant with one restricted tag
    // unusable; returning the restricted object would defeat the permission.
    Fixture fixture;
    fixture.policy = {
        allow("Readers", "/Plant", readOnlyAccess()),
        deny("Readers", "/Plant/Line1/Valve", Permission::Browse),
    };
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    SECTION("children") {
        const auto children = guard.children(fixture.line1);
        REQUIRE(children.hasValue());
        REQUIRE(children->size() == 1);
        CHECK((*children)[0].path == path("/Plant/Line1/Pump"));
    }

    SECTION("subtree") {
        const auto all = guard.subtree(path("/Plant"));
        REQUIRE(all.hasValue());
        for (const auto& found : *all) {
            CHECK(found.path != path("/Plant/Line1/Valve"));
        }
        // Four of the five: Plant, Line1, Line2, Pump.
        CHECK(all->size() == 4);
    }

    SECTION("exists answers false for what it may not see") {
        const auto hidden = guard.exists(path("/Plant/Line1/Valve"));
        REQUIRE(hidden.hasValue());
        CHECK_FALSE(*hidden);

        const auto shown = guard.exists(path("/Plant/Line1/Pump"));
        REQUIRE(shown.hasValue());
        CHECK(*shown);
    }
}

TEST_CASE("a query's limit counts what the caller may see", "[access][guard]") {
    // A limit applied before filtering returns 3 rows of 10 and looks like the
    // end of the data. The caller cannot tell the difference, so it has to be
    // applied after.
    Fixture fixture;
    fixture.policy = {
        allow("Readers", "/Plant", readOnlyAccess()),
        deny("Readers", "/Plant/Line1", Permission::Browse),
    };
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    repository::ModelQuery request;
    request.limit = 2;

    const auto found = guard.query(request);
    REQUIRE(found.hasValue());
    CHECK(found->size() == 2);
    for (const auto& object : *found) {
        CHECK_FALSE(path("/Plant/Line1").contains(object.path));
    }
}

TEST_CASE("create is authorised on the parent", "[access][guard]") {
    Fixture fixture;

    SECTION("granted on the parent, so the child can be made") {
        fixture.policy = {allow("Engineers", "/Plant/Line1", engineerAccess())};
        GuardedModelStore guard = fixture.guardFor({"Engineers"});

        const auto made = guard.create(
            object(ObjectKind::Variable, "/Plant/Line1/NewTag", fixture.line1));
        CHECK(made.hasValue());
    }

    SECTION("granted only on the child's own path, which does not exist yet") {
        // A grant written on a path that has no object is not a way to create
        // one: Create is held on the parent precisely because the object being
        // made cannot carry permissions.
        fixture.policy = {allow("Engineers", "/Plant/Line1/NewTag", engineerAccess())};
        GuardedModelStore guard = fixture.guardFor({"Engineers"});

        const auto made = guard.create(
            object(ObjectKind::Variable, "/Plant/Line1/NewTag", fixture.line1));
        REQUIRE_FALSE(made.hasValue());
        CHECK(made.code() == StatusCode::BadUserAccessDenied);
    }
}

TEST_CASE("a recursive delete is refused before anything is removed", "[access][guard]") {
    // The case a naive implementation gets wrong: check the root, start
    // deleting, hit a forbidden child, stop. The tree is then in a state nobody
    // asked for and no single operation can undo.
    Fixture fixture;
    fixture.policy = {
        allow("Engineers", "/Plant", engineerAccess()),
        deny("Engineers", "/Plant/Line1/Valve", Permission::Delete),
    };
    GuardedModelStore guard = fixture.guardFor({"Engineers"});

    const Status refused = guard.remove(fixture.line1, /*recursive=*/true);
    REQUIRE_FALSE(refused.isGood());
    CHECK(refused.code() == StatusCode::BadUserAccessDenied);

    // Nothing went: not the valve that was protected, and not the pump that was
    // not - which is the half-done state being guarded against.
    CHECK(fixture.store.get(fixture.line1).hasValue());
    CHECK(fixture.store.get(fixture.pump).hasValue());
    CHECK(fixture.store.get(fixture.valve).hasValue());
}

TEST_CASE("a move is charged at both ends", "[access][guard]") {
    // Otherwise a caller who may edit a subtree can relocate an object INTO it
    // and edit it there - authorising the edit they were refused by moving the
    // thing rather than by gaining a permission.
    Fixture fixture;
    fixture.policy = {
        allow("Engineers", "/Plant/Line1", engineerAccess()),
        allow("Engineers", "/Plant/Line2", readOnlyAccess()),
    };
    GuardedModelStore guard = fixture.guardFor({"Engineers"});

    SECTION("moving out of a subtree they may write into one they may not") {
        const Status refused = guard.move(fixture.pump, path("/Plant/Line2/Pump"));
        REQUIRE_FALSE(refused.isGood());
        CHECK(refused.code() == StatusCode::BadUserAccessDenied);
        // And it did not move.
        const auto still = fixture.store.get(fixture.pump);
        REQUIRE(still.hasValue());
        CHECK(still->path == path("/Plant/Line1/Pump"));
    }

    SECTION("a move within one authorised subtree is allowed") {
        const Status moved = guard.move(fixture.pump, path("/Plant/Line1/Renamed"));
        CHECK(moved.isGood());
    }
}

TEST_CASE("the change stream is filtered per subscriber", "[access][guard]") {
    // A Connector watching its own subtree must not be told about every edit in
    // the plant. The filter has to run inside the callback, on the
    // change-stream thread, because that is the only place it can run.
    Fixture fixture;
    fixture.policy = {allow("Line1Only", "/Plant/Line1", readOnlyAccess())};
    GuardedModelStore guard = fixture.guardFor({"Line1Only"});

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<ObjectPath> seen;

    REQUIRE(guard
                .watch([&](const repository::ModelChange& change) {
                    const std::lock_guard lock{mutex};
                    seen.push_back(change.path);
                    changed.notify_all();
                })
                .isGood());

    // Edit one object the subscriber may see and one it may not.
    REQUIRE(
        fixture.store
            .create(object(ObjectKind::Variable, "/Plant/Line1/Visible", fixture.line1))
            .hasValue());
    REQUIRE(
        fixture.store
            .create(object(ObjectKind::Variable, "/Plant/Line2/Hidden", fixture.line2))
            .hasValue());

    {
        std::unique_lock lock{mutex};
        changed.wait_for(lock, std::chrono::seconds{5}, [&] { return !seen.empty(); });
    }

    const std::lock_guard lock{mutex};
    REQUIRE_FALSE(seen.empty());
    for (const auto& notified : seen) {
        INFO("notified about " << notified.toString());
        CHECK(path("/Plant/Line1").contains(notified));
    }

    REQUIRE(guard.unwatch().isGood());
}

TEST_CASE("the audit trail records what happened and who authorised it",
          "[access][guard]") {
    Fixture fixture;
    fixture.policy = {
        allow("SiteWriters", "/Plant", Permission::ModifyConfig),
        allow("Line1Readers", "/Plant/Line1", readOnlyAccess()),
    };
    GuardedModelStore guard = fixture.guardFor({"SiteWriters", "Line1Readers"});

    SECTION("a permitted write names the profile that permitted it") {
        Object edited = object(ObjectKind::Variable, "/Plant/Line1/Pump", fixture.line1);
        edited.id = fixture.pump;
        REQUIRE(guard.update(edited).isGood());

        const auto updates = fixture.audit.forAction(AuditAction::Update);
        REQUIRE(updates.size() == 1);
        const AuditEntry& entry = updates[0];

        CHECK(entry.permitted);
        CHECK(entry.user == "ada");
        CHECK(entry.path == path("/Plant/Line1/Pump"));
        CHECK(entry.required == Permission::ModifyConfig);
        CHECK(entry.at.hasValue());

        // The important one. Both profiles apply here and Line1Readers is the
        // NEARER grant, but only SiteWriters authorises a configuration change.
        // Naming Line1Readers would be inmation 1.108's defect.
        REQUIRE(entry.decidedBy.has_value());
        CHECK(*entry.decidedBy == "SiteWriters");

        // And every contributing profile is there, so a reviewer sees the whole
        // picture rather than one guess.
        REQUIRE(entry.contributingProfiles.size() == 2);
    }

    SECTION("a refused attempt is recorded, not silenced") {
        // The question asked after an incident is "did anybody try", and a
        // trail of successes cannot answer it.
        GuardedModelStore reader = fixture.guardFor({"Line1Readers"});
        Object edited = object(ObjectKind::Variable, "/Plant/Line1/Pump", fixture.line1);
        edited.id = fixture.pump;
        REQUIRE_FALSE(reader.update(edited).isGood());

        const auto updates = fixture.audit.forAction(AuditAction::Update);
        REQUIRE(updates.size() == 1);
        CHECK_FALSE(updates[0].permitted);
        CHECK(updates[0].user == "ada");
        CHECK(reader.refusals() == 1);
    }

    SECTION("a permitted operation that then fails is not recorded as a refusal") {
        // Different events, and an audit trail that conflates them sends an
        // investigation the wrong way. Here the permission is held but the
        // object does not exist.
        Object missing =
            object(ObjectKind::Variable, "/Plant/Line1/Ghost", fixture.line1);
        missing.id = ObjectId{9999};
        const Status failed = guard.update(missing);
        REQUIRE_FALSE(failed.isGood());
        CHECK(failed.code() != StatusCode::BadUserAccessDenied);

        const auto updates = fixture.audit.forAction(AuditAction::Update);
        REQUIRE(updates.size() == 1);
        CHECK(updates[0].permitted);
        CHECK(updates[0].outcome != StatusCode::Good);
    }

    SECTION("reads are not audited by default, and are when asked for") {
        CHECK(fixture.audit.count() == 0);
        static_cast<void>(guard.get(fixture.pump));
        CHECK(fixture.audit.count() == 0);

        GuardedModelStore audited =
            fixture.guardFor({"Line1Readers"}, /*auditReads=*/true);
        static_cast<void>(audited.get(fixture.pump));
        CHECK(fixture.audit.count() == 1);
    }
}

TEST_CASE("a refused write leaves the model untouched", "[access][guard]") {
    // Belt and braces on the ordering: the permission check has to happen
    // before the inner store is called, not after.
    Fixture fixture;
    fixture.policy = {allow("Readers", "/Plant", readOnlyAccess())};
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    Object edited = object(ObjectKind::Variable, "/Plant/Line1/Pump", fixture.line1);
    edited.id = fixture.pump;
    edited.description = "changed by somebody who may not";
    REQUIRE_FALSE(guard.update(edited).isGood());

    const auto stored = fixture.store.get(fixture.pump);
    REQUIRE(stored.hasValue());
    CHECK(stored->description.empty());
}

TEST_CASE("permissionsFor reports without performing", "[access][guard]") {
    // What the UI uses to grey out what a user may not do, rather than letting
    // them try and be refused. It must not audit, or opening a tree view would
    // write an entry per node.
    Fixture fixture;
    fixture.policy = {allow("Readers", "/Plant/Line1", readOnlyAccess())};
    GuardedModelStore guard = fixture.guardFor({"Readers"});

    const Decision here = guard.permissionsFor(path("/Plant/Line1/Pump"));
    CHECK(here.granted == readOnlyAccess());

    const Decision elsewhere = guard.permissionsFor(path("/Plant/Line2"));
    CHECK(elsewhere.granted == Permission::None);

    CHECK(fixture.audit.count() == 0);
    CHECK(guard.refusals() == 0);
}
