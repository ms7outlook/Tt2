// The MongoDB repository, against a real database.
//
// The bulk of this file is the SAME contract functions the unit suite runs
// against the in-memory reference stores. That is the point: two
// implementations of one interface drift unless something holds them to the
// same assertions, and a drift in a historian is invisible - it yields an
// archive that is quietly different depending on which backend is deployed.
//
// What is added here is everything a reference implementation cannot check:
// the unique index actually rejecting a duplicate path, a store-and-forward
// replay of an overlapping batch landing as a no-op in the database itself,
// BSON round-tripping of every Variant type, and change streams.
//
// Requires a MongoDB replica set. Start it with:
//     docker compose -f deploy/compose/docker-compose.yml up -d mongodb
// Override the URI with OTGATE_TEST_MONGO_URI.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "otgate/repository/mongo_store.hpp"
#include "contract/store_contract.hpp"

using namespace otgate;
using namespace otgate::repository;
using Catch::Approx;
using otgate::test::at;
using otgate::test::connectorObject;
using otgate::test::object;
using otgate::test::path;
using otgate::test::sample;
using otgate::test::writeAll;
namespace contract = otgate::test::contract;

namespace {

[[nodiscard]] MongoConfig testConfig() {
    MongoConfig config;
    // Read once during test setup, before any worker thread exists, and there
    // is no portable thread-safe getenv.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* uri = std::getenv("OTGATE_TEST_MONGO_URI"); uri != nullptr) {
        config.uri = uri;
    }
    // A separate database from any real deployment: these tests drop everything
    // before each case.
    config.database = "otgate_test";
    return config;
}

/// One repository per process, dropped clean before each test case.
///
/// Opening a connection pool per case would dominate the runtime and would also
/// stop the change-stream tests from being representative - a real Core holds
/// one pool for the life of the process.
[[nodiscard]] MongoRepository& sharedRepository() {
    static const std::unique_ptr<MongoRepository> kInstance = [] {
        auto opened = MongoRepository::open(testConfig());
        if (!opened) {
            FAIL("cannot reach MongoDB (" << opened.status().toString()
                                          << "); start it with: docker compose -f "
                                             "deploy/compose/docker-compose.yml up -d "
                                             "mongodb");
        }
        return std::move(opened).value();
    }();
    return *kInstance;
}

[[nodiscard]] MongoRepository& freshRepository() {
    auto& repo = sharedRepository();
    REQUIRE(repo.dropAll().isGood());
    return repo;
}

/// Wait for a predicate, polling. Change streams are asynchronous by nature;
/// a fixed sleep would either be flaky or slow, and this is neither.
///
/// 30 seconds, matching kSettleTimeout in the Connector suite. It is a ceiling,
/// not a sleep - a healthy change stream satisfies the predicate in single-digit
/// milliseconds and the test returns immediately - so the only thing a longer
/// ceiling costs is the wall time of a genuine failure. 10 seconds was not
/// enough on a machine whose cores were all busy: a replica-set change stream
/// round-trips through the oplog, and under that load "model changes reach a
/// watcher" failed once and passed on re-run, which is a starved mongod rather
/// than anything this asserts.
template<typename Predicate>
[[nodiscard]] bool waitFor(Predicate predicate,
                           std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    return predicate();
}

}  // namespace

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

TEST_CASE("the repository connects and reports its capabilities",
          "[integration][repository]") {
    auto& repo = sharedRepository();
    REQUIRE(repo.ping().isGood());

    // Reported rather than assumed: whether this is a replica set decides
    // whether Connectors get live config pushes or have to poll configVersion,
    // and a deployment that silently fell back to polling would look fine until
    // an engineer wondered why an edit took a minute to reach the plant.
    INFO("change streams available: " << repo.supportsChangeStreams());
    REQUIRE(repo.supportsChangeStreams());
}

TEST_CASE("an unreachable server fails at open, not at first use",
          "[integration][repository]") {
    // A misconfigured URI must surface as a startup failure rather than as a
    // confusing error during the first plant read.
    MongoConfig config;
    config.uri = "mongodb://127.0.0.1:1/?serverSelectionTimeoutMS=500";
    config.database = "otgate_test";
    const auto opened = MongoRepository::open(config);
    REQUIRE_FALSE(opened.hasValue());
}

// ---------------------------------------------------------------------------
// The shared contract, against MongoDB
// ---------------------------------------------------------------------------

#define OTGATE_MONGO_MODEL_CASE(name, fn)                                       \
    TEST_CASE("mongo model store: " name, "[integration][repository][model]") { \
        contract::fn(freshRepository().model());                                \
    }

