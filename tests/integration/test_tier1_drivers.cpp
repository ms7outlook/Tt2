// The whole stack, carrying data from a REAL PROTOCOL to the archive.
//
// Everything before this point proved a piece: the drivers against their
// servers, the Connector against the Core, the Core against the archive. This
// is the first test where a value starts life in a Modbus holding register or
// an OPC UA node and ends up in the history store, having crossed a socket, a
// driver, a spool, the wire protocol, the deadband and the writer.
//
// And the reverse: a northbound write reaching the actual register and the
// actual UA node, because a gateway that can only read is half a product and
// the half the user asked for twice is the other one.
//
// Nothing here is mocked. The Modbus slave is libmodbus's own server, the UA
// server is open62541's, and both drivers are loaded from their built modules
// through the registry exactly as a deployed Connector loads them.
//
// No sleeps: every wait is settle(), which polls and fails with a message
// naming where the pipeline stopped. A suite built on sleeps is slow, flaky, or
// both.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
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
#include "modbus_server.hpp"
#include "opcua_server.hpp"

using namespace otgate;
using otgate::connector::ConnectorConfig;
using otgate::connector::ConnectorService;
using otgate::core::CoreConfig;
using otgate::core::CoreService;
using otgate::core::WriteTarget;
using otgate::repository::MemoryHistoryStore;
using otgate::repository::MemoryModelStore;

namespace {

constexpr auto kSettleTimeout = std::chrono::seconds{30};

[[nodiscard]] std::filesystem::path moduleDirectory() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR};
}

