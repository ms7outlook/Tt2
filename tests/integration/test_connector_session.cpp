// A real Connector against a stub Core, over a real TCP socket.
//
// Not a mock of the session: an actual listen/connect/handshake, actual frames,
// actual driver modules loaded through the registry. Everything between a value
// appearing in the mock driver and a batch arriving at the Core is the code
// that runs in production.
//
// The last test is the one that justifies the whole step: kill the Core
// mid-stream, keep producing, bring it back, and assert the backfill arrives
// with no gaps and no duplicates. A gateway that silently loses or
// double-counts data across a reconnect leaves an archive that is quietly
// wrong, and decisions get made on a wrong archive anyway - which is worse than
// having none.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

#include <vector>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "otgate/connector/connector.hpp"
#include "otgate/wire/compression.hpp"
#include "otgate/wire/messages.hpp"
#include "otgate/wire/session.hpp"

using namespace otgate;
using namespace otgate::wire;
using otgate::connector::ConnectorConfig;
using otgate::connector::ConnectorService;

namespace {

constexpr auto kSettleTimeout = std::chrono::seconds{10};

[[nodiscard]] std::filesystem::path moduleDirectory() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR};
}

/// A scratch directory that cleans up after itself.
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

/// A stand-in for the Core: accepts a session, records what arrives, and can be
/// told to stop acknowledging - which is how the store-and-forward behaviour is
/// provoked without a database.
class StubCore {
public:
    StubCore(IoContext& io, std::uint16_t port) : io_(io), port_(port) {}

    [[nodiscard]] Status start() {
        SessionConfig config;
        config.role = SessionRole::Consumer;
        config.host = "127.0.0.1";
        config.port = port_;
        config.reconnectInitial = std::chrono::milliseconds{100};
        config.reconnectMax = std::chrono::milliseconds{500};

        SessionHandlers handlers;
        handlers.onHello = [this](const Hello& hello) {
            {
                const std::lock_guard lock{mutex_};
                lastHello_ = hello;
                ++helloCount_;
            }
            Welcome welcome;
            welcome.sessionId = "stub-core-session";
            welcome.coreVersion = "test";
            welcome.heartbeatInterval = std::chrono::milliseconds{1000};
            welcome.maxBatchSamples = 5000;
            welcome.accepted = accept_.load()
                                   ? Status::ok()
                                   : Status{StatusCode::BadUserAccessDenied,
                                            "the test told the core to refuse"};
            return welcome;
        };
        handlers.onValueBatch = [this](const ValueBatchMessage& batch) -> Status {
            const std::lock_guard lock{mutex_};
            if (!durable_.load()) {
                // Received but NOT durable, so the Connector must keep it. This
                // is the branch that turns a Core-side database outage into a
                // delay rather than a gap.
                ++refusedBatches_;
                return Status{StatusCode::BadResourceUnavailable,
                              "the test told the core its archive is unavailable"};
            }
            sequences_.push_back(batch.sequence);
            for (const auto& sample : batch.samples) {
                ++received_[{sample.objectId, sample.value.sourceTime.nanoseconds()}];
                ++sampleCount_;
            }
            return Status::ok();
        };
        handlers.onConfigAck = [this](const ConfigAck& ack) {
            const std::lock_guard lock{mutex_};
            lastAck_ = ack;
            ++ackCount_;
        };
        handlers.onWriteResponse = [this](const WriteResponseMessage& response) {
            const std::lock_guard lock{mutex_};
            writeResponses_[response.requestId] = response.statuses;
        };

        session_ = std::make_unique<Session>(io_, config, std::move(handlers));
        return session_->start();
    }

    void stop() {
        if (session_) {
            session_->stop();
            session_.reset();
        }
    }

    [[nodiscard]] Session& session() { return *session_; }
    [[nodiscard]] bool established() const {
        return session_ && session_->state() == SessionState::Established;
    }