OTGATE_MONGO_MODEL_CASE("creating objects assigns ids and versions",
                        creationAssignsIdsAndVersions)
OTGATE_MONGO_MODEL_CASE("the path namespace stays unambiguous",
                        pathNamespaceStaysUnambiguous)
OTGATE_MONGO_MODEL_CASE("containment rules are enforced on create",
                        containmentRulesEnforcedOnCreate)
OTGATE_MONGO_MODEL_CASE("update changes configuration but not identity",
                        updateChangesConfigurationNotIdentity)
OTGATE_MONGO_MODEL_CASE("runtime state does not bump configVersion",
                        runtimeStateDoesNotBumpConfigVersion)
OTGATE_MONGO_MODEL_CASE("delete refuses to orphan a subtree",
                        deleteRefusesToOrphanASubtree)
OTGATE_MONGO_MODEL_CASE("move rewrites descendant paths and keeps ids",
                        moveRewritesDescendantPathsAndKeepsIds)
OTGATE_MONGO_MODEL_CASE("queries and traversal", queriesAndTraversal)

#undef OTGATE_MONGO_MODEL_CASE

#define OTGATE_MONGO_HISTORY_CASE(name, fn)                                         \
    TEST_CASE("mongo history store: " name, "[integration][repository][history]") { \
        contract::fn(freshRepository().history());                                  \
    }

OTGATE_MONGO_HISTORY_CASE("writes are idempotent per source timestamp",
                          writesAreIdempotentPerSourceTimestamp)
OTGATE_MONGO_HISTORY_CASE("samples it cannot place are rejected",
                          rejectsSamplesItCannotPlace)
OTGATE_MONGO_HISTORY_CASE("raw reads page without sliding", rawReadsPageWithoutSliding)
OTGATE_MONGO_HISTORY_CASE("bad samples are hidden from trends",
                          badSamplesAreHiddenFromTrends)
OTGATE_MONGO_HISTORY_CASE("readValueAt finds the held value",
                          readValueAtFindsTheHeldValue)
OTGATE_MONGO_HISTORY_CASE("aggregate reads use the leading edge",
                          aggregateReadsUseTheLeadingEdge)
OTGATE_MONGO_HISTORY_CASE("series info and erase", seriesInfoAndErase)

#undef OTGATE_MONGO_HISTORY_CASE

// ---------------------------------------------------------------------------
// What only a real database can check
// ---------------------------------------------------------------------------

TEST_CASE("the unique path index is the authority, not the lookup",
          "[integration][repository][model]") {
    // create() checks for an existing path before inserting, but two Cores
    // creating the same path concurrently both pass that check. The unique index
    // is what actually decides, and it has to surface as BadAlreadyExists rather
    // than as a raw driver error.
    auto& store = freshRepository().model();
    const auto core = store.create(object(ObjectKind::Core, "/Core1"));
    REQUIRE(core.hasValue());

    constexpr int kThreads = 8;
    std::atomic<int> created{0};
    std::atomic<int> rejected{0};
    std::atomic<int> other{0};
    std::vector<std::thread> racers;
    racers.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        racers.emplace_back([&] {
            const auto result = store.create(connectorObject("/Core1/Contended", *core));
            if (result) {
                ++created;
            } else if (result.code() == StatusCode::BadAlreadyExists) {
                ++rejected;
            } else {
                ++other;
            }
        });
    }
    for (auto& racer : racers) {
        racer.join();
    }

    INFO("created=" << created << " rejected=" << rejected << " other=" << other);
    REQUIRE(created == 1);
    REQUIRE(other == 0);
    REQUIRE(rejected == kThreads - 1);

    // And exactly one object exists at that path afterwards.
    const auto found = store.getByPath(path("/Core1/Contended"));
    REQUIRE(found.hasValue());
}

TEST_CASE("object ids are allocated without collision under concurrency",
          "[integration][repository][model]") {
    // The id allocator is a findOneAndUpdate $inc on one counters document
    // precisely so two Cores cannot hand out the same id - which would graft one
    // tag's history onto another.
    auto& store = freshRepository().model();
    const auto core = store.create(object(ObjectKind::Core, "/Core1"));
    REQUIRE(core.hasValue());

    constexpr int kThreads = 8;
    std::mutex mutex;
    std::vector<ObjectId> ids;
    std::vector<std::thread> racers;
    racers.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        racers.emplace_back([&, i] {
            const auto result =
                store.create(connectorObject("/Core1/Conn" + std::to_string(i), *core));
            if (result) {
                const std::lock_guard lock{mutex};
                ids.push_back(*result);
            }
        });
    }
    for (auto& racer : racers) {
        racer.join();
    }

    REQUIRE(ids.size() == kThreads);
    std::ranges::sort(ids);
    REQUIRE(std::ranges::adjacent_find(ids) == ids.end());
}

