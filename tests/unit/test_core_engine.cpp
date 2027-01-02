// The Core's logic, without a Core.
//
// Deadband, the ack tracker, the value cache and the write router are all
// deliberately free of transport and database, so they are tested here with
// nothing running. The ack-ordering section is the one that matters most: it is
// the only place in the system where a single off-by-one silently loses
// archived data, and the integration suite cannot provoke the out-of-order
// completions that expose it.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "otgate/core/deadband.hpp"
#include "otgate/core/ingest.hpp"
#include "otgate/core/value_cache.hpp"
#include "otgate/core/write_router.hpp"
#include "otgate/model/properties.hpp"

using otgate::DataType;
using otgate::Object;
using otgate::ObjectId;
using otgate::ObjectKind;
using otgate::Result;
using otgate::Status;
using otgate::StatusCode;
using otgate::Timestamp;
using otgate::Variant;
using otgate::VQT;
using otgate::core::AckTracker;
using otgate::core::ArchivePolicy;
using otgate::core::archivePolicyOf;
using otgate::core::DeadbandFilter;
using otgate::core::parseDeadbandMode;
using otgate::core::ValueCache;
using otgate::core::WriteRouter;
using otgate::core::WriteTarget;

namespace {

constexpr ObjectId kTag{42};

/// Timestamps are built from a non-zero base. Timestamp treats zero as "no
/// value" - a deliberate alignment with OPC UA, where DateTime 0 is null - so a
/// sample at offset 0 would carry an ABSENT source time, and every heartbeat
/// test would then be exercising the missing-timestamp path instead of the one
/// it names.
constexpr std::int64_t kBaseNs = 1'700'000'000LL * 1'000'000'000LL;

[[nodiscard]] Timestamp atMs(std::int64_t offsetMs) {
    return Timestamp{std::chrono::nanoseconds{kBaseNs + (offsetMs * 1'000'000)}};
}

/// A VQT at a given millisecond offset, so the heartbeat tests can advance time
/// without sleeping.
[[nodiscard]] VQT at(double value, std::int64_t offsetMs,
                     StatusCode quality = StatusCode::Good) {
    VQT sample;
    sample.value = Variant::fromDouble(value);
    sample.quality = quality;
    sample.sourceTime = atMs(offsetMs);
    sample.serverTime = sample.sourceTime;
    return sample;
}

/// Variant::asDouble returns an optional; these tests want the number.
[[nodiscard]] double dbl(const Variant& value) {
    return value.asDouble().value_or(-1.0);
}

[[nodiscard]] Object itemWith(
    const std::vector<std::pair<std::string, Variant>>& properties) {
    Object object;
    object.kind = ObjectKind::SourceItem;
    for (const auto& [key, value] : properties) {
        object.setProperty(key, value);
    }
    return object;
}

}  // namespace

// ---------------------------------------------------------------------------
// Archive policy
// ---------------------------------------------------------------------------