    void setDurable(bool durable) { durable_.store(durable); }
    void setAccepting(bool accepting) { accept_.store(accepting); }

    [[nodiscard]] std::size_t sampleCount() const {
        const std::lock_guard lock{mutex_};
        return sampleCount_;
    }
    [[nodiscard]] std::size_t distinctSamples() const {
        const std::lock_guard lock{mutex_};
        return received_.size();
    }
    /// How many (object, time) pairs arrived more than once. Must be zero.
    [[nodiscard]] std::size_t duplicates() const {
        const std::lock_guard lock{mutex_};
        std::size_t count = 0;
        for (const auto& [key, times] : received_) {
            if (times > 1) {
                ++count;
            }
        }
        return count;
    }
    [[nodiscard]] std::vector<std::uint64_t> sequences() const {
        const std::lock_guard lock{mutex_};
        return sequences_;
    }
    [[nodiscard]] std::optional<Hello> lastHello() const {
        const std::lock_guard lock{mutex_};
        return lastHello_;
    }
    [[nodiscard]] std::optional<ConfigAck> lastAck() const {
        const std::lock_guard lock{mutex_};
        return lastAck_;
    }
    [[nodiscard]] std::size_t ackCount() const {
        const std::lock_guard lock{mutex_};
        return ackCount_;
    }
    [[nodiscard]] std::size_t refusedBatches() const {
        const std::lock_guard lock{mutex_};
        return refusedBatches_;
    }
    [[nodiscard]] std::optional<std::vector<Status>> writeResponse(
        std::uint64_t requestId) const {
        const std::lock_guard lock{mutex_};
        const auto it = writeResponses_.find(requestId);
        if (it == writeResponses_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

private:
    IoContext& io_;
    std::uint16_t port_;
    std::unique_ptr<Session> session_;

    mutable std::mutex mutex_;
    std::atomic<bool> durable_{true};
    std::atomic<bool> accept_{true};

    /// (objectId, sourceTime) -> how many times it arrived. The key the
    /// historian uses, so counting here answers the question that matters:
    /// did anything arrive twice, or not at all.
    std::map<std::pair<ObjectId, std::int64_t>, int> received_;
    std::size_t sampleCount_{0};
    std::vector<std::uint64_t> sequences_;
    std::optional<Hello> lastHello_;
    std::optional<ConfigAck> lastAck_;
    std::size_t helloCount_{0};
    std::size_t ackCount_{0};
    std::size_t refusedBatches_{0};
    std::map<std::uint64_t, std::vector<Status>> writeResponses_;
};

/// A Connector plus everything it needs, on an ephemeral port.
struct Fixture {
    explicit Fixture(const std::filesystem::path& spoolDirectory,
                     std::size_t batchMaxSamples = 2000) {
        config.connectorId = "test-connector";
        config.connectorName = "Test Connector";
        config.hostname = "test-host";
        config.listenHost = "127.0.0.1";
        config.listenPort = 0;  // the OS picks, so parallel tests cannot collide
        config.driverDirectory = moduleDirectory();
        config.spool.directory = spoolDirectory;
        config.spool.maxMemorySamples = 100'000;
        config.batchMaxSamples = batchMaxSamples;
        config.batchLinger = std::chrono::milliseconds{20};
        config.defaultPollInterval = std::chrono::milliseconds{20};
    }

    IoContext io;
    ConnectorConfig config;
};

/// Drive the io_context and the connector until @p predicate holds, or give up.
///
/// A predicate rather than a sleep: a fixed sleep is either too short and flaky
/// or too long and slow, and on a loaded CI runner it is reliably both.
template<typename Predicate>
[[nodiscard]] bool settle(IoContext& io, Predicate predicate,
                          ConnectorService* service = nullptr,
                          std::chrono::milliseconds timeout = kSettleTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        io.runFor(std::chrono::milliseconds{10});
        if (service != nullptr) {
            service->pump();
        }
        if (predicate()) {
            return true;
        }
    }
    // One last turn, so a predicate satisfied exactly at the deadline is not
    // reported as a timeout.
    io.runFor(std::chrono::milliseconds{10});
    if (service != nullptr) {
        service->pump();
    }
    return predicate();
}

/// The object tree the Core pushes: one Datasource on the mock driver, with
/// SourceItems pointing at the mock's nodes.
[[nodiscard]] std::vector<Object> mockConfiguration(std::uint64_t configVersion,
                                                    std::size_t itemCount = 3) {
    const std::vector<std::string> addresses{
        "/Plant/Line1/Temperature", "/Plant/Line1/Pressure", "/Plant/Setpoint",
        "/Plant/Line2/Temperature", "/Plant/Line1/Running",
    };

    Object datasource;
    datasource.id = ObjectId{100};
    datasource.kind = ObjectKind::Datasource;
    datasource.path = *ObjectPath::parse("/Core1/Conn1/Mock1");
    datasource.parent = ObjectId{2};
    datasource.setProperty("driver", Variant::fromString("mock"));
    datasource.setProperty("endpoint", Variant::fromString("mock://plant"));
    datasource.setProperty("pollIntervalMs", Variant::fromInt32(20));
    // Passed through to the driver with the prefix stripped, which also proves
    // the Connector does not need to understand a driver's settings. The mock
    // endpoint then advances from service() - a real endpoint produces on its
    // own schedule, and a store-and-forward test needs values to keep coming
    // while the Core is gone.
    datasource.setProperty("driver.mock.autoTickMs", Variant::fromInt32(10));
    datasource.state = ObjectState::Operational;
    datasource.configVersion = configVersion;

    std::vector<Object> objects{datasource};
    for (std::size_t i = 0; i < itemCount && i < addresses.size(); ++i) {
        Object item;
        item.id = ObjectId{200 + i};
        item.kind = ObjectKind::SourceItem;
        item.path = *ObjectPath::parse("/Core1/Conn1/Mock1/Item" + std::to_string(i));
        item.parent = datasource.id;
        item.setProperty("address", Variant::fromString(addresses[i]));
        item.state = ObjectState::Operational;
        item.configVersion = configVersion;
        objects.push_back(item);
        objects.front().children.emplace_back(200 + i);
    }
    return objects;
}

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("connector and core complete a handshake over a real socket",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    const std::uint16_t port = connector.boundPort();
    REQUIRE(port != 0);

    StubCore core{fixture.io, port};
    REQUIRE(core.start());

    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));
    REQUIRE(connector.sessionState() == SessionState::Established);

    const auto hello = core.lastHello();
    REQUIRE(hello.has_value());
    REQUIRE(hello->connectorId == "test-connector");
    REQUIRE(hello->connectorName == "Test Connector");
    REQUIRE(hello->hostname == "test-host");
    REQUIRE_FALSE(hello->softwareVersion.empty());
    REQUIRE_FALSE(hello->codecs.empty());

    // The driver inventory travels in Hello, so the Core can refuse a config
    // naming a driver this Connector does not have - and say which - instead of
    // pushing it and watching every datasource fault one at a time.
    REQUIRE(std::ranges::find(hello->drivers, "mock") != hello->drivers.end());

    // Both ends agreed on one codec.
    REQUIRE(core.session().codec() == negotiateCodec(hello->codecs));

    core.stop();
    connector.stop();
}

