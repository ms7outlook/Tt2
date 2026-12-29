// The ModelStore and HistoryStore contracts, as executable assertions.
//
// There are two implementations of each interface - the in-memory reference
// stores and the MongoDB backend - and they have to behave identically. Writing
// the assertions twice guarantees they eventually drift, and a drift here does
// not announce itself: it produces an archive or a model tree that is quietly
// different depending on which backend a deployment happens to use.
//
// So every rule lives here exactly once. The unit suite runs these against the
// in-memory stores in microseconds; the integration suite runs the SAME
// functions against a real MongoDB container, plus the cases only a database can
// exercise (unique-index enforcement under concurrency, change streams).
//
// Each function takes an EMPTY store and does its own setup, so a caller can
// give it a fresh in-memory instance or a just-dropped database without the two
// needing the same lifecycle.

#ifndef OTGATE_TEST_STORE_CONTRACT_HPP
#define OTGATE_TEST_STORE_CONTRACT_HPP

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "otgate/repository/history_store.hpp"
#include "otgate/repository/model_store.hpp"

namespace otgate::test {

// --- Shared fixture helpers ------------------------------------------------

/// Parse or fail the test. Paths in fixtures are literals we control, so an
/// invalid one is a bug in the test, not a case to handle.
[[nodiscard]] ObjectPath path(std::string_view text);

[[nodiscard]] Object object(ObjectKind kind, std::string_view pathText,
                            ObjectId parent = {});

/// A Connector must declare the host it runs on, so every fixture that needs one
/// goes through here rather than rediscovering that rule.
[[nodiscard]] Object connectorObject(std::string_view pathText, ObjectId parent);

/// Test timestamps are offset from a real instant (2026-01-01T00:00:00Z) rather
/// than from the Unix epoch, because the model defines nanosecond zero as "no
/// timestamp" - the same convention OPC UA uses for a null DateTime. A fixture
/// built around second zero would be testing the sentinel.
inline constexpr std::int64_t kTestEpochSeconds = 1'767'225'600;

[[nodiscard]] Timestamp at(std::int64_t second);

[[nodiscard]] repository::HistorySample sample(ObjectId id, std::int64_t second,
                                               double value,
                                               StatusCode quality = StatusCode::Good);

/// std::span cannot be built from a braced initialiser list in C++20, and
/// HistoryStore::write takes a span because a real write is always a bulk
/// operation. This keeps the tests readable without weakening that signature.
[[nodiscard]] Status writeAll(repository::HistoryStore& store,
                              const std::vector<repository::HistorySample>& samples);

/// A Core / Connector / Datasource chain - the minimum tree in which a real tag
/// can exist. Built in @p store, which must be empty.
struct Tree {
    repository::ModelStore& store;
    ObjectId core;
    ObjectId connector;
    ObjectId datasource;

    explicit Tree(repository::ModelStore& target);

    /// A SourceItem under the Datasource, not yet created.
    [[nodiscard]] Object sourceItem(std::string_view name,
                                    std::string_view address) const;
};

// --- ModelStore contract ---------------------------------------------------
//
// Each takes an empty store.

namespace contract {

void creationAssignsIdsAndVersions(repository::ModelStore& store);
void pathNamespaceStaysUnambiguous(repository::ModelStore& store);
void containmentRulesEnforcedOnCreate(repository::ModelStore& store);
void updateChangesConfigurationNotIdentity(repository::ModelStore& store);
void runtimeStateDoesNotBumpConfigVersion(repository::ModelStore& store);
void deleteRefusesToOrphanASubtree(repository::ModelStore& store);
void moveRewritesDescendantPathsAndKeepsIds(repository::ModelStore& store);
void queriesAndTraversal(repository::ModelStore& store);

// --- HistoryStore contract -------------------------------------------------

void writesAreIdempotentPerSourceTimestamp(repository::HistoryStore& store);
void rejectsSamplesItCannotPlace(repository::HistoryStore& store);
void rawReadsPageWithoutSliding(repository::HistoryStore& store);
void badSamplesAreHiddenFromTrends(repository::HistoryStore& store);
void readValueAtFindsTheHeldValue(repository::HistoryStore& store);
void aggregateReadsUseTheLeadingEdge(repository::HistoryStore& store);
void seriesInfoAndErase(repository::HistoryStore& store);

}  // namespace contract

}  // namespace otgate::test

#endif  // OTGATE_TEST_STORE_CONTRACT_HPP