class TempDir {
public:
    explicit TempDir(std::string_view tag) {
        static std::atomic<int> g_sequence{0};
        path_ = std::filesystem::temp_directory_path() /
                ("otgate-" + std::string{tag} + "-" + std::to_string(::getpid()) + "-" +
                 std::to_string(g_sequence.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// A free TCP port, found by binding one and letting it go.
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

[[nodiscard]] ObjectId mustCreate(MemoryModelStore& model, const Object& object) {
    auto id = model.create(object);
    INFO("creating " << object.path.toString() << ": " << id.status().toString());
    REQUIRE(id.hasValue());
    return *id;
}

struct SeededModel {
    ObjectId coreId;
    ObjectId connectorId;
    ObjectId datasourceId;
    std::vector<ObjectId> itemIds;
};

/// Seed /Core1/Conn1/<name> with one datasource and its items.
///
/// Seeded straight into the ModelStore, exactly as discovery will seed it -
/// there is no configuration file anywhere in this product, by design.
[[nodiscard]] SeededModel seed(
    MemoryModelStore& model, std::uint16_t connectorPort,
    const std::string& datasourceName, const std::string& driverId,
    const std::string& endpoint, const std::vector<std::string>& addresses,
    const std::vector<std::pair<std::string, Variant>>& datasourceProperties = {}) {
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
    datasource.path = *ObjectPath::parse("/Core1/Conn1/" + datasourceName);
    datasource.parent = seeded.connectorId;
    datasource.setProperty(std::string{prop::kDriver}, Variant::fromString(driverId));
    datasource.setProperty(std::string{prop::kEndpoint}, Variant::fromString(endpoint));
    datasource.setProperty(std::string{prop::kPollInterval}, Variant::fromInt64(50));
    for (const auto& [key, value] : datasourceProperties) {
        datasource.setProperty(key, value);
    }
    seeded.datasourceId = mustCreate(model, datasource);

    for (std::size_t index = 0; index < addresses.size(); ++index) {
        Object item;
        item.kind = ObjectKind::SourceItem;
        item.path = *ObjectPath::parse("/Core1/Conn1/" + datasourceName + "/Tag" +
                                       std::to_string(index + 1));
        item.parent = seeded.datasourceId;
        item.setProperty(std::string{prop::kAddress},
                         Variant::fromString(addresses[index]));
        seeded.itemIds.push_back(mustCreate(model, item));
    }

    return seeded;
}

/// A Connector on its own threads, as apps/connector/main.cpp runs it.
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

    [[nodiscard]] connector::ConnectorStats stats() const { return service_->stats(); }

private:
    wire::IoContext io_;
    std::unique_ptr<ConnectorService> service_;
    std::atomic<bool> stopping_{false};
    std::thread ioThread_;
    std::thread pumpThread_;
};

class PumpThread {
public:
    explicit PumpThread(CoreService& core)
        : thread_([this, &core] {
              while (!stop_.load()) {
                  core.pump();
                  std::this_thread::sleep_for(std::chrono::milliseconds{20});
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

/// Everything a pipeline test needs to say WHERE it stopped.
///
/// A bare "expected 20 samples, got 0" names none of the six places a value can
/// be lost, and reproducing an integration failure to find out costs more than
/// printing this does.
[[nodiscard]] std::string describe(const CoreService& core,
                                   const ConnectorRunner& connector) {
    const auto coreStats = core.stats();
    const auto connectorStats = connector.stats();
    return "connector: datasources=" + std::to_string(connectorStats.datasources) +
           " up=" + std::to_string(connectorStats.connectedDatasources) +
           " items=" + std::to_string(connectorStats.sourceItems) +
           " values=" + std::to_string(connectorStats.valuesReceived) +
           " batches=" + std::to_string(connectorStats.batchesSent) +
           " | core: connectorsUp=" + std::to_string(coreStats.connectorsUp) +
           " configured=" + std::to_string(coreStats.configuredItems) +
           " received=" + std::to_string(coreStats.samplesReceived) +
           " archived=" + std::to_string(coreStats.samplesArchived);
}

}  // namespace

// ---------------------------------------------------------------------------
// Modbus, end to end
// ---------------------------------------------------------------------------

TEST_CASE("a Modbus register reaches the archive and a write reaches the register",
          "[integration][tier1][modbus]") {
    test::ModbusTestServer device;
    REQUIRE(device.start());
    device.setHolding(0, 1234);
    device.setHolding(1, 5678);
    device.setCoil(0, true);

    const TempDir spool{"tier1-modbus"};
    const auto port = freePort();

    MemoryModelStore model;
    MemoryHistoryStore history;
    const auto seeded =
        seed(model, port, "PLC1", "modbus", device.endpoint(),
             {"unit:1/holding:0:int16", "unit:1/holding:1:int16", "unit:1/coil:0"});

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreConfig coreConfig;
    coreConfig.name = "Core1";
    coreConfig.writer.batchSize = 10;
    coreConfig.writer.linger = std::chrono::milliseconds{25};

    CoreService core{model, &history, coreConfig};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    // The Connector was started knowing only where to listen. Everything about
    // the PLC - that it exists, its address, which registers to read - arrived
    // from the Core.
    REQUIRE(settle([&] { return core.stats().connectorsUp == 1; }));
    INFO(describe(core, connector));
    REQUIRE(settle([&] { return connector.stats().configsApplied >= 1; }));
    REQUIRE(settle([&] { return connector.stats().connectedDatasources == 1; }));

    SECTION("real register values land in the archive") {
        const bool archived = settle([&] { return core.stats().samplesArchived >= 3; });
        INFO(describe(core, connector));
        REQUIRE(archived);

        // The live cache answers with what the device actually holds - not a
        // default, and not the other register's value.
        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[0]);
            return value.has_value() && value->value.asInt64().value_or(0) == 1234;
        }));
        const auto first = core.values().get(seeded.itemIds[0]);
        REQUIRE(first.has_value());
        CHECK(first->quality == StatusCode::Good);
        CHECK(*first->value.asInt64() == 1234);
        // Distinct addresses deliberately: two items reporting the same number
        // would hide a routing mistake behind a coincidence.
        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[1]);
            return value.has_value() && value->value.asInt64().value_or(0) == 5678;
        }));

        const auto coil = core.values().get(seeded.itemIds[2]);
        REQUIRE(coil.has_value());
        CHECK(coil->value.type() == DataType::Boolean);
        CHECK(coil->value.asBool() == true);
    }

    SECTION("a change in the device arrives without anybody asking") {
        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[0]);
            return value.has_value() && value->value.asInt64().value_or(0) == 1234;
        }));

        // The PLC's own value changes, as a process would change it.
        device.setHolding(0, 4321);

        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[0]);
            return value.has_value() && value->value.asInt64().value_or(0) == 4321;
        }));
        INFO(describe(core, connector));
    }

    SECTION("a northbound write reaches the actual holding register") {
        // THE REQUIREMENT, in one assertion: "sap erp mes can read write tags
        // in real time and app also doing that to the original tags on the
        // system". The value is checked in the SLAVE's own memory, so a driver
        // that cached the write and never sent it fails here.
        REQUIRE(settle([&] { return core.stats().configuredItems == 3; }));

        const std::vector<WriteTarget> targets{
            WriteTarget{seeded.itemIds[0], Variant::fromInt16(999)}};
        // Synchronous by design: an ERP that wrote a setpoint has to
        // learn whether the device took it, so write() returns a status
        // per item once the driver has answered - not a receipt.
        const auto statuses = core.write(targets);
        REQUIRE(statuses.size() == 1);
        const Status& writeStatus = statuses[0];
        INFO("write: " << writeStatus.toString() << " | " << describe(core, connector));
        // Synchronous status, not fire-and-forget: an ERP that wrote a
        // setpoint has to learn whether the device took it.
        CHECK(writeStatus);
        CHECK(device.holding(0) == 999);
    }

    SECTION("a write to a read-only register is refused, not silently dropped") {
        MemoryModelStore& mutableModel = model;
        Object item;
        item.kind = ObjectKind::SourceItem;
        item.path = *ObjectPath::parse("/Core1/Conn1/PLC1/ReadOnly");
        item.parent = seeded.datasourceId;
        item.setProperty(std::string{prop::kAddress},
                         Variant::fromString("unit:1/input:0:int16"));
        const auto readOnlyId = mustCreate(mutableModel, item);

        REQUIRE(settle([&] { return core.stats().configuredItems == 4; }));

        const std::vector<WriteTarget> targets{
            WriteTarget{readOnlyId, Variant::fromInt16(1)}};
        // Synchronous by design: an ERP that wrote a setpoint has to
        // learn whether the device took it, so write() returns a status
        // per item once the driver has answered - not a receipt.
        const auto statuses = core.write(targets);
        REQUIRE(statuses.size() == 1);
        const Status& writeStatus = statuses[0];
        INFO("write: " << writeStatus.toString());
        // A refusal that reached the caller. A gateway that reported success
        // for a write the protocol cannot perform would have an ERP believing a
        // setpoint was applied.
        CHECK_FALSE(writeStatus);
    }

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------
// OPC UA, end to end
// ---------------------------------------------------------------------------