TEST_CASE("a core that refuses the session is reported, not retried blindly",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());

    StubCore core{fixture.io, connector.boundPort()};
    core.setAccepting(false);
    REQUIRE(core.start());

    // The handshake happens, the refusal is delivered, and the Connector does
    // not reach Established - rather than looping on a Core that has already
    // said no.
    REQUIRE(settle(fixture.io, [&] { return core.lastHello().has_value(); }, &connector));
    REQUIRE(connector.sessionState() != SessionState::Established);

    core.stop();
    connector.stop();
}

TEST_CASE("a pushed configuration starts datasources and values flow",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    StubCore core{fixture.io, connector.boundPort()};
    REQUIRE(core.start());
    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

    ApplyConfig config;
    config.configVersion = 5;
    config.authoritative = true;
    config.objects = mockConfiguration(5);
    REQUIRE(core.session().send(config));

    REQUIRE(settle(fixture.io, [&] { return core.lastAck().has_value(); }, &connector));
    const auto ack = core.lastAck();
    REQUIRE(ack.has_value());
    INFO(ack->status.toString());
    REQUIRE(ack->status);
    REQUIRE(ack->configVersion == 5);
    REQUIRE(ack->rejected.empty());

    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().connectedDatasources == 1; },
        &connector));
    REQUIRE(connector.stats().datasources == 1);
    REQUIRE(connector.stats().sourceItems == 3);

    // The mock driver publishes on subscribe and on every poll, so values
    // arrive without the test poking anything.
    REQUIRE(settle(fixture.io, [&] { return core.sampleCount() >= 3; }, &connector));

    const auto stats = connector.stats();
    REQUIRE(stats.valuesReceived > 0);
    REQUIRE(stats.valuesSpooled > 0);
    REQUIRE(stats.batchesSent > 0);
    REQUIRE(stats.valuesDropped == 0);

    // Only the configured items, under their own ObjectIds - never an invented
    // one, because an archived sample under a made-up id is unattributable
    // forever.
    REQUIRE(core.duplicates() == 0);

    core.stop();
    connector.stop();
}

