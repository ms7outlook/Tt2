// The in-memory ModelStore and HistoryStore.
//
// The contract assertions themselves live in tests/contract/store_contract.cpp
// and are shared with the integration suite, which runs the same functions
// against a real MongoDB container. Writing them twice would guarantee the two
// backends eventually drift, and a drift there is invisible: it produces a model
// tree or an archive that is quietly different depending on which backend a
// deployment happens to use.
//
// What is left here is what is genuinely specific to the in-memory
// implementation: synchronous change delivery, and its own accounting.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "otgate/repository/memory_store.hpp"
#include "contract/store_contract.hpp"

using namespace otgate;
using namespace otgate::repository;
using otgate::test::connectorObject;
using otgate::test::object;
using otgate::test::path;
namespace contract = otgate::test::contract;

// ---------------------------------------------------------------------------
// The shared contract
// ---------------------------------------------------------------------------

#define OTGATE_MODEL_CONTRACT_CASE(name, fn)                              \
    TEST_CASE("memory model store: " name, "[unit][repository][model]") { \
        MemoryModelStore store;                                           \
        contract::fn(store);                                              \
    }

OTGATE_MODEL_CONTRACT_CASE("creating objects assigns ids and versions",
                           creationAssignsIdsAndVersions)
OTGATE_MODEL_CONTRACT_CASE("the path namespace stays unambiguous",
                           pathNamespaceStaysUnambiguous)
OTGATE_MODEL_CONTRACT_CASE("containment rules are enforced on create",
                           containmentRulesEnforcedOnCreate)
OTGATE_MODEL_CONTRACT_CASE("update changes configuration but not identity",
                           updateChangesConfigurationNotIdentity)
OTGATE_MODEL_CONTRACT_CASE("runtime state does not bump configVersion",
                           runtimeStateDoesNotBumpConfigVersion)
OTGATE_MODEL_CONTRACT_CASE("delete refuses to orphan a subtree",
                           deleteRefusesToOrphanASubtree)
OTGATE_MODEL_CONTRACT_CASE("move rewrites descendant paths and keeps ids",
                           moveRewritesDescendantPathsAndKeepsIds)
OTGATE_MODEL_CONTRACT_CASE("queries and traversal", queriesAndTraversal)

#undef OTGATE_MODEL_CONTRACT_CASE

#define OTGATE_HISTORY_CONTRACT_CASE(name, fn)                                \
    TEST_CASE("memory history store: " name, "[unit][repository][history]") { \
        MemoryHistoryStore store;                                             \
        contract::fn(store);                                                  \
    }

OTGATE_HISTORY_CONTRACT_CASE("writes are idempotent per source timestamp",
                             writesAreIdempotentPerSourceTimestamp)
OTGATE_HISTORY_CONTRACT_CASE("samples it cannot place are rejected",
                             rejectsSamplesItCannotPlace)
OTGATE_HISTORY_CONTRACT_CASE("raw reads page without sliding", rawReadsPageWithoutSliding)
OTGATE_HISTORY_CONTRACT_CASE("bad samples are hidden from trends",
                             badSamplesAreHiddenFromTrends)
OTGATE_HISTORY_CONTRACT_CASE("readValueAt finds the held value",
                             readValueAtFindsTheHeldValue)
OTGATE_HISTORY_CONTRACT_CASE("aggregate reads use the leading edge",
                             aggregateReadsUseTheLeadingEdge)
OTGATE_HISTORY_CONTRACT_CASE("series info and erase", seriesInfoAndErase)

#undef OTGATE_HISTORY_CONTRACT_CASE

// ---------------------------------------------------------------------------
// Behaviour specific to the in-memory model store
// ---------------------------------------------------------------------------