TEST_CASE("a replayed overlapping batch lands as a no-op in the database",
          "[integration][repository][history]") {
    // The shape a Connector actually produces after a reconnect: it resends the
    // tail of what it already sent, because it cannot know how much landed. The
    // composite _id makes that an insert conflict the write path absorbs.
    auto& store = freshRepository().history();
    const ObjectId tag{42};

    std::vector<HistorySample> first;
    first.reserve(200);
    for (std::int64_t i = 0; i < 200; ++i) {
        first.push_back(sample(tag, i, static_cast<double>(i)));
    }
    REQUIRE(writeAll(store, first).isGood());

    // Replay the last 50 plus 50 new ones, as a store-and-forward buffer would.
    std::vector<HistorySample> replay;
    replay.reserve(100);
    for (std::int64_t i = 150; i < 250; ++i) {
        replay.push_back(sample(tag, i, static_cast<double>(i)));
    }
    REQUIRE(writeAll(store, replay).isGood());

    const auto info = store.seriesInfo(tag);
    REQUIRE(info.hasValue());
    REQUIRE(info->sampleCount == 250);
    REQUIRE(info->firstSample == at(0));
    REQUIRE(info->lastSample == at(249));
}

TEST_CASE("sub-millisecond timestamps survive the round trip",
          "[integration][repository][history]") {
    // BSON Date is millisecond-resolution. Two fast signals truncated to the
    // millisecond cannot be correlated afterwards, and the truncation leaves no
    // trace, so the remainder is persisted alongside the Date.
    auto& store = freshRepository().history();
    const ObjectId tag{43};

    const Timestamp base = at(1000);
    std::vector<HistorySample> samples;
    for (const std::int64_t nanos : {0, 1, 250'000, 999'999}) {
        VQT vqt;
        vqt.value = Variant::fromDouble(static_cast<double>(nanos));
        vqt.quality = StatusCode::Good;
        vqt.sourceTime = base + std::chrono::nanoseconds{nanos};
        vqt.serverTime = vqt.sourceTime;
        samples.push_back(HistorySample{tag, vqt});
    }
    REQUIRE(writeAll(store, samples).isGood());

    // Four distinct samples inside ONE millisecond: if the remainder were lost
    // they would collide on the composite _id and three would vanish.
    const auto info = store.seriesInfo(tag);
    REQUIRE(info.hasValue());
    REQUIRE(info->sampleCount == 4);

    RawQuery q;
    q.objectId = tag;
    q.range = TimeRange{base, base + std::chrono::milliseconds{1}};
    const auto page = store.readRaw(q);
    REQUIRE(page.hasValue());
    REQUIRE(page->samples.size() == 4);
    for (std::size_t i = 0; i < page->samples.size(); ++i) {
        const auto& s = page->samples[i];
        REQUIRE(s.vqt.sourceTime == samples[i].vqt.sourceTime);
        REQUIRE(s.vqt.sourceTime.subMillisecondNanos() ==
                samples[i].vqt.sourceTime.subMillisecondNanos());
    }

    // The exact-bound narrowing has to hold at a sub-millisecond boundary too:
    // asking from base+1ns must exclude the sample at base.
    q.range = TimeRange{base + std::chrono::nanoseconds{1},
                        base + std::chrono::milliseconds{1}};
    const auto narrowed = store.readRaw(q);
    REQUIRE(narrowed.hasValue());
    REQUIRE(narrowed->samples.size() == 3);
}