TEST_CASE("archive policy defaults to keeping everything", "[core][deadband]") {
    SECTION("an object with no archiving properties archives every value") {
        const auto policy = archivePolicyOf(itemWith({}));
        CHECK(policy.archive);
        CHECK(policy.mode == Variant::DeadbandMode::None);
        CHECK(policy.deadband == 0.0);
        CHECK(policy.maxInterval.count() == 0);
    }

    SECTION("an UNRECOGNISED deadband mode archives everything") {
        // The safe direction. A typo in a configuration must not silently start
        // discarding samples; it must fall back to storing them all.
        const auto policy = archivePolicyOf(itemWith(
            {{std::string{otgate::prop::kArchiveDeadbandMode},
              Variant::fromString("asbolute")},
             {std::string{otgate::prop::kArchiveDeadband}, Variant::fromDouble(5.0)}}));
        CHECK(policy.mode == Variant::DeadbandMode::None);
    }

    SECTION("a zero deadband is normalised to no deadband") {
        // |new - old| >= 0 is true even for an unchanged value, so a zero
        // deadband would store MORE than the default rather than less. Treating
        // it as "off" is the only reading that is not surprising.
        const auto policy = archivePolicyOf(itemWith(
            {{std::string{otgate::prop::kArchiveDeadbandMode},
              Variant::fromString("absolute")},
             {std::string{otgate::prop::kArchiveDeadband}, Variant::fromDouble(0.0)}}));
        CHECK(policy.mode == Variant::DeadbandMode::None);
    }

    SECTION("a negative deadband is normalised to no deadband") {
        const auto policy = archivePolicyOf(itemWith(
            {{std::string{otgate::prop::kArchiveDeadbandMode},
              Variant::fromString("percent")},
             {std::string{otgate::prop::kArchiveDeadband}, Variant::fromDouble(-1.0)}}));
        CHECK(policy.mode == Variant::DeadbandMode::None);
    }

    SECTION("a configured policy is read back exactly") {
        const auto policy = archivePolicyOf(itemWith(
            {{std::string{otgate::prop::kArchiveDeadbandMode},
              Variant::fromString("percent")},
             {std::string{otgate::prop::kArchiveDeadband}, Variant::fromDouble(2.5)},
             {std::string{otgate::prop::kArchiveMaxInterval},
              Variant::fromInt64(60'000)}}));
        CHECK(policy.archive);
        CHECK(policy.mode == Variant::DeadbandMode::Percent);
        CHECK(policy.deadband == 2.5);
        CHECK(policy.maxInterval == std::chrono::milliseconds{60'000});
    }

    SECTION("archive false turns storage off entirely") {
        const auto policy = archivePolicyOf(
            itemWith({{std::string{otgate::prop::kArchive}, Variant::fromBool(false)}}));
        CHECK_FALSE(policy.archive);
    }

    SECTION("mode names round-trip") {
        for (const auto mode :
             {Variant::DeadbandMode::None, Variant::DeadbandMode::Absolute,
              Variant::DeadbandMode::Percent}) {
            const auto name = otgate::core::deadbandModeName(mode);
            CHECK(parseDeadbandMode(name) == mode);
        }
        CHECK_FALSE(parseDeadbandMode("").has_value());
        CHECK_FALSE(parseDeadbandMode("ABSOLUTE").has_value());
    }
}

// ---------------------------------------------------------------------------
// Deadband filter
// ---------------------------------------------------------------------------

TEST_CASE("deadband filter", "[core][deadband]") {
    DeadbandFilter filter;

    SECTION("an object with no policy is archived") {
        CHECK(filter.shouldArchive(kTag, at(1.0, 0)));
        CHECK(filter.shouldArchive(kTag, at(1.0, 1)));
        CHECK(filter.stats().stored == 2);
    }

    SECTION("mode None archives every value, even an identical one") {
        filter.setPolicy(kTag, ArchivePolicy{});
        CHECK(filter.shouldArchive(kTag, at(7.0, 0)));
        CHECK(filter.shouldArchive(kTag, at(7.0, 100)));
        CHECK(filter.shouldArchive(kTag, at(7.0, 200)));
        CHECK(filter.stats().suppressed == 0);
    }

    SECTION("archive false suppresses everything") {
        ArchivePolicy policy;
        policy.archive = false;
        filter.setPolicy(kTag, policy);
        CHECK_FALSE(filter.shouldArchive(kTag, at(1.0, 0)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(999.0, 100)));
        CHECK(filter.stats().stored == 0);
        CHECK(filter.stats().suppressed == 2);
    }

    SECTION("absolute deadband") {
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        filter.setPolicy(kTag, policy);

        CHECK(filter.shouldArchive(kTag, at(10.0, 0)));         // first sample
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.5, 10)));  // under
        CHECK_FALSE(filter.shouldArchive(kTag, at(9.5, 20)));   // under, other way
        CHECK(filter.shouldArchive(kTag, at(11.0, 30)));        // exactly at
        CHECK(filter.stats().firstSample == 1);
        CHECK(filter.stats().exceeded == 1);
        CHECK(filter.stats().suppressed == 2);
    }

    SECTION("a slow drift cannot sneak past the deadband") {
        // The reason the filter compares against the last STORED value rather
        // than the last SEEN one. Twenty steps of 0.5 against a deadband of 1.0:
        // every step is under the threshold, so comparing consecutive samples
        // would store nothing at all and the tag would walk from 10 to 20
        // leaving no trace in the archive.
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));

        int stored = 0;
        for (int step = 1; step <= 20; ++step) {
            if (filter.shouldArchive(kTag,
                                     at(10.0 + (0.5 * step), std::int64_t{step} * 10))) {
                ++stored;
            }
        }
        // Every second step crosses 1.0 from the last stored value.
        CHECK(stored == 10);
    }

    SECTION("percent deadband") {
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Percent;
        policy.deadband = 10.0;
        filter.setPolicy(kTag, policy);

        CHECK(filter.shouldArchive(kTag, at(100.0, 0)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(105.0, 10)));  // 5%
        CHECK(filter.shouldArchive(kTag, at(111.0, 20)));        // 11%
    }

    SECTION("a quality change is ALWAYS archived") {
        // Rule 1. A tag that goes Bad must show it, whatever the number did -
        // an archive that hides a fault because the value barely moved is
        // exactly the "quietly wrong" failure the whole design is against.
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1000.0;  // would suppress any realistic change
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.1, 10)));

        CHECK(filter.shouldArchive(kTag, at(10.1, 20, StatusCode::BadNotConnected)));
        CHECK(filter.stats().qualityChange == 1);

        // And the recovery, which is the transition an operator actually looks
        // for when reconstructing an outage.
        CHECK(filter.shouldArchive(kTag, at(10.1, 30, StatusCode::Good)));
        CHECK(filter.stats().qualityChange == 2);
    }

    SECTION("a type change is ALWAYS archived") {
        // Rule 2. Comparing a Double against a String through a numeric
        // deadband is meaningless, and "no significant change" is the wrong
        // answer in a way that hides the event.
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1000.0;
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));

        VQT asString;
        asString.value = Variant::fromString("10");
        asString.sourceTime = atMs(10);
        CHECK(filter.shouldArchive(kTag, asString));
        CHECK(filter.stats().typeChange == 1);
    }

    SECTION("a scalar becoming an array is a type change") {
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1000.0;
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));

        VQT asArray;
        asArray.value = Variant::fromDoubleArray({10.0}, DataType::Double);
        asArray.sourceTime = atMs(10);
        CHECK(filter.shouldArchive(kTag, asArray));
        CHECK(filter.stats().typeChange == 1);
    }

    SECTION("the heartbeat stores a flat tag") {
        // Without this a tag flat for a week has one sample at the start of it,
        // and a query for any window inside that week has nothing in range.
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        policy.maxInterval = std::chrono::milliseconds{1000};
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.0, 500)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.0, 999)));
        CHECK(filter.shouldArchive(kTag, at(10.0, 1000)));  // exactly at
        CHECK(filter.stats().heartbeat == 1);

        // And the interval restarts from the stored sample, not from zero.
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.0, 1500)));
        CHECK(filter.shouldArchive(kTag, at(10.0, 2000)));
        CHECK(filter.stats().heartbeat == 2);
    }

    SECTION("a backwards timestamp does not fire the heartbeat") {
        // A store-and-forward backfill interleaved with live data, or a device
        // whose clock stepped back. Treating "before the last stored sample" as
        // "a long time has passed" would store every sample of a backfill and
        // defeat the deadband precisely when volume is highest.
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        policy.maxInterval = std::chrono::milliseconds{1000};
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 10'000)));
        CHECK_FALSE(filter.shouldArchive(kTag, at(10.0, 5'000)));
        CHECK(filter.stats().heartbeat == 0);
    }

    SECTION("forget makes the next sample a first sample") {
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        filter.setPolicy(kTag, policy);

        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));
        REQUIRE_FALSE(filter.shouldArchive(kTag, at(10.1, 10)));

        filter.forget(kTag);
        CHECK(filter.trackedObjects() == 0);

        // No policy now, so it archives - and re-installing the policy starts a
        // fresh comparison base rather than resuming the old one.
        filter.setPolicy(kTag, policy);
        CHECK(filter.shouldArchive(kTag, at(10.1, 20)));
        CHECK(filter.stats().firstSample == 2);
    }

    SECTION("widening a deadband keeps the comparison base") {
        // An operator who widens a deadband mid-run expects the next comparison
        // to be against the last stored value, not against nothing.
        ArchivePolicy tight;
        tight.mode = Variant::DeadbandMode::Absolute;
        tight.deadband = 0.1;
        filter.setPolicy(kTag, tight);
        REQUIRE(filter.shouldArchive(kTag, at(10.0, 0)));

        ArchivePolicy loose = tight;
        loose.deadband = 5.0;
        filter.setPolicy(kTag, loose);

        CHECK_FALSE(filter.shouldArchive(kTag, at(12.0, 10)));
        CHECK(filter.stats().firstSample == 1);  // not 2: the base survived
    }

    SECTION("objects are independent") {
        ArchivePolicy policy;
        policy.mode = Variant::DeadbandMode::Absolute;
        policy.deadband = 1.0;
        filter.setPolicy(ObjectId{1}, policy);
        filter.setPolicy(ObjectId{2}, policy);

        REQUIRE(filter.shouldArchive(ObjectId{1}, at(10.0, 0)));
        REQUIRE(filter.shouldArchive(ObjectId{2}, at(500.0, 0)));
        CHECK_FALSE(filter.shouldArchive(ObjectId{1}, at(10.2, 10)));
        CHECK(filter.shouldArchive(ObjectId{2}, at(600.0, 10)));
    }
}

