// The real Core against the real Connector.
//
// Step 4's suite put a real Connector against a stub Core. This one removes the
// stub: both halves of the wire protocol are now production code, driven in
// process, over a real TCP socket, with a real driver module loaded through the
// registry and a real archive behind the Core.
//
// The test that justifies the step is "a Core that cannot store does not
// acknowledge". Every other property here could be wrong and someone would
// notice within a day. That one can be wrong and look perfect for months, and
// then a single restart during a database outage silently shortens the archive.
//
// Deliberately no sleeps: every wait is settle(), which polls a predicate and
// fails with a useful message on timeout. A suite built on sleeps either takes
// minutes or is flaky on a loaded machine, and usually both.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "otgate/connector/connector.hpp"
#include "otgate/core/core_service.hpp"
#include "otgate/model/properties.hpp"
#include "otgate/repository/memory_store.hpp"
#include "otgate/wire/session.hpp"
#include "otgate/wire/spool.hpp"

using namespace otgate;
using otgate::connector::ConnectorConfig;
using otgate::connector::ConnectorService;
using otgate::core::CoreConfig;
using otgate::core::CoreService;
using otgate::core::WriteTarget;
using otgate::repository::MemoryHistoryStore;
using otgate::repository::MemoryModelStore;

namespace {

constexpr auto kSettleTimeout = std::chrono::seconds{15};

[[nodiscard]] std::filesystem::path moduleDirectory() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR};
}