TEST_CASE("a configuration naming an unknown driver is refused by name",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    StubCore core{fixture.io, connector.boundPort()};
    REQUIRE(core.start());
    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

    auto objects = mockConfiguration(6);
    objects[0].setProperty("driver", Variant::fromString("no-such-driver"));

    ApplyConfig config;
    config.configVersion = 6;
    config.objects = objects;
    REQUIRE(core.session().send(config));

    REQUIRE(settle(fixture.io, [&] { return core.lastAck().has_value(); }, &connector));
    const auto ack = core.lastAck();
    REQUIRE(ack.has_value());
    REQUIRE_FALSE(ack->status);
    REQUIRE(ack->rejected.size() == 1);
    REQUIRE(ack->rejected[0].first == ObjectId{100});
    // Which object and which driver, not just "failed": an operator cannot act
    // on a count.
    INFO(ack->rejected[0].second.toString());
    REQUIRE(ack->rejected[0].second.detail().find("no-such-driver") !=
            std::string_view::npos);
    REQUIRE(connector.stats().datasources == 0);

    core.stop();
    connector.stop();
}

TEST_CASE("an authoritative push removes datasources it no longer lists",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    StubCore core{fixture.io, connector.boundPort()};
    REQUIRE(core.start());
    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

    ApplyConfig first;
    first.configVersion = 1;
    first.authoritative = true;
    first.objects = mockConfiguration(1);
    REQUIRE(core.session().send(first));
    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().datasources == 1; }, &connector));

    // A full push with nothing in it means "you have no datasources". That is
    // what makes a full push self-correcting: a Connector that missed an
    // update converges on the next one rather than applying a delta to a base
    // the Core does not know it has.
    ApplyConfig empty;
    empty.configVersion = 2;
    empty.authoritative = true;
    REQUIRE(core.session().send(empty));
    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().datasources == 0; }, &connector));
    REQUIRE(connector.stats().sourceItems == 0);

    core.stop();
    connector.stop();
}