// ---------------------------------------------------------------------------
// The ack tracker - the part that loses data if it is wrong
// ---------------------------------------------------------------------------

TEST_CASE("ack tracker never acks ahead of durability", "[core][ingest]") {
    AckTracker tracker;

    SECTION("nothing in flight acks nothing") {
        CHECK_FALSE(tracker.advance(0).has_value());
        CHECK_FALSE(tracker.advance(1'000'000).has_value());
        CHECK(tracker.inFlight() == 0);
    }

    SECTION("a batch acks only once its watermark is reached") {
        tracker.track(/*sequence=*/1, /*durableAt=*/100, /*archived=*/100);

        CHECK_FALSE(tracker.advance(0).has_value());
        CHECK_FALSE(tracker.advance(99).has_value());
        CHECK(tracker.inFlight() == 1);
        CHECK(tracker.samplesInFlight() == 100);

        const auto acked = tracker.advance(100);
        REQUIRE(acked.has_value());
        CHECK(*acked == 1);
        CHECK(tracker.inFlight() == 0);
        CHECK(tracker.samplesInFlight() == 0);
    }

    SECTION("several batches retire in order and report one watermark") {
        tracker.track(1, 100, 100);
        tracker.track(2, 250, 150);
        tracker.track(3, 400, 150);

        CHECK_FALSE(tracker.advance(50).has_value());

        auto acked = tracker.advance(250);
        REQUIRE(acked.has_value());
        CHECK(*acked == 2);  // 1 and 2 are both durable; the ack is a watermark
        CHECK(tracker.inFlight() == 1);

        acked = tracker.advance(400);
        REQUIRE(acked.has_value());
        CHECK(*acked == 3);
        CHECK(tracker.inFlight() == 0);
    }

    SECTION("a later batch satisfied OUT OF ORDER does not release an earlier one") {
        // The rule that matters, and the one the integration suite cannot
        // provoke. An ack is a watermark, so acking 2 tells the Connector to
        // release 1 as well - and if batch 1's samples are still in a writer
        // queue that then fails, they are gone from both ends.
        //
        // With today's single FIFO writer the offsets are monotonic, so a later
        // batch CANNOT become durable first and this can only be constructed
        // artificially. That is precisely why it is asserted: the ordering is
        // enforced by the tracker rather than inherited from the writer, so a
        // future second writer thread or per-collection queue cannot silently
        // turn this into data loss.
        tracker.track(1, /*durableAt=*/600, 500);
        tracker.track(2, /*durableAt=*/500, 100);

        // 550 satisfies batch 2's own offset but not batch 1's. Nothing may be
        // acked, because the only ack available would cover both.
        CHECK_FALSE(tracker.advance(550).has_value());
        CHECK(tracker.inFlight() == 2);
        CHECK(tracker.samplesInFlight() == 600);

        const auto acked = tracker.advance(600);
        REQUIRE(acked.has_value());
        CHECK(*acked == 2);
        CHECK(tracker.inFlight() == 0);
    }

    SECTION("a batch whose samples were all suppressed acks immediately") {
        // An entirely deadbanded batch has nothing to make durable, so its
        // watermark is the previous batch's. It must still be acked: the
        // Connector is holding those samples in its spool and nothing else will
        // ever release them.
        tracker.track(1, 100, 100);
        REQUIRE(tracker.advance(100).has_value());

        tracker.track(2, /*durableAt=*/100, /*archived=*/0);
        const auto acked = tracker.advance(100);
        REQUIRE(acked.has_value());
        CHECK(*acked == 2);
    }

    SECTION("a suppressed batch behind an in-flight one still waits") {
        // It has nothing of its own to store, but acking it would release the
        // batch before it.
        tracker.track(1, /*durableAt=*/100, 100);
        tracker.track(2, /*durableAt=*/100, /*archived=*/0);

        CHECK_FALSE(tracker.advance(50).has_value());
        const auto acked = tracker.advance(100);
        REQUIRE(acked.has_value());
        CHECK(*acked == 2);  // both retire together
    }

    SECTION("a stuck batch blocks everything behind it forever") {
        // What happens when the store keeps rejecting a batch: the writer
        // retries it, `written` does not advance, and nothing is acked. The
        // Connector keeps its copy, which is the entire point.
        tracker.track(1, 100, 100);
        tracker.track(2, 200, 100);
        tracker.track(3, 300, 100);

        for (int attempt = 0; attempt < 100; ++attempt) {
            CHECK_FALSE(tracker.advance(99).has_value());
        }
        CHECK(tracker.inFlight() == 3);
        CHECK(tracker.samplesInFlight() == 300);
        CHECK(tracker.highestAcked() == 0);
    }

    SECTION("reset drops in-flight batches but keeps the acked watermark") {
        // A reconnect. The Connector will re-send from its spool because it
        // never saw an ack, and the NEW session's sequences start over - so
        // keeping the old pending entries would ack new sequences against old
        // offsets.
        tracker.track(1, 100, 100);
        REQUIRE(tracker.advance(100).has_value());
        tracker.track(2, 200, 100);
        REQUIRE(tracker.inFlight() == 1);

        tracker.reset();
        CHECK(tracker.inFlight() == 0);
        CHECK(tracker.samplesInFlight() == 0);
        CHECK(tracker.highestAcked() == 1);  // diagnostics survive

        // A fresh batch reusing sequence 1 is tracked against the current
        // watermark and is not instantly acked by the old offsets.
        tracker.track(1, 300, 100);
        CHECK_FALSE(tracker.advance(250).has_value());
        CHECK(tracker.advance(300).has_value());
    }

    SECTION("a written count that jumps far ahead retires everything pending") {
        tracker.track(1, 10, 10);
        tracker.track(2, 20, 10);
        tracker.track(3, 30, 10);

        const auto acked = tracker.advance(1'000'000);
        REQUIRE(acked.has_value());
        CHECK(*acked == 3);
        CHECK(tracker.inFlight() == 0);
    }
}