TEST_CASE("erase never deletes outside the requested range",
          "[integration][repository][history]") {
    // The stored date is millisecond-resolution, so a range whose bounds fall
    // mid-millisecond cannot be honoured exactly. Deleting slightly less than
    // asked is recoverable; deleting a sample the operator did not ask about is
    // not, so the range rounds inward.
    auto& store = freshRepository().history();
    const ObjectId tag{44};
    const Timestamp base = at(2000);

    std::vector<HistorySample> samples;
    for (const std::int64_t nanos : {0, 500'000}) {
        VQT vqt;
        vqt.value = Variant::fromDouble(1.0);
        vqt.quality = StatusCode::Good;
        vqt.sourceTime = base + std::chrono::nanoseconds{nanos};
        vqt.serverTime = vqt.sourceTime;
        samples.push_back(HistorySample{tag, vqt});
    }
    REQUIRE(writeAll(store, samples).isGood());

    // A range starting mid-millisecond: rounding outward would take the sample
    // at `base`, which is before the range.
    REQUIRE(store
                .erase(tag, TimeRange{base + std::chrono::nanoseconds{250'000},
                                      base + std::chrono::milliseconds{1}})
                .isGood());
    const auto info = store.seriesInfo(tag);
    REQUIRE(info.hasValue());
    REQUIRE(info->sampleCount == 2);  // nothing outside the range was touched
}

TEST_CASE("every Variant type round-trips through BSON",
          "[integration][repository][model]") {
    // The codec is where a mistake does not crash: it stores a value that reads
    // back as a different type, or as a plausible wrong number, and nothing
    // notices until someone correlates two signals months later.
    auto& store = freshRepository().model();
    const auto core = store.create(object(ObjectKind::Core, "/Core1"));
    REQUIRE(core.hasValue());

    auto holder = object(ObjectKind::Variable, "/Core1/Values", *core);
    holder.setProperty("boolean", Variant::fromBool(true));
    holder.setProperty("sbyte", Variant::fromSByte(-128));
    holder.setProperty("byte", Variant::fromByte(255));
    holder.setProperty("int16", Variant::fromInt16(-32768));
    holder.setProperty("uint16", Variant::fromUInt16(65535));
    holder.setProperty("int32", Variant::fromInt32(-2147483648));
    holder.setProperty("uint32", Variant::fromUInt32(4294967295U));
    holder.setProperty("int64", Variant::fromInt64(-9223372036854775807LL - 1));
    // Above int64's maximum. Stored as a bit pattern with the declared type
    // alongside it, because double loses precision past 2^53 and a 64-bit
    // counter that has wrapped must not come back as a different number.
    holder.setProperty("uint64", Variant::fromUInt64(18446744073709551615ULL));
    holder.setProperty("float", Variant::fromFloat(1.5F));
    holder.setProperty("double", Variant::fromDouble(std::numbers::pi));
    holder.setProperty("string", Variant::fromString("ventil öffnen · 弁を開く"));
    holder.setProperty("datetime",
                       Variant::fromDateTime(at(12345) + std::chrono::nanoseconds{777}));
    holder.setProperty(
        "bytestring", Variant::fromByteString(
                          ByteString{std::byte{0x00}, std::byte{0xFF}, std::byte{0x7F}}));
    holder.setProperty("table", Variant::fromTable(R"({"rows":[{"a":1}]})"));
    holder.setProperty("boolArray", Variant::fromBoolArray({true, false, true}));
    holder.setProperty("intArray", Variant::fromInt64Array({-1, 0, 1}, DataType::Int32));
    holder.setProperty("uintArray",
                       Variant::fromUInt64Array({0, 65535}, DataType::UInt16));
    holder.setProperty("doubleArray", Variant::fromDoubleArray({1.0, -2.5}));
    holder.setProperty("stringArray", Variant::fromStringArray({"a", "b"}));
    holder.setProperty("dateArray", Variant::fromDateTimeArray({at(1), at(2)}));

    const auto id = store.create(holder);
    REQUIRE(id.hasValue());

    const auto reread = store.get(*id);
    REQUIRE(reread.hasValue());
    REQUIRE(reread->properties.size() == holder.properties.size());

    for (const auto& [key, original] : holder.properties) {
        INFO("property " << key);
        const Variant* stored = reread->property(key);
        REQUIRE(stored != nullptr);
        // Both the declared type and the value, because the declared type is what
        // the northbound OPC UA server publishes: losing it would advertise
        // UInt64 where the device has a UInt16.
        REQUIRE(stored->type() == original.type());
        REQUIRE(stored->isArray() == original.isArray());
        REQUIRE(*stored == original);
    }

    SECTION("a null property stays null rather than becoming a zero") {
        auto withNull = *reread;
        withNull.setProperty("absent", Variant{});
        REQUIRE(store.update(withNull).isGood());

        const auto again = store.get(*id);
        REQUIRE(again.hasValue());
        const Variant* stored = again->property("absent");
        REQUIRE(stored != nullptr);
        REQUIRE(stored->isNull());
    }
}

TEST_CASE("a VQT survives the archive intact", "[integration][repository][history]") {
    auto& store = freshRepository().history();
    const ObjectId tag{45};

    VQT vqt;
    vqt.value = Variant::fromUInt16(40123);
    vqt.quality = StatusCode::UncertainLastUsableValue;
    vqt.sourceTime = at(500) + std::chrono::nanoseconds{123'456};
    // Deliberately different from sourceTime: without both you cannot tell a
    // late-arriving store-and-forward batch from live data.
    vqt.serverTime = at(530);
    REQUIRE(writeAll(store, {HistorySample{tag, vqt}}).isGood());

    RawQuery q;
    q.objectId = tag;
    q.range = TimeRange{at(0), at(1000)};
    const auto page = store.readRaw(q);
    REQUIRE(page.hasValue());
    REQUIRE(page->samples.size() == 1);

    const auto& stored = page->samples[0].vqt;
    REQUIRE(stored.value.type() == DataType::UInt16);
    REQUIRE(stored.value.asUInt64() == 40123);
    REQUIRE(stored.quality == StatusCode::UncertainLastUsableValue);
    REQUIRE(stored.sourceTime == vqt.sourceTime);
    REQUIRE(stored.serverTime == vqt.serverTime);
}

// ---------------------------------------------------------------------------
// Change streams
// ---------------------------------------------------------------------------

TEST_CASE("model changes reach a watcher", "[integration][repository][model]") {
    // This is how a Core pushes configuration deltas to its Connectors. A
    // Connector is zero-configuration by design, so every edit an engineer makes
    // has to reach the plant floor through this path.
    auto& repo = freshRepository();
    auto& store = repo.model();

    std::mutex mutex;
    std::vector<ModelChange> seen;
    REQUIRE(store
                .watch([&](const ModelChange& change) {
                    const std::lock_guard lock{mutex};
                    seen.push_back(change);
                })
                .isGood());

    const auto count = [&] {
        const std::lock_guard lock{mutex};
        return seen.size();
    };
    const auto snapshot = [&] {
        const std::lock_guard lock{mutex};
        return seen;
    };

    const auto core = store.create(object(ObjectKind::Core, "/Core1"));
    REQUIRE(core.hasValue());
    REQUIRE(waitFor([&] { return count() >= 1; }));
    {
        const auto events = snapshot();
        REQUIRE(events[0].type == ChangeType::Created);
        REQUIRE(events[0].objectId == *core);
        REQUIRE(events[0].object.has_value());
        REQUIRE(events[0].path == path("/Core1"));
        REQUIRE(events[0].configVersion == 1);
    }

    auto edited = store.get(*core);
    REQUIRE(edited.hasValue());
    edited->description = "edited";
    REQUIRE(store.update(*edited).isGood());
    REQUIRE(waitFor([&] { return count() >= 2; }));
    {
        const auto events = snapshot();
        REQUIRE(events[1].type == ChangeType::Updated);
        // updateLookup is requested on the stream, so an update carries the whole
        // object - a Connector cannot re-apply a configuration from a field diff.
        REQUIRE(events[1].object.has_value());
        REQUIRE(events[1].object->description == "edited");
        REQUIRE(events[1].configVersion == 2);
    }

    REQUIRE(store.remove(*core, false).isGood());
    REQUIRE(waitFor([&] { return count() >= 3; }));
    {
        const auto events = snapshot();
        REQUIRE(events[2].type == ChangeType::Deleted);
        REQUIRE(events[2].objectId == *core);
    }

    REQUIRE(store.unwatch().isGood());

    SECTION("a second watcher is refused rather than silently replacing the first") {
        REQUIRE(store.watch([](const ModelChange&) {}).isGood());
        REQUIRE(store.watch([](const ModelChange&) {}).code() ==
                StatusCode::BadInvalidState);
        REQUIRE(store.unwatch().isGood());
    }
}

TEST_CASE("unwatch stops delivery and the watcher thread",
          "[integration][repository][model]") {
    auto& store = freshRepository().model();

    std::atomic<int> delivered{0};
    REQUIRE(store.watch([&](const ModelChange&) { ++delivered; }).isGood());
    REQUIRE(store.create(object(ObjectKind::Core, "/Core1")).hasValue());
    REQUIRE(waitFor([&] { return delivered.load() >= 1; }));

    REQUIRE(store.unwatch().isGood());
    const int before = delivered.load();
    REQUIRE(store.create(object(ObjectKind::Core, "/Core2")).hasValue());
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    REQUIRE(delivered.load() == before);

    // Idempotent, because a Core may unwatch on its way down after already
    // having done so on a reconfiguration.
    REQUIRE(store.unwatch().isGood());
}