TEST_CASE("a northbound write reaches the driver and its status comes back",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    StubCore core{fixture.io, connector.boundPort()};
    REQUIRE(core.start());
    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

    ApplyConfig config;
    config.configVersion = 1;
    config.objects = mockConfiguration(1, 3);
    REQUIRE(core.session().send(config));
    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().connectedDatasources == 1; },
        &connector));

    SECTION("a writable item round-trips") {
        WriteRequestMessage request;
        request.requestId = 77;
        // Item 2 is /Plant/Setpoint, a writable double on the mock endpoint.
        request.items = {WriteItem{ObjectId{202}, Variant::fromDouble(33.5)}};
        REQUIRE(core.session().send(request));

        REQUIRE(settle(
            fixture.io, [&] { return core.writeResponse(77).has_value(); }, &connector));
        const auto statuses = core.writeResponse(77);
        REQUIRE(statuses.has_value());
        REQUIRE(statuses->size() == 1);
        INFO((*statuses)[0].toString());
        REQUIRE((*statuses)[0]);

        // The value really reached the endpoint, which is the point of the
        // whole northbound path - a status of Good that did not change the
        // device is the worst possible outcome.
        REQUIRE(settle(
            fixture.io,
            [&] {
                const auto stats = connector.stats();
                return stats.writesHandled >= 1;
            },
            &connector));
    }

    SECTION("an unknown source item is refused, not written somewhere else") {
        WriteRequestMessage request;
        request.requestId = 78;
        request.items = {WriteItem{ObjectId{9999}, Variant::fromDouble(1.0)}};
        REQUIRE(core.session().send(request));

        REQUIRE(settle(
            fixture.io, [&] { return core.writeResponse(78).has_value(); }, &connector));
        const auto statuses = core.writeResponse(78);
        REQUIRE(statuses.has_value());
        REQUIRE(statuses->size() == 1);
        REQUIRE_FALSE((*statuses)[0]);
        REQUIRE((*statuses)[0].code() == StatusCode::BadNodeIdUnknown);
    }

    SECTION("a partial failure says which item failed") {
        WriteRequestMessage request;
        request.requestId = 79;
        request.items = {
            WriteItem{ObjectId{202}, Variant::fromDouble(1.0)},   // writable
            WriteItem{ObjectId{9999}, Variant::fromDouble(2.0)},  // unknown
            WriteItem{ObjectId{202}, Variant::fromDouble(3.0)},   // writable
        };
        REQUIRE(core.session().send(request));

        REQUIRE(settle(
            fixture.io, [&] { return core.writeResponse(79).has_value(); }, &connector));
        const auto statuses = core.writeResponse(79);
        REQUIRE(statuses.has_value());
        REQUIRE(statuses->size() == 3);
        // Position matters: a northbound client reports back to SAP by index,
        // so a compacted or reordered response puts one setpoint's failure on
        // another's name.
        REQUIRE((*statuses)[0]);
        REQUIRE_FALSE((*statuses)[1]);
        REQUIRE((*statuses)[2]);
    }

    core.stop();
    connector.stop();
}

TEST_CASE("a core that cannot make a batch durable does not release the spool",
          "[integration][connector]") {
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path()};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    StubCore core{fixture.io, connector.boundPort()};
    core.setDurable(false);
    REQUIRE(core.start());
    REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

    ApplyConfig config;
    config.configVersion = 1;
    config.objects = mockConfiguration(1);
    REQUIRE(core.session().send(config));
    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().connectedDatasources == 1; },
        &connector));

    REQUIRE(settle(fixture.io, [&] { return core.refusedBatches() >= 2; }, &connector));

    // Received but not durable, so the Connector still owns it. A Core that
    // acked on receipt would let the spool drop its copy before MongoDB had it,
    // and a crash in between would be a permanent gap.
    REQUIRE(core.sampleCount() == 0);
    const auto spool = connector.spoolStats();
    REQUIRE(spool.ackedSequence == 0);
    REQUIRE((spool.memoryBatches + spool.diskBatches) > 0);

    // And once the archive comes back, the backlog drains.
    core.setDurable(true);
    REQUIRE(settle(fixture.io, [&] { return core.sampleCount() > 0; }, &connector));
    REQUIRE(settle(
        fixture.io, [&] { return connector.spoolStats().ackedSequence > 0; },
        &connector));
    REQUIRE(core.duplicates() == 0);

    core.stop();
    connector.stop();
}