// ---------------------------------------------------------------------------
// Value cache
// ---------------------------------------------------------------------------

TEST_CASE("value cache", "[core][cache]") {
    ValueCache cache;

    SECTION("an unknown object reads as absent, not as a default") {
        CHECK_FALSE(cache.get(kTag).has_value());
        CHECK(cache.size() == 0);
    }

    SECTION("set then get") {
        cache.set(kTag, at(21.5, 0));
        const auto value = cache.get(kTag);
        REQUIRE(value.has_value());
        CHECK(dbl(value->value) == 21.5);
        CHECK(value->quality == StatusCode::Good);
    }

    SECTION("a later value replaces an earlier one") {
        cache.set(kTag, at(1.0, 0));
        cache.set(kTag, at(2.0, 10));
        CHECK(dbl(cache.get(kTag)->value) == 2.0);
        CHECK(cache.size() == 1);
    }

    SECTION("getMany answers in request order with gaps preserved") {
        // A caller matching results to requests by position cannot tolerate a
        // short answer, so an absent object occupies its slot.
        cache.set(ObjectId{1}, at(1.0, 0));
        cache.set(ObjectId{3}, at(3.0, 0));

        const std::vector<ObjectId> requested{ObjectId{1}, ObjectId{2}, ObjectId{3}};
        const auto values = cache.getMany(requested);

        REQUIRE(values.size() == 3);
        REQUIRE(values[0].has_value());
        CHECK(dbl(values[0]->value) == 1.0);
        CHECK_FALSE(values[1].has_value());
        REQUIRE(values[2].has_value());
        CHECK(dbl(values[2]->value) == 3.0);
    }

    SECTION("setMany takes one lock for the batch") {
        std::vector<std::pair<ObjectId, VQT>> batch;
        batch.reserve(100);
        for (std::uint64_t index = 1; index <= 100; ++index) {
            batch.emplace_back(ObjectId{index}, at(static_cast<double>(index), 0));
        }
        cache.setMany(batch);
        CHECK(cache.size() == 100);
        CHECK(dbl(cache.get(ObjectId{50})->value) == 50.0);
    }

    SECTION("markStale downgrades quality and KEEPS the value") {
        // "Last known 21.5, uncertain" beats "unknown" for a control room, and
        // leaving it Good would tell a client a number is live when its source
        // has been unreachable for an hour.
        cache.set(kTag, at(21.5, 0));
        const std::vector<ObjectId> ids{kTag};
        cache.markStale(ids, StatusCode::UncertainLastUsableValue);

        const auto value = cache.get(kTag);
        REQUIRE(value.has_value());
        CHECK(value->quality == StatusCode::UncertainLastUsableValue);
        CHECK(dbl(value->value) == 21.5);
    }

    SECTION("markStale does not invent a value for an unreported tag") {
        const std::vector<ObjectId> ids{ObjectId{999}};
        cache.markStale(ids, StatusCode::BadNotConnected);
        CHECK_FALSE(cache.get(ObjectId{999}).has_value());
        CHECK(cache.size() == 0);
    }

    SECTION("forget and clear") {
        cache.set(ObjectId{1}, at(1.0, 0));
        cache.set(ObjectId{2}, at(2.0, 0));
        cache.forget(ObjectId{1});
        CHECK(cache.size() == 1);
        CHECK_FALSE(cache.get(ObjectId{1}).has_value());
        cache.clear();
        CHECK(cache.size() == 0);
    }

    SECTION("concurrent readers and one writer") {
        // The access pattern the shared_mutex is for. Mostly a TSan exercise -
        // under the sanitizer presets this section is the thing that would
        // catch an unguarded read.
        cache.set(kTag, at(0.0, 0));

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> reads{0};

        std::vector<std::thread> readers;
        readers.reserve(4);
        for (int index = 0; index < 4; ++index) {
            readers.emplace_back([&] {
                while (!stop.load()) {
                    if (cache.get(kTag).has_value()) {
                        reads.fetch_add(1);
                    }
                }
            });
        }

        for (int index = 1; index <= 2000; ++index) {
            cache.set(kTag, at(static_cast<double>(index), index));
        }

        stop.store(true);
        for (auto& reader : readers) {
            reader.join();
        }

        CHECK(reads.load() > 0);
        CHECK(dbl(cache.get(kTag)->value) == 2000.0);
    }
}