TEST_CASE("an OPC UA node reaches the archive and a write reaches the node",
          "[integration][tier1][opcua]") {
    test::OpcUaTestServer plant;
    REQUIRE(plant.start());
    plant.setDouble("Plant.Line1.Temperature", 21.5);
    plant.setInt32("Plant.Line1.Counter", 77);

    const TempDir spool{"tier1-opcua"};
    const auto port = freePort();

    MemoryModelStore model;
    MemoryHistoryStore history;
    const auto seeded =
        seed(model, port, "Plant", "opcua-client", plant.endpoint(),
             {"ns=2;s=Plant.Line1.Temperature", "ns=2;s=Plant.Line1.Counter",
              "ns=2;s=Plant.Line1.Running"});

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreConfig coreConfig;
    coreConfig.name = "Core1";
    coreConfig.writer.batchSize = 10;
    coreConfig.writer.linger = std::chrono::milliseconds{25};

    CoreService core{model, &history, coreConfig};
    REQUIRE(core.start().isGood());
    PumpThread pump{core};

    REQUIRE(settle([&] { return core.stats().connectorsUp == 1; }));
    INFO(describe(core, connector));
    REQUIRE(settle([&] { return connector.stats().configsApplied >= 1; }));
    REQUIRE(settle([&] { return connector.stats().connectedDatasources == 1; }));

    SECTION("real node values land in the archive with their declared types") {
        const bool archived = settle([&] { return core.stats().samplesArchived >= 3; });
        INFO(describe(core, connector));
        REQUIRE(archived);

        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[0]);
            return value.has_value() && value->value.type() == DataType::Double;
        }));
        const auto temperature = core.values().get(seeded.itemIds[0]);
        REQUIRE(temperature.has_value());
        CHECK(temperature->quality == StatusCode::Good);
        CHECK(temperature->value.type() == DataType::Double);

        // The UA server's Int32 stayed an Int32 all the way through the
        // columnar wire codec. Step 5's deadband treats a type change as
        // always-archive, so a type widened in transit would make every sample
        // unconditionally stored.
        const auto counter = core.values().get(seeded.itemIds[1]);
        REQUIRE(counter.has_value());
        CHECK(counter->value.type() == DataType::Int32);
        CHECK(*counter->value.asInt64() == 77);
    }

    SECTION("a change on the server arrives as a subscription notification") {
        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[1]);
            return value.has_value() && value->value.asInt64().value_or(0) == 77;
        }));

        plant.setInt32("Plant.Line1.Counter", 4242);

        REQUIRE(settle([&] {
            const auto value = core.values().get(seeded.itemIds[1]);
            return value.has_value() && value->value.asInt64().value_or(0) == 4242;
        }));
        INFO(describe(core, connector));
    }

    SECTION("a northbound write reaches the actual UA node") {
        REQUIRE(settle([&] { return core.stats().configuredItems == 3; }));

        const std::vector<WriteTarget> targets{
            WriteTarget{seeded.itemIds[0], Variant::fromDouble(88.75)}};
        // Synchronous by design: an ERP that wrote a setpoint has to
        // learn whether the device took it, so write() returns a status
        // per item once the driver has answered - not a receipt.
        const auto statuses = core.write(targets);
        REQUIRE(statuses.size() == 1);
        const Status& writeStatus = statuses[0];
        INFO("write: " << writeStatus.toString() << " | " << describe(core, connector));
        CHECK(writeStatus);
        // Read out of the SERVER's address space, not back through the driver.
        CHECK(plant.readDouble("Plant.Line1.Temperature") > 88.0);
        CHECK(plant.readDouble("Plant.Line1.Temperature") < 89.0);
    }

    SECTION("a write to a node the server protects is refused") {
        Object item;
        item.kind = ObjectKind::SourceItem;
        item.path = *ObjectPath::parse("/Core1/Conn1/Plant/Protected");
        item.parent = seeded.datasourceId;
        // Counter is read-only in the server's own AccessLevel.
        item.setProperty(std::string{prop::kAddress},
                         Variant::fromString("ns=2;s=Plant.Line1.Counter"));
        const auto protectedId = mustCreate(model, item);

        REQUIRE(settle([&] { return core.stats().configuredItems == 4; }));

        const std::vector<WriteTarget> targets{
            WriteTarget{protectedId, Variant::fromInt32(1)}};
        // Synchronous by design: an ERP that wrote a setpoint has to
        // learn whether the device took it, so write() returns a status
        // per item once the driver has answered - not a receipt.
        const auto statuses = core.write(targets);
        REQUIRE(statuses.size() == 1);
        const Status& writeStatus = statuses[0];
        INFO("write: " << writeStatus.toString());
        CHECK_FALSE(writeStatus);
    }

    core.stop();
    connector.stop();
}