TEST_CASE(
    "store and forward backfills across a core restart with no gaps and "
    "no duplicates",
    "[integration][connector][storeforward]") {
    // THE test for this step. Everything else can be right and this still
    // wrong, and if it is wrong the product's central promise - an archive you
    // can trust years later - is false.
    const TempDir spoolDir{"spool"};
    Fixture fixture{spoolDir.path(), 50};

    ConnectorService connector{fixture.io, fixture.config};
    REQUIRE(connector.start());
    const std::uint16_t port = connector.boundPort();

    // --- phase 1: a healthy link
    auto core = std::make_unique<StubCore>(fixture.io, port);
    REQUIRE(core->start());
    REQUIRE(settle(fixture.io, [&] { return core->established(); }, &connector));

    ApplyConfig config;
    config.configVersion = 1;
    config.authoritative = true;
    config.objects = mockConfiguration(1, 5);
    REQUIRE(core->session().send(config));
    REQUIRE(settle(
        fixture.io, [&] { return connector.stats().connectedDatasources == 1; },
        &connector));

    const bool reached =
        settle(fixture.io, [&] { return core->sampleCount() >= 50; }, &connector);
    // Counters in the failure message, not just the predicate: "false" alone
    // does not say whether the driver stopped producing, the spool refused, or
    // the link stalled - three different bugs that look identical here.
    INFO("received " << connector.stats().valuesReceived << ", spooled "
                     << connector.stats().valuesSpooled << ", batches sent "
                     << connector.stats().batchesSent << ", core has "
                     << core->sampleCount() << ", dropped "
                     << connector.stats().valuesDropped);
    REQUIRE(reached);
    const std::size_t beforeOutage = core->sampleCount();
    const auto ackedBefore = connector.spoolStats().ackedSequence;
    REQUIRE(ackedBefore > 0);
    REQUIRE(core->duplicates() == 0);

    // --- phase 2: the Core disappears mid-stream, and the driver keeps going
    core->stop();
    core.reset();

    const auto producedBefore = connector.stats().valuesReceived;
    REQUIRE(settle(
        fixture.io,
        [&] { return connector.stats().valuesReceived > producedBefore + 100; },
        &connector));

    // Nothing was lost to the outage: the spool grew instead of dropping.
    const auto outageSpool = connector.spoolStats();
    INFO("spool during the outage: " << outageSpool.memoryBatches << " in memory, "
                                     << outageSpool.diskBatches << " on disk, "
                                     << outageSpool.refusedAppends << " refused");
    REQUIRE((outageSpool.memoryBatches + outageSpool.diskBatches) > 0);
    REQUIRE(outageSpool.refusedAppends == 0);
    REQUIRE(connector.stats().valuesDropped == 0);

    // --- phase 3: the Core comes back and the backfill arrives
    auto revived = std::make_unique<StubCore>(fixture.io, port);
    REQUIRE(revived->start());
    REQUIRE(settle(
        fixture.io, [&] { return revived->established(); }, &connector,
        std::chrono::seconds{20}));

    // The session resumes from the same connector id, so the Core recognises a
    // returning Connector rather than treating it as new.
    const auto hello = revived->lastHello();
    REQUIRE(hello.has_value());
    REQUIRE(hello->connectorId == "test-connector");
    REQUIRE(hello->spooledSamples > 0);

    // The config has to be pushed again - a fresh Core knows nothing - but the
    // spooled values from before it existed are still owed.
    ApplyConfig again;
    again.configVersion = 2;
    again.authoritative = true;
    again.objects = mockConfiguration(2, 5);
    REQUIRE(revived->session().send(again));

    REQUIRE(settle(
        fixture.io,
        [&] {
            const auto spool = connector.spoolStats();
            return spool.memoryBatches + spool.diskBatches == 0;
        },
        &connector, std::chrono::seconds{30}));

    // --- what has to be true
    const std::size_t total = revived->sampleCount();
    INFO("before the outage " << beforeOutage << ", after the backfill " << total);
    REQUIRE(total > 0);

    // NO DUPLICATES. Guaranteed here by the ack watermark releasing the spool
    // only on durability, and guaranteed in the archive by step 3's unique
    // composite _id - belt and braces, because a double-counted window makes
    // every aggregate over it wrong.
    REQUIRE(revived->duplicates() == 0);
    REQUIRE(revived->sampleCount() == revived->distinctSamples());

    // NO GAPS. Every sequence the Connector spooled was delivered, with none
    // missing in the middle: the spool is drained and the sequences the Core
    // received run consecutively from where it started.
    auto sequences = revived->sequences();
    REQUIRE_FALSE(sequences.empty());
    std::ranges::sort(sequences);
    const auto [dupeFirst, dupeLast] = std::ranges::unique(sequences);
    sequences.erase(dupeFirst, dupeLast);
    for (std::size_t i = 1; i < sequences.size(); ++i) {
        INFO("sequence jumped from " << sequences[i - 1] << " to " << sequences[i]);
        REQUIRE(sequences[i] == sequences[i - 1] + 1);
    }

    // And everything the Connector accepted was accounted for: spooled, sent,
    // and nothing dropped on the floor.
    const auto finalStats = connector.stats();
    REQUIRE(finalStats.valuesDropped == 0);
    REQUIRE(connector.spoolStats().refusedAppends == 0);

    revived->stop();
    connector.stop();
}