// ---------------------------------------------------------------------------
// Write router
// ---------------------------------------------------------------------------

namespace {

/// Records what the router dispatched, and answers however the test wants.
struct RecordingDispatch {
    struct Call {
        ObjectId connectorId;
        std::vector<WriteTarget> targets;
    };

    std::vector<Call> calls;
    std::function<Result<std::vector<Status>>(const Call&)> answer;

    [[nodiscard]] otgate::core::WriteDispatch bind() {
        return [this](ObjectId connectorId, std::span<const WriteTarget> items,
                      std::chrono::milliseconds) -> Result<std::vector<Status>> {
            calls.push_back(
                Call{connectorId, std::vector<WriteTarget>{items.begin(), items.end()}});
            if (answer) {
                return answer(calls.back());
            }
            return std::vector<Status>(items.size(), Status::ok());
        };
    }
};

[[nodiscard]] WriteTarget target(std::uint64_t id, double value) {
    return WriteTarget{ObjectId{id}, Variant::fromDouble(value)};
}

}  // namespace

TEST_CASE("write router sends to the owner and nobody else", "[core][write]") {
    RecordingDispatch dispatch;
    WriteRouter router{dispatch.bind()};

    SECTION("an unowned item fails without reaching any Connector") {
        // Never broadcast. A driver slightly too permissive about an address it
        // does not own would otherwise take a setpoint meant for another device.
        const std::vector<WriteTarget> items{target(1, 5.0)};
        const auto statuses = router.write(items);

        REQUIRE(statuses.size() == 1);
        CHECK(statuses[0].code() == StatusCode::BadNodeIdUnknown);
        CHECK(dispatch.calls.empty());
    }

    SECTION("an owned item goes to exactly one Connector") {
        router.setOwner(ObjectId{1}, ObjectId{100});
        const std::vector<WriteTarget> items{target(1, 5.0)};
        const auto statuses = router.write(items);

        REQUIRE(statuses.size() == 1);
        CHECK(statuses[0].isGood());
        REQUIRE(dispatch.calls.size() == 1);
        CHECK(dispatch.calls[0].connectorId == ObjectId{100});
        REQUIRE(dispatch.calls[0].targets.size() == 1);
        CHECK(dispatch.calls[0].targets[0].objectId == ObjectId{1});
    }

    SECTION("items behind one Connector are ONE round trip") {
        router.setOwner(ObjectId{1}, ObjectId{100});
        router.setOwner(ObjectId{2}, ObjectId{100});
        router.setOwner(ObjectId{3}, ObjectId{100});

        const std::vector<WriteTarget> items{target(1, 1.0), target(2, 2.0),
                                             target(3, 3.0)};
        const auto statuses = router.write(items);

        CHECK(statuses.size() == 3);
        CHECK(dispatch.calls.size() == 1);
        CHECK(dispatch.calls[0].targets.size() == 3);
    }

    SECTION("a mixed write is split by owner and reassembled in request order") {
        // The part that is easy to get wrong: the caller wrote four setpoints
        // and needs to know which of ITS four failed, so the answer has to come
        // back in the order it was asked, not grouped by Connector.
        router.setOwner(ObjectId{1}, ObjectId{100});
        router.setOwner(ObjectId{2}, ObjectId{200});
        router.setOwner(ObjectId{3}, ObjectId{100});
        // ObjectId 4 is deliberately unowned.

        dispatch.answer =
            [](const RecordingDispatch::Call& call) -> Result<std::vector<Status>> {
            std::vector<Status> statuses;
            statuses.reserve(call.targets.size());
            for (const auto& item : call.targets) {
                // Fail item 3 specifically, so the test can prove it lands in
                // slot 2 of the answer and not somewhere else.
                statuses.push_back(item.objectId == ObjectId{3}
                                       ? Status{StatusCode::BadOutOfRange, "too high"}
                                       : Status::ok());
            }
            return statuses;
        };

        const std::vector<WriteTarget> items{target(1, 1.0), target(2, 2.0),
                                             target(3, 3.0), target(4, 4.0)};
        const auto statuses = router.write(items);

        REQUIRE(statuses.size() == 4);
        CHECK(statuses[0].isGood());
        CHECK(statuses[1].isGood());
        CHECK(statuses[2].code() == StatusCode::BadOutOfRange);
        CHECK(statuses[3].code() == StatusCode::BadNodeIdUnknown);
        CHECK(dispatch.calls.size() == 2);  // one per Connector, not one per item
    }

    SECTION("a transport failure marks only that Connector's items") {
        router.setOwner(ObjectId{1}, ObjectId{100});
        router.setOwner(ObjectId{2}, ObjectId{200});

        dispatch.answer =
            [](const RecordingDispatch::Call& call) -> Result<std::vector<Status>> {
            if (call.connectorId == ObjectId{100}) {
                return Status{StatusCode::BadNotConnected, "link down"};
            }
            return std::vector<Status>(call.targets.size(), Status::ok());
        };

        const std::vector<WriteTarget> items{target(1, 1.0), target(2, 2.0)};
        const auto statuses = router.write(items);

        REQUIRE(statuses.size() == 2);
        CHECK(statuses[0].code() == StatusCode::BadNotConnected);
        CHECK(statuses[1].isGood());
    }

    SECTION("a mismatched status count fails the group rather than guessing") {
        // Aligning three answers to four items by position could report the
        // wrong setpoint as written. There is no safe guess.
        router.setOwner(ObjectId{1}, ObjectId{100});
        router.setOwner(ObjectId{2}, ObjectId{100});

        dispatch.answer =
            [](const RecordingDispatch::Call&) -> Result<std::vector<Status>> {
            return std::vector<Status>{Status::ok()};  // one answer for two items
        };

        const std::vector<WriteTarget> items{target(1, 1.0), target(2, 2.0)};
        const auto statuses = router.write(items);

        REQUIRE(statuses.size() == 2);
        CHECK(statuses[0].code() == StatusCode::BadInternalError);
        CHECK(statuses[1].code() == StatusCode::BadInternalError);
    }

    SECTION("no transport configured is reported, not crashed into") {
        WriteRouter bare{nullptr};
        bare.setOwner(ObjectId{1}, ObjectId{100});
        const std::vector<WriteTarget> items{target(1, 1.0)};
        const auto statuses = bare.write(items);
        REQUIRE(statuses.size() == 1);
        CHECK(statuses[0].code() == StatusCode::BadNotConnected);
    }

    SECTION("forgetting a Connector drops all of its items") {
        router.setOwner(ObjectId{1}, ObjectId{100});
        router.setOwner(ObjectId{2}, ObjectId{100});
        router.setOwner(ObjectId{3}, ObjectId{200});
        CHECK(router.knownItems() == 3);

        router.forgetConnector(ObjectId{100});
        CHECK(router.knownItems() == 1);
        CHECK_FALSE(router.ownerOf(ObjectId{1}).has_value());
        CHECK(router.ownerOf(ObjectId{3}) == ObjectId{200});
    }

    SECTION("an empty write is an empty answer") {
        const auto statuses = router.write({});
        CHECK(statuses.empty());
        CHECK(dispatch.calls.empty());
    }
}