TEST_CASE("the in-memory store delivers changes synchronously",
          "[unit][repository][model]") {
    // The MongoDB backend delivers the same changes off a change stream, which
    // is asynchronous and therefore tested differently; here delivery has
    // already happened by the time the call returns, which is what lets the Core
    // be tested without any waiting at all.
    MemoryModelStore store;
    std::vector<ModelChange> seen;
    REQUIRE(
        store.watch([&](const ModelChange& change) { seen.push_back(change); }).isGood());

    SECTION("a second watcher is refused rather than silently replacing the first") {
        REQUIRE(store.watch([](const ModelChange&) {}).code() ==
                StatusCode::BadInvalidState);
    }

    SECTION("an empty callback is refused") {
        MemoryModelStore other;
        REQUIRE(other.watch({}).code() == StatusCode::BadInvalidArgument);
    }

    SECTION("create, update and delete are all reported") {
        const auto core = store.create(object(ObjectKind::Core, "/C"));
        REQUIRE(core.hasValue());
        REQUIRE(seen.size() == 1);
        REQUIRE(seen[0].type == ChangeType::Created);
        REQUIRE(seen[0].objectId == *core);
        REQUIRE(seen[0].object.has_value());
        REQUIRE(seen[0].configVersion == 1);

        auto obj = store.get(*core);
        REQUIRE(obj.hasValue());
        obj->description = "edited";
        REQUIRE(store.update(*obj).isGood());
        REQUIRE(seen.size() == 2);
        REQUIRE(seen[1].type == ChangeType::Updated);
        REQUIRE(seen[1].configVersion == 2);

        REQUIRE(store.remove(*core, false).isGood());
        REQUIRE(seen.size() == 3);
        REQUIRE(seen[2].type == ChangeType::Deleted);
        REQUIRE_FALSE(seen[2].object.has_value());  // nothing left to describe
    }

    SECTION("a recursive delete reports children before their parent") {
        const auto core = store.create(object(ObjectKind::Core, "/C"));
        REQUIRE(core.hasValue());
        const auto conn = store.create(connectorObject("/C/Conn", *core));
        REQUIRE(conn.hasValue());
        seen.clear();

        REQUIRE(store.remove(*core, true).isGood());
        REQUIRE(seen.size() == 2);
        // A watcher must never see a parent vanish while its children remain.
        REQUIRE(seen[0].objectId == *conn);
        REQUIRE(seen[1].objectId == *core);
    }

    SECTION("a move reports every path that changed") {
        const auto core = store.create(object(ObjectKind::Core, "/C"));
        REQUIRE(core.hasValue());
        REQUIRE(store.create(connectorObject("/C/Conn", *core)).hasValue());
        seen.clear();

        REQUIRE(store.move(*core, path("/Renamed")).isGood());
        REQUIRE(seen.size() == 2);
        for (const auto& change : seen) {
            REQUIRE(change.type == ChangeType::Updated);
        }
    }

    SECTION("unwatch stops delivery") {
        REQUIRE(store.unwatch().isGood());
        REQUIRE(store.create(object(ObjectKind::Core, "/C")).hasValue());
        REQUIRE(seen.empty());
    }

    SECTION("state changes reach watchers without bumping configVersion") {
        // The UI tree shows object state, so a watcher has to hear about it; a
        // Connector keyed on configVersion correctly treats it as nothing to
        // re-apply.
        const auto core = store.create(object(ObjectKind::Core, "/C"));
        REQUIRE(core.hasValue());
        seen.clear();

        REQUIRE(store.setState(*core, ObjectState::Operational, "").isGood());
        REQUIRE(seen.size() == 1);
        REQUIRE(seen[0].type == ChangeType::Updated);
        REQUIRE(seen[0].configVersion == 1);  // unchanged by the state write
    }
}

TEST_CASE("the in-memory history store reports its own size",
          "[unit][repository][history]") {
    MemoryHistoryStore store;
    REQUIRE(store.sampleCount() == 0);
    REQUIRE(otgate::test::writeAll(store, {otgate::test::sample(ObjectId{1}, 1, 1.0),
                                           otgate::test::sample(ObjectId{2}, 1, 2.0)})
                .isGood());
    REQUIRE(store.sampleCount() == 2);
    store.clear();
    REQUIRE(store.sampleCount() == 0);
}