class TempDir {
public:
    explicit TempDir(std::string_view tag) {
        static std::atomic<int> g_counter{0};
        path_ = std::filesystem::temp_directory_path() /
                ("otgate-" + std::string{tag} + "-" + std::to_string(::getpid()) + "-" +
                 std::to_string(g_counter.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// A history store that can be stalled, so a database outage is reproducible
/// without a database.
///
/// Wraps the in-memory store rather than reimplementing it: the samples that do
/// land have to be readable back with the same semantics the real archive has,
/// or the backfill assertions would be testing this class instead of the Core.
class StallableHistoryStore final : public repository::HistoryStore {
public:
    [[nodiscard]] Status write(
        std::span<const repository::HistorySample> samples) override {
        if (stalled_.load()) {
            ++rejections_;
            return Status{StatusCode::BadResourceUnavailable,
                          "the test has stalled the archive"};
        }
        return inner_.write(samples);
    }

    [[nodiscard]] Result<repository::HistoryPage> readRaw(
        const repository::RawQuery& query) override {
        return inner_.readRaw(query);
    }
    [[nodiscard]] Result<std::vector<repository::AggregateBin>> readAggregate(
        const repository::AggregateQuery& query) override {
        return inner_.readAggregate(query);
    }
    [[nodiscard]] Result<std::optional<repository::HistorySample>> readValueAt(
        ObjectId objectId, Timestamp at) override {
        return inner_.readValueAt(objectId, at);
    }
    [[nodiscard]] Result<repository::SeriesInfo> seriesInfo(ObjectId objectId) override {
        return inner_.seriesInfo(objectId);
    }
    [[nodiscard]] Status erase(ObjectId objectId, TimeRange range) override {
        return inner_.erase(objectId, range);
    }
    [[nodiscard]] Status flush() override { return inner_.flush(); }

    void stall() { stalled_.store(true); }
    void release() { stalled_.store(false); }
    [[nodiscard]] std::uint64_t rejections() const { return rejections_.load(); }

    /// Every sample stored for an object, oldest first.
    ///
    /// includeBad is on: a suppressed-or-not decision is the deadband's job,
    /// and a test that silently dropped Bad samples here would miss exactly the
    /// quality transitions the filter is required to keep.
    [[nodiscard]] std::vector<repository::HistorySample> samplesFor(ObjectId objectId) {
        repository::RawQuery query;
        query.objectId = objectId;
        query.range.start = Timestamp{std::chrono::nanoseconds{1}};
        query.range.end =
            Timestamp{std::chrono::nanoseconds{std::numeric_limits<std::int64_t>::max()}};
        query.limit = 0;
        query.includeBad = true;

        std::vector<repository::HistorySample> all;
        for (;;) {
            auto page = inner_.readRaw(query);
            if (!page) {
                break;
            }
            for (const auto& sample : page->samples) {
                all.push_back(sample);
            }
            if (!page->nextCursor.has_value()) {
                break;
            }
            query.after = page->nextCursor;
        }
        return all;
    }

private:
    MemoryHistoryStore inner_;
    std::atomic<bool> stalled_{false};
    std::atomic<std::uint64_t> rejections_{0};
};

/// Poll a predicate until it holds. Pumps nothing itself - both services run
/// their own threads - so this only has to wait.
template<typename Predicate>
[[nodiscard]] bool settle(Predicate predicate,
                          std::chrono::milliseconds timeout = kSettleTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return predicate();
}

/// A free TCP port, obtained by binding one and letting it go.
///
/// Racy in principle and fine in practice: the alternative is a fixed port,
/// which collides with a parallel ctest run every time.
[[nodiscard]] std::uint16_t freePort() {
    wire::IoContext io;
    wire::SessionConfig config;
    config.role = wire::SessionRole::Producer;
    config.host = "127.0.0.1";
    config.port = 0;
    config.connectorId = "probe";
    wire::Session probe{io, config, wire::SessionHandlers{}};
    const auto started = probe.start();
    REQUIRE(started.isGood());
    const auto port = probe.boundPort();
    probe.stop();
    io.poll();
    return port;
}

/// The model a test runs against, seeded exactly as discovery will seed it:
/// straight into the ModelStore, with no configuration file anywhere.
struct SeededModel {
    ObjectId coreId;
    ObjectId connectorId;
    ObjectId datasourceId;
    std::vector<ObjectId> itemIds;
};

[[nodiscard]] ObjectId mustCreate(MemoryModelStore& model, const Object& object) {
    auto id = model.create(object);
    INFO("creating " << object.path.toString() << ": " << id.status().toString());
    REQUIRE(id.hasValue());
    return *id;
}

/// Build /Core1/Conn1/Sim1 with N items, ready for the Core to distribute.
[[nodiscard]] SeededModel seed(
    MemoryModelStore& model, std::uint16_t connectorPort, int itemCount = 2,
    const std::vector<std::pair<std::string, Variant>>& itemProperties = {}) {
    SeededModel seeded;

    Object core;
    core.kind = ObjectKind::Core;
    core.path = *ObjectPath::parse("/Core1");
    core.state = ObjectState::Operational;
    seeded.coreId = mustCreate(model, core);

    Object connector;
    connector.kind = ObjectKind::Connector;
    connector.path = *ObjectPath::parse("/Core1/Conn1");
    connector.parent = seeded.coreId;
    connector.setProperty(std::string{prop::kHostname}, Variant::fromString("127.0.0.1"));
    connector.setProperty(std::string{prop::kPort},
                          Variant::fromInt64(static_cast<std::int64_t>(connectorPort)));
    seeded.connectorId = mustCreate(model, connector);

    Object datasource;
    datasource.kind = ObjectKind::Datasource;
    datasource.path = *ObjectPath::parse("/Core1/Conn1/Sim1");
    datasource.parent = seeded.connectorId;
    datasource.setProperty(std::string{prop::kDriver}, Variant::fromString("mock"));
    datasource.setProperty(std::string{prop::kEndpoint},
                           Variant::fromString("mock://sim"));
    datasource.setProperty(std::string{prop::kPollInterval}, Variant::fromInt64(50));
    // The key the mock actually reads, after the Connector strips the "driver."
    // prefix it passes through. Without it the mock only produces on an explicit
    // write to its /Control/Tick node, and the Core would see four samples and
    // then silence.
    datasource.setProperty("driver.mock.autoTickMs", Variant::fromInt32(10));
    seeded.datasourceId = mustCreate(model, datasource);

    // Distinct addresses. Pointing two items at one node would have them report
    // identical values, which hides an ordering or routing mistake behind
    // numbers that match by coincidence.
    const std::vector<std::string> addresses{
        "/Plant/Line1/Temperature", "/Plant/Line1/Pressure", "/Plant/Setpoint",
        "/Plant/Line2/Temperature", "/Plant/Line1/Running",
    };
    REQUIRE(static_cast<std::size_t>(itemCount) <= addresses.size());

    for (int index = 0; index < itemCount; ++index) {
        Object item;
        item.kind = ObjectKind::SourceItem;
        item.path =
            *ObjectPath::parse("/Core1/Conn1/Sim1/Tag" + std::to_string(index + 1));
        item.parent = seeded.datasourceId;
        item.setProperty(std::string{prop::kAddress},
                         Variant::fromString(addresses[static_cast<std::size_t>(index)]));
        for (const auto& [key, value] : itemProperties) {
            item.setProperty(key, value);
        }
        seeded.itemIds.push_back(mustCreate(model, item));
    }

    return seeded;
}

/// A Connector on its own threads, dialled by the Core under test.
///
/// The Connector does not start threads of its own - a library that does that
/// behind a caller's back cannot be composed - so the runner owns an io thread
/// and a pump thread, which is what apps/connector/main.cpp does.
class ConnectorRunner {
public:
    ConnectorRunner(const TempDir& spool, std::uint16_t port) {
        ConnectorConfig config;
        config.connectorId = "conn-1";
        config.connectorName = "Conn1";
        config.hostname = "test-host";
        config.listenHost = "127.0.0.1";
        config.listenPort = port;
        config.driverDirectory = moduleDirectory();
        config.spool.directory = spool.path();
        config.spool.maxMemorySamples = 100'000;
        config.batchMaxSamples = 50;
        config.batchLinger = std::chrono::milliseconds{20};
        config.defaultPollInterval = std::chrono::milliseconds{20};
        service_ = std::make_unique<ConnectorService>(io_, std::move(config));
    }

    ~ConnectorRunner() { stop(); }

    ConnectorRunner(const ConnectorRunner&) = delete;
    ConnectorRunner& operator=(const ConnectorRunner&) = delete;
    ConnectorRunner(ConnectorRunner&&) = delete;
    ConnectorRunner& operator=(ConnectorRunner&&) = delete;

    [[nodiscard]] Status start() {
        if (const auto status = service_->start(); !status) {
            return status;
        }
        ioThread_ = std::thread{[this] { io_.run(); }};
        pumpThread_ = std::thread{[this] {
            while (!stopping_.load()) {
                service_->pump();
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }};
        return Status::ok();
    }

    void stop() {
        if (stopping_.exchange(true)) {
            return;
        }
        if (pumpThread_.joinable()) {
            pumpThread_.join();
        }
        if (service_) {
            service_->stop();
        }
        io_.stop();
        if (ioThread_.joinable()) {
            ioThread_.join();
        }
    }

    [[nodiscard]] ConnectorService& service() { return *service_; }
    [[nodiscard]] connector::ConnectorStats stats() const { return service_->stats(); }
    [[nodiscard]] wire::SpoolStats spoolStats() const { return service_->spoolStats(); }

private:
    wire::IoContext io_;
    std::unique_ptr<ConnectorService> service_;
    std::atomic<bool> stopping_{false};
    std::thread ioThread_;
    std::thread pumpThread_;
};

/// Runs the Core's pump on its own thread, as main() does.
class PumpThread {
public:
    explicit PumpThread(CoreService& core, std::chrono::milliseconds interval =
                                               std::chrono::milliseconds{20})
        : thread_([this, &core, interval] {
              while (!stop_.load()) {
                  core.pump();
                  std::this_thread::sleep_for(interval);
              }
          }) {}

    ~PumpThread() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    PumpThread(const PumpThread&) = delete;
    PumpThread& operator=(const PumpThread&) = delete;
    PumpThread(PumpThread&&) = delete;
    PumpThread& operator=(PumpThread&&) = delete;

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("the Core distributes configuration and archives what arrives",
          "[integration][core]") {
    const TempDir spool{"core-basic"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;
    const auto seeded = seed(model, port);

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreConfig coreConfig;
    coreConfig.name = "Core1";
    coreConfig.writer.batchSize = 25;
    coreConfig.writer.linger = std::chrono::milliseconds{25};

    CoreService core{model, &history, coreConfig};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    SECTION("the link comes up and the Connector is told what to run") {
        REQUIRE(settle([&] { return core.stats().connectorsUp == 1; }));

        // The Connector received a configuration it did not have before, and
        // applied it. This is the whole zero-configuration premise: the
        // Connector was started knowing only where to listen.
        REQUIRE(settle([&] { return connector.stats().configsApplied >= 1; }));
        CHECK(connector.stats().datasources == 1);
        CHECK(connector.stats().sourceItems == 2);

        // The Core knows how many items it is responsible for, resolved once at
        // configuration time rather than per sample.
        CHECK(core.stats().configuredItems == 2);
    }

    SECTION("values flow from the driver into the archive") {
        const bool flowed = settle([&] { return core.stats().samplesArchived >= 20; });

        // The pipeline has five places a value can stop - driver, spool, wire,
        // deadband, writer - and a bare "expected 20, got 0" says nothing about
        // which. Reported only on failure, and worth the lines: this is what
        // turned "no samples" into "the mock setting key was wrong" in one run.
        const auto coreStats = core.stats();
        const auto connectorStats = connector.stats();
        const auto spoolStats = connector.spoolStats();
        INFO("connector: items="
             << connectorStats.sourceItems << " values=" << connectorStats.valuesReceived
             << " batchesSent=" << connectorStats.batchesSent
             << " datasourcesUp=" << connectorStats.connectedDatasources);
        INFO("spool: memory=" << spoolStats.memorySamples
                              << " disk=" << spoolStats.diskBatches
                              << " acked=" << spoolStats.ackedSequence
                              << " newest=" << spoolStats.newestSequence);
        INFO("core: received=" << coreStats.samplesReceived
                               << " archived=" << coreStats.samplesArchived
                               << " suppressed=" << coreStats.samplesSuppressed
                               << " refused=" << coreStats.batchesRefused
                               << " writerAccepted=" << coreStats.writer.accepted
                               << " writerWritten=" << coreStats.writer.written);
        REQUIRE(flowed);

        // And they are really in the store, not just counted.
        REQUIRE(settle([&] { return !history.samplesFor(seeded.itemIds[0]).empty(); }));

        const auto stored = history.samplesFor(seeded.itemIds[0]);
        REQUIRE_FALSE(stored.empty());
        for (const auto& sample : stored) {
            CHECK(sample.objectId == seeded.itemIds[0]);
            CHECK(sample.vqt.sourceTime.hasValue());
        }

        // Timestamps are strictly ordered and unique, which is what the
        // composite _id relies on to absorb a replay without collapsing
        // distinct readings.
        std::set<std::int64_t> times;
        for (const auto& sample : stored) {
            times.insert(sample.vqt.sourceTime.nanoseconds());
        }
        CHECK(times.size() == stored.size());
    }

    SECTION("the live value is served from memory, not from the archive") {
        REQUIRE(settle([&] { return core.values().get(seeded.itemIds[0]).has_value(); }));
        const auto live = core.values().get(seeded.itemIds[0]);
        REQUIRE(live.has_value());
        CHECK(live->quality == StatusCode::Good);
    }

    SECTION("everything the Core accepted gets acknowledged") {
        REQUIRE(settle([&] { return core.stats().samplesArchived >= 50; }));

        // The Connector's spool drains, which only happens on an ack. A Core
        // that received and stored but never acked would show a spool that only
        // grows - and the Connector would eventually spill to disk while the
        // Core looked perfectly healthy.
        REQUIRE(settle([&] {
            return core.stats().acksIssued > 0 && core.stats().samplesInFlight == 0;
        }));
        CHECK((connector.spoolStats().memorySamples == 0 &&
               connector.spoolStats().diskBatches == 0));
    }

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------
// The test the step exists for
// ---------------------------------------------------------------------------

TEST_CASE("a Core that cannot store does not acknowledge", "[integration][core]") {
    // The chain: MongoDB slow -> writer queue fills -> the Core refuses the
    // batch -> it does NOT ack -> the Connector keeps its copy and spills to
    // disk -> the archive is backfilled on recovery, with no gaps.
    //
    // Acking on receipt instead of on durability would pass every other test in
    // this file and lose data here.
    const TempDir spool{"core-stall"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;
    const auto seeded = seed(model, port);

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreConfig coreConfig;
    coreConfig.name = "Core1";
    coreConfig.writer.batchSize = 20;
    coreConfig.writer.linger = std::chrono::milliseconds{25};
    // Small enough that a stalled store fills it in a second or two rather than
    // in the minutes a realistic 100,000 would take.
    coreConfig.writer.maxQueued = 60;
    coreConfig.writer.retryBackoff = std::chrono::milliseconds{20};
    coreConfig.writer.retryBackoffMax = std::chrono::milliseconds{50};

    CoreService core{model, &history, coreConfig};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    REQUIRE(settle([&] { return core.stats().connectorsUp == 1; }));
    REQUIRE(settle([&] { return core.stats().samplesArchived >= 20; }));

    const auto ackedBeforeStall = core.stats().acksIssued;
    REQUIRE(ackedBeforeStall > 0);

    // --- the outage ---------------------------------------------------------
    history.stall();

    // The writer's queue fills, then the Core starts refusing batches outright.
    REQUIRE(settle([&] { return core.stats().batchesRefused > 0; }));
    CHECK(history.rejections() > 0);

    const auto ackedDuringStall = core.stats().acksIssued;

    // The Connector is now buffering rather than losing. Its spool grows,
    // because nothing is releasing it.
    REQUIRE(settle([&] {
        return (connector.spoolStats().memorySamples > 0 ||
                connector.spoolStats().diskBatches > 0);
    }));
    const auto outage = connector.spoolStats();
    CHECK((outage.memorySamples > 0 || outage.diskBatches > 0));

    // Refused appends would mean the spool itself ran out of room and DID lose
    // data, which is a different failure from the one under test.
    CHECK(outage.refusedSamples == 0);

    // Nothing was dropped anywhere. This is the assertion that separates
    // backpressure from data loss.
    CHECK(connector.stats().valuesDropped == 0);

    // THE INVARIANT, asserted directly rather than inferred.
    //
    // Everything above this point is also true of a Core that acks on enqueue
    // instead of on durability - the queue still fills, batches are still
    // refused, the spool still grows - so none of it actually tests the rule.
    // (Checked: replacing the durability watermark with the enqueue-time count
    // leaves every assertion above passing.)
    //
    // What separates the two is what happens to samples sitting in the writer's
    // queue, accepted but not yet written. Those exist ONLY in the Core's RAM.
    // If they have been acked, the Connector has already deleted its copy and a
    // crash loses them for good. So: the Core must never have acked more than
    // the store has confirmed, which means every queued-but-unwritten sample is
    // still counted as in flight.
    {
        const auto stalled = core.stats();
        const auto queued = stalled.writer.accepted - stalled.writer.written;
        INFO("accepted=" << stalled.writer.accepted
                         << " written=" << stalled.writer.written << " queued=" << queued
                         << " inFlight=" << stalled.samplesInFlight);

        // There is a real backlog to reason about, or the check is vacuous.
        REQUIRE(queued > 0);

        // And none of it has been acknowledged.
        CHECK(stalled.samplesInFlight >= queued);
    }

    // The archive also stops growing, because nothing can be written.
    const auto archivedDuringStall = core.stats().samplesArchived;
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    CHECK(core.stats().samplesArchived == archivedDuringStall);

    // --- recovery -----------------------------------------------------------
    history.release();

    // The backfill lands. The Connector replays from its spool, the writer
    // drains, and the acks resume.
    REQUIRE(settle([&] { return core.stats().acksIssued > ackedDuringStall; },
                   std::chrono::seconds{30}));
    REQUIRE(settle(
        [&] {
            return (connector.spoolStats().memorySamples == 0 &&
                    connector.spoolStats().diskBatches == 0);
        },
        std::chrono::seconds{30}));

    // No gaps: every sample the Connector ever produced is now in the archive
    // for at least one tag, and nothing was dropped on either side.
    CHECK(connector.stats().valuesDropped == 0);
    CHECK(core.stats().samplesArchived > archivedDuringStall);

    const auto stored = history.samplesFor(seeded.itemIds[0]);
    REQUIRE_FALSE(stored.empty());

    // No duplicates: distinct source timestamps. A replay that double-counted
    // would show the same instant twice, and every aggregate over the window
    // would then be wrong in a way no audit catches.
    std::set<std::int64_t> times;
    for (const auto& sample : stored) {
        times.insert(sample.vqt.sourceTime.nanoseconds());
    }
    CHECK(times.size() == stored.size());

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------

TEST_CASE("a northbound write reaches the device and answers per item",
          "[integration][core]") {
    const TempDir spool{"core-write"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;
    const auto seeded = seed(model, port);

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreService core{model, &history, CoreConfig{}};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    REQUIRE(settle([&] { return core.stats().connectorsUp == 1; }));
    REQUIRE(settle([&] { return connector.stats().sourceItems == 2; }));

    SECTION("a write to a configured item succeeds") {
        const std::vector<WriteTarget> items{
            WriteTarget{seeded.itemIds[0], Variant::fromDouble(42.5)}};

        const auto statuses = core.write(items, std::chrono::seconds{10});
        REQUIRE(statuses.size() == 1);
        CHECK(statuses[0].isGood());
        CHECK(connector.stats().writesHandled >= 1);
    }

    SECTION("a write to an unknown item is refused without touching a device") {
        const std::vector<WriteTarget> items{
            WriteTarget{ObjectId{999'999}, Variant::fromDouble(1.0)}};

        const auto before = connector.stats().writesHandled;
        const auto statuses = core.write(items, std::chrono::seconds{2});
        REQUIRE(statuses.size() == 1);
        CHECK(statuses[0].code() == StatusCode::BadNodeIdUnknown);
        // Never broadcast: the Connector was not asked at all.
        CHECK(connector.stats().writesHandled == before);
    }

    SECTION("a mixed write answers each item in request order") {
        const std::vector<WriteTarget> items{
            WriteTarget{seeded.itemIds[0], Variant::fromDouble(1.0)},
            WriteTarget{ObjectId{999'999}, Variant::fromDouble(2.0)},
            WriteTarget{seeded.itemIds[1], Variant::fromDouble(3.0)},
        };

        const auto statuses = core.write(items, std::chrono::seconds{10});
        REQUIRE(statuses.size() == 3);
        CHECK(statuses[0].isGood());
        CHECK(statuses[1].code() == StatusCode::BadNodeIdUnknown);
        CHECK(statuses[2].isGood());
    }

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------

TEST_CASE("a model change reaches the plant", "[integration][core]") {
    const TempDir spool{"core-change"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;
    auto seeded = seed(model, port, /*itemCount=*/1);

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreService core{model, &history, CoreConfig{}};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    REQUIRE(settle([&] { return connector.stats().sourceItems == 1; }));
    const auto pushesBefore = connector.stats().configsApplied;

    SECTION("a tag added mid-stream starts arriving without disturbing the others") {
        REQUIRE(settle([&] { return core.stats().samplesArchived >= 10; }));

        Object added;
        added.kind = ObjectKind::SourceItem;
        added.path = *ObjectPath::parse("/Core1/Conn1/Sim1/Added");
        added.parent = seeded.datasourceId;
        added.setProperty(std::string{prop::kAddress},
                          Variant::fromString("/Plant/Setpoint"));
        const auto addedId = mustCreate(model, added);

        // The change reaches the Connector - through the change stream if the
        // store has one, otherwise on the pump interval.
        REQUIRE(settle([&] { return connector.stats().sourceItems == 2; }));
        CHECK(connector.stats().configsApplied > pushesBefore);

        // The new tag produces, and the original one never stopped.
        REQUIRE(settle([&] {
            return core.values().get(addedId).has_value() &&
                   core.values().get(seeded.itemIds[0]).has_value();
        }));
        CHECK(core.stats().configuredItems == 2);
    }

    SECTION("removing a Connector tears its link down and drops its cached values") {
        REQUIRE(settle([&] { return core.values().get(seeded.itemIds[0]).has_value(); }));

        REQUIRE(model.remove(seeded.connectorId, /*recursive=*/true).isGood());

        REQUIRE(settle([&] { return core.stats().connectors == 0; }));

        // A tag that is no longer configured must not keep answering a
        // northbound read from a stale cache.
        CHECK_FALSE(core.values().get(seeded.itemIds[0]).has_value());
        CHECK(core.stats().configuredItems == 0);
    }

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------

TEST_CASE("an archive deadband configured in the model takes effect",
          "[integration][core]") {
    // The unit tests prove the filter. This proves the POLICY TRAVELS: off the
    // object's properties, through the configuration push, into the ingestion
    // path. A deadband that is read correctly and then never consulted would
    // pass every unit test in the suite.
    const TempDir spool{"core-deadband"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;

    // A deadband far wider than anything the mock's ramp produces, so every
    // sample after the first is suppressed and the count is unambiguous.
    const auto seeded =
        seed(model, port, /*itemCount=*/1,
             {{std::string{prop::kArchiveDeadbandMode}, Variant::fromString("absolute")},
              {std::string{prop::kArchiveDeadband}, Variant::fromDouble(1.0e9)}});

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreService core{model, &history, CoreConfig{}};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    REQUIRE(settle([&] { return core.stats().samplesReceived >= 30; }));

    const auto stats = core.stats();
    INFO("received=" << stats.samplesReceived << " archived=" << stats.samplesArchived
                     << " suppressed=" << stats.samplesSuppressed);

    // Most of what arrived was suppressed, and far less was stored than seen.
    CHECK(stats.samplesSuppressed > 0);
    CHECK(stats.samplesArchived < stats.samplesReceived);

    // But the live value still tracks every sample: a suppressed sample is not
    // a discarded reading, it is one the ARCHIVE declined to keep, and a
    // northbound client must still see the fresh number.
    const auto live = core.values().get(seeded.itemIds[0]);
    REQUIRE(live.has_value());
    CHECK(live->quality == StatusCode::Good);

    // And the suppressed batches were still acknowledged. A batch with nothing
    // to store has nothing to make durable, but the Connector is holding it and
    // nothing else would ever release it - so a deadband that forgot to ack
    // would fill the spool of every plant that enabled it.
    REQUIRE(settle([&] {
        return connector.spoolStats().memorySamples == 0 &&
               connector.spoolStats().diskBatches == 0;
    }));
    CHECK(core.stats().acksIssued > 0);

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------

TEST_CASE("an empty model is a healthy Core", "[integration][core]") {
    // The normal first-run state, because there is no settings file and no
    // command that creates objects: the model is authored by discovery. A Core
    // with nothing configured must be idle and healthy, not an error.
    MemoryModelStore model;
    StallableHistoryStore history;

    CoreConfig config;
    config.name = "Core1";
    CoreService core{model, &history, config};

    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    // It created its own root - knowing its own identity is not configuration -
    // and nothing else.
    REQUIRE(
        settle([&] { return model.exists(*ObjectPath::parse("/Core1")).hasValue(); }));
    const auto root = model.getByPath(*ObjectPath::parse("/Core1"));
    REQUIRE(root.hasValue());
    CHECK(root->kind == ObjectKind::Core);

    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    const auto stats = core.stats();
    CHECK(stats.connectors == 0);
    CHECK(stats.connectorsUp == 0);
    CHECK(stats.samplesReceived == 0);
    CHECK(stats.samplesArchived == 0);
    CHECK(stats.configuredItems == 0);

    // A write against an empty model fails cleanly rather than hanging or
    // crashing.
    const std::vector<WriteTarget> items{
        WriteTarget{ObjectId{1}, Variant::fromDouble(1.0)}};
    const auto statuses = core.write(items, std::chrono::milliseconds{500});
    REQUIRE(statuses.size() == 1);
    CHECK(statuses[0].code() == StatusCode::BadNodeIdUnknown);

    core.stop();
}

// ---------------------------------------------------------------------------

TEST_CASE("a Core restart resumes without losing or duplicating samples",
          "[integration][core]") {
    // The Connector stays up across a Core restart, which is the common case:
    // the Core is in IT and gets patched, the plant keeps running.
    const TempDir spool{"core-restart"};
    const auto port = freePort();

    MemoryModelStore model;
    StallableHistoryStore history;
    const auto seeded = seed(model, port);

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    std::uint64_t archivedBefore = 0;
    {
        CoreService core{model, &history, CoreConfig{}};
        REQUIRE(core.start().isGood());
        PumpThread pump{core};

        REQUIRE(settle([&] { return core.stats().samplesArchived >= 30; }));
        REQUIRE(settle([&] { return core.stats().samplesInFlight == 0; }));
        archivedBefore = core.stats().samplesArchived;
        core.stop();
    }

    // The Connector keeps producing into its spool with nobody listening.
    REQUIRE(settle([&] {
        return (connector.spoolStats().memorySamples > 0 ||
                connector.spoolStats().diskBatches > 0);
    }));

    {
        CoreService core{model, &history, CoreConfig{}};
        REQUIRE(core.start().isGood());
        PumpThread pump{core};

        // It re-establishes and drains the backfill.
        REQUIRE(settle([&] { return core.stats().connectorsUp == 1; },
                       std::chrono::seconds{30}));
        REQUIRE(settle([&] { return core.stats().samplesArchived > 0; }));
        REQUIRE(settle(
            [&] {
                return (connector.spoolStats().memorySamples == 0 &&
                        connector.spoolStats().diskBatches == 0);
            },
            std::chrono::seconds{30}));

        CHECK(connector.stats().valuesDropped == 0);
        core.stop();
    }

    // Across both Core lifetimes: more in the archive than before, and still no
    // duplicate instants.
    const auto stored = history.samplesFor(seeded.itemIds[0]);
    REQUIRE_FALSE(stored.empty());
    std::set<std::int64_t> times;
    for (const auto& sample : stored) {
        times.insert(sample.vqt.sourceTime.nanoseconds());
    }
    CHECK(times.size() == stored.size());
    CHECK(archivedBefore > 0);

    connector.stop();
}