// ---------------------------------------------------------------------------
// Both at once - the actual product
// ---------------------------------------------------------------------------

TEST_CASE("one Connector serves two protocols into one model",
          "[integration][tier1][both]") {
    // THE PREMISE OF THE WHOLE PRODUCT: "mes erp sap can connect just to this
    // app instead of all other different system".
    //
    // Two genuinely different protocols - one self-describing and asynchronous,
    // one neither - hosted by one Connector, feeding one model, one cache and
    // one archive. Nothing above the Connector knows which tag came from which,
    // which is exactly what makes the northbound server of step 8 a projection
    // rather than a second integration.
    test::ModbusTestServer device;
    test::OpcUaTestServer plant;
    REQUIRE(device.start());
    REQUIRE(plant.start());
    device.setHolding(0, 111);
    plant.setDouble("Plant.Line1.Temperature", 22.5);

    const TempDir spool{"tier1-both"};
    const auto port = freePort();

    MemoryModelStore model;
    MemoryHistoryStore history;

    Object core;
    core.kind = ObjectKind::Core;
    core.path = *ObjectPath::parse("/Core1");
    core.state = ObjectState::Operational;
    const auto coreId = mustCreate(model, core);

    Object connectorObject;
    connectorObject.kind = ObjectKind::Connector;
    connectorObject.path = *ObjectPath::parse("/Core1/Conn1");
    connectorObject.parent = coreId;
    connectorObject.setProperty(std::string{prop::kHostname},
                                Variant::fromString("127.0.0.1"));
    connectorObject.setProperty(std::string{prop::kPort},
                                Variant::fromInt64(static_cast<std::int64_t>(port)));
    const auto connectorId = mustCreate(model, connectorObject);

    const auto addDatasource = [&](const std::string& name, const std::string& driverId,
                                   const std::string& endpoint,
                                   const std::string& address) {
        Object datasource;
        datasource.kind = ObjectKind::Datasource;
        datasource.path = *ObjectPath::parse("/Core1/Conn1/" + name);
        datasource.parent = connectorId;
        datasource.setProperty(std::string{prop::kDriver}, Variant::fromString(driverId));
        datasource.setProperty(std::string{prop::kEndpoint},
                               Variant::fromString(endpoint));
        datasource.setProperty(std::string{prop::kPollInterval}, Variant::fromInt64(50));
        const auto datasourceId = mustCreate(model, datasource);

        Object item;
        item.kind = ObjectKind::SourceItem;
        item.path = *ObjectPath::parse("/Core1/Conn1/" + name + "/Tag1");
        item.parent = datasourceId;
        item.setProperty(std::string{prop::kAddress}, Variant::fromString(address));
        return mustCreate(model, item);
    };

    const auto modbusItem =
        addDatasource("PLC1", "modbus", device.endpoint(), "unit:1/holding:0:int16");
    const auto opcuaItem = addDatasource("Plant", "opcua-client", plant.endpoint(),
                                         "ns=2;s=Plant.Line1.Temperature");

    ConnectorRunner connector{spool, port};
    REQUIRE(connector.start().isGood());

    CoreConfig coreConfig;
    coreConfig.name = "Core1";
    coreConfig.writer.batchSize = 10;
    coreConfig.writer.linger = std::chrono::milliseconds{25};

    CoreService coreService{model, &history, coreConfig};
    REQUIRE(coreService.start().isGood());
    PumpThread pump{coreService};

    REQUIRE(settle([&] { return coreService.stats().connectorsUp == 1; }));
    INFO(describe(coreService, connector));

    // Two datasources, two protocol stacks, one Connector process.
    REQUIRE(settle([&] { return connector.stats().datasources == 2; }));
    REQUIRE(settle([&] { return connector.stats().connectedDatasources == 2; }));

    // Both tags carry a value, in one cache, addressed the same way.
    REQUIRE(settle([&] {
        const auto fromModbus = coreService.values().get(modbusItem);
        return fromModbus.has_value() && fromModbus->value.asInt64().value_or(0) == 111;
    }));
    REQUIRE(settle([&] {
        const auto fromUa = coreService.values().get(opcuaItem);
        return fromUa.has_value() && fromUa->value.type() == DataType::Double;
    }));

    INFO(describe(coreService, connector));
    CHECK(settle([&] { return coreService.stats().samplesArchived >= 2; }));

    // And writes route to the right one. The Core resolves each item to its
    // owning Connector and datasource; a broadcast would write 222 to both and
    // still pass a test that only checked the Modbus side.
    // ONE call carrying BOTH, which is the interesting shape: the Core must
    // split the batch by owning datasource and answer per item. A broadcast
    // would write 222 to both and still pass a test that only checked Modbus.
    const std::vector<WriteTarget> targets{
        WriteTarget{modbusItem, Variant::fromInt16(222)},
        WriteTarget{opcuaItem, Variant::fromDouble(33.5)},
    };
    const auto statuses = coreService.write(targets);
    REQUIRE(statuses.size() == 2);
    const Status& modbusWrite = statuses[0];
    const Status& uaWrite = statuses[1];
    INFO("modbus: " << modbusWrite.toString() << " ua: " << uaWrite.toString());
    CHECK(modbusWrite);
    CHECK(uaWrite);
    CHECK(device.holding(0) == 222);
    CHECK(plant.readDouble("Plant.Line1.Temperature") > 33.0);
    CHECK(plant.readDouble("Plant.Line1.Temperature") < 34.0);

    coreService.stop();
    connector.stop();
}