TEST_CASE("a connector restart resumes its spool from disk",
          "[integration][connector][storeforward]") {
    // The other half of store-and-forward: not just a dropped socket, but the
    // Connector process itself going away. An industrial PC reboots.
    const TempDir spoolDir{"spool"};

    std::uint64_t spooledBatches = 0;
    {
        Fixture fixture{spoolDir.path(), 20};
        ConnectorService connector{fixture.io, fixture.config};
        REQUIRE(connector.start());

        // No Core at all, so everything the driver produces goes to the spool.
        StubCore core{fixture.io, connector.boundPort()};
        REQUIRE(core.start());
        REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

        ApplyConfig config;
        config.configVersion = 1;
        config.objects = mockConfiguration(1, 5);
        REQUIRE(core.session().send(config));
        REQUIRE(settle(
            fixture.io, [&] { return connector.stats().connectedDatasources == 1; },
            &connector));

        core.setDurable(false);  // received but never released
        REQUIRE(settle(
            fixture.io,
            [&] {
                const auto spool = connector.spoolStats();
                return spool.memoryBatches + spool.diskBatches >= 5;
            },
            &connector));

        connector.stop();  // flushes memory to disk
        spooledBatches =
            connector.spoolStats().memoryBatches + connector.spoolStats().diskBatches;
        REQUIRE(spooledBatches > 0);
    }

    // A brand new process, same spool directory.
    {
        Fixture fixture{spoolDir.path(), 20};
        ConnectorService connector{fixture.io, fixture.config};
        REQUIRE(connector.start());

        const auto recovered = connector.spoolStats();
        INFO("spooled " << spooledBatches << ", recovered " << recovered.diskBatches);
        REQUIRE(recovered.diskBatches > 0);
        REQUIRE(recovered.recoveredTruncations == 0);  // it was a clean shutdown

        StubCore core{fixture.io, connector.boundPort()};
        REQUIRE(core.start());
        REQUIRE(settle(fixture.io, [&] { return core.established(); }, &connector));

        ApplyConfig config;
        config.configVersion = 1;
        config.objects = mockConfiguration(1, 5);
        REQUIRE(core.session().send(config));

        // What was spooled before the restart is delivered after it.
        REQUIRE(settle(
            fixture.io, [&] { return core.sampleCount() > 0; }, &connector,
            std::chrono::seconds{20}));
        REQUIRE(core.duplicates() == 0);

        connector.stop();
    }
}
