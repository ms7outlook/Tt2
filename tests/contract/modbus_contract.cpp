// The driver contract, run against the Modbus driver and a REAL Modbus slave.
//
// The suite itself is step 4's, unchanged and not negotiable - a driver does
// not get to define its own acceptance bar. All this file provides is the
// harness: an endpoint, a way to make values change, and the nodes the checks
// need.
//
// The slave is libmodbus's own server answering real frames on a real loopback
// socket (tests/contract/modbus_server.hpp), so every check goes through the
// driver's actual socket, framing and function codes.
//
// Run TWICE, as the mock is: linked, and through the C ABI by dlopen. The ABI
// run is the one that matters for the freeze - it exercises the shim for THIS
// driver rather than trusting that the mock's passing generalises.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "driver_contract.hpp"
#include "modbus_server.hpp"
#include "otgate/driver/registry.hpp"
#include "otgate/drivers/modbus_driver.hpp"

using namespace otgate;
using namespace otgate::driver;
using namespace otgate::test;
using namespace otgate::test::contract;
using otgate::drivers::modbus::ModbusDriver;

namespace {

/// A slave plus the harness over it, so one object owns both lifetimes and the
/// server cannot outlive or predecease the driver using it.
struct ModbusFixture {
    ModbusTestServer server;
    /// Counts up on each `advance`, so a subscription sees a genuinely NEW
    /// value rather than the same one again - a deadband or an
    /// exception-reporting path would legitimately suppress a repeat.
    std::uint16_t nextValue{1000};

    [[nodiscard]] bool start() { return server.start(); }

    [[nodiscard]] ConnectionConfig config() {
        ConnectionConfig config;
        config.endpoint = server.endpoint();
        config.timeout = std::chrono::seconds{2};
        return config;
    }

    void advance() {
        // Change the registers the contract's nodes point at. This is exactly
        // the "poke a register with a second client" case step 4's harness
        // documented before either driver existed.
        nextValue = static_cast<std::uint16_t>(nextValue + 1);
        server.setHolding(0, nextValue);
        server.setHolding(10, static_cast<std::uint16_t>(nextValue + 1));
        server.setInputRegister(0, nextValue);
        server.setCoil(0, (nextValue % 2) == 0);
        server.setDiscreteInput(0, (nextValue % 2) == 1);
    }
};

[[nodiscard]] DriverHarness harnessFor(IDriver& driver, ModbusFixture& fixture) {
    DriverHarness harness{driver};
    harness.config = [&fixture] { return fixture.config(); };

    // `advance` pokes the slave AND drives the driver's scan loop.
    //
    // Both halves are necessary, and the second is not a test convenience.
    // Modbus has no subscriptions: a change in the device becomes observable
    // only when the driver next polls, and the thing that makes it poll is the
    // Connector's worker calling service() continuously. So a harness that only
    // poked the register would be standing in for a Connector that had stopped
    // running, which is not the case the contract is about.
    //
    // It runs for longer than one PUBLISHING INTERVAL, which the contract
    // leaves at its default of one second. The driver schedules each block's
    // next read one interval after the last, so a change made immediately
    // after a scan is genuinely not visible for up to a second - that is the
    // configured behaviour, not a delay to work around, and a harness that
    // waited less would be asserting the driver ignores its own interval.
    harness.advance = [&fixture, &driver] {
        fixture.advance();
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds{1500};
        while (std::chrono::steady_clock::now() < deadline) {
            static_cast<void>(driver.service(std::chrono::milliseconds{20}));
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    };

    harness.writableNode = [] { return NodeRef{"unit:1/holding:0:int16", 0}; };
    harness.writableValue = [] { return Variant::fromInt16(1234); };

    // An INPUT REGISTER is genuinely read-only: there is no Modbus function
    // code that writes one. So this is not a contrived restriction for the
    // suite's benefit - it is the protocol, and the driver refuses it before
    // sending anything rather than letting the device ignore a write silently.
    harness.readOnlyNode = [] { return NodeRef{"unit:1/input:0:int16", 0}; };

    // Modbus cannot be browsed and the driver does not claim it can, so the
    // browse checks skip rather than assert against a faked tree. The empty
    // root is what the suite reads as "no browse here".
    harness.browseRoot = [] { return NodeRef{"", 0}; };
    return harness;
}

[[nodiscard]] std::filesystem::path modbusModulePath() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR} /
           "libotgate_driver_modbus.so";
}

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("driver contract: linked Modbus driver against a real slave",
          "[modbus][contract]") {
    for (const auto& check : allChecks()) {
        DYNAMIC_SECTION("linked: " << check.name) {
            // A fresh slave and a fresh driver per check, as a Connector gets
            // on a config change - and because a check depending on a previous
            // one's registers would pass or fail by ordering.
            ModbusFixture fixture;
            REQUIRE(fixture.start());

            ModbusDriver driver;
            auto harness = harnessFor(driver, fixture);
            check.run(harness);
        }
    }
}

TEST_CASE("driver contract: Modbus driver loaded through the C ABI",
          "[modbus][contract][abi]") {
    // THE FREEZE CHECK for this driver. Everything above reaches the driver as
    // C++; this reaches it as a table of function pointers over opaque handles,
    // which is what a third-party driver will be. The mock passing does not
    // prove this driver's shim works.
    const auto modulePath = modbusModulePath();
    INFO("module: " << modulePath.string());
    REQUIRE(std::filesystem::exists(modulePath));

    DriverRegistry registry;
    const auto loaded = registry.loadModule(modulePath);
    INFO("load: " << loaded.toString());
    REQUIRE(loaded);

    for (const auto& check : allChecks()) {
        DYNAMIC_SECTION("abi: " << check.name) {
            ModbusFixture fixture;
            REQUIRE(fixture.start());

            auto instance = registry.create("modbus");
            INFO("create: " << instance.status().toString());
            REQUIRE(instance);

            auto harness = harnessFor(**instance, fixture);
            check.run(harness);
        }
    }
}

// ---------------------------------------------------------------------------
// Behaviour only a real slave can prove
// ---------------------------------------------------------------------------

TEST_CASE("the scan planner really does coalesce on the wire",
          "[modbus][contract][scan]") {
    // The planner's whole justification is a claim about REQUEST COUNT, and
    // until now that claim was only tested against the planner's own output.
    // Here the slave counts the frames it actually answered, so the claim is
    // measured end to end rather than asserted about a data structure.
    ModbusFixture fixture;
    REQUIRE(fixture.start());

    ModbusDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    std::vector<NodeRef> nodes;
    nodes.reserve(100);
    for (int i = 0; i < 100; ++i) {
        nodes.push_back(NodeRef{"unit:1/holding:" + std::to_string(i) + ":int16", 0});
    }

    const auto before = fixture.server.requestsServed();
    const auto values = driver.read(nodes);
    INFO("read: " << values.status().toString());
    REQUIRE(values);
    REQUIRE(values->size() == 100);
    const auto after = fixture.server.requestsServed();

    const auto requests = after - before;
    INFO("100 consecutive registers took " << requests << " request(s)");
    // One request, not 100. At a 5ms round trip that is the difference between
    // 5ms and half a second per scan, and on a 9600-baud RTU line it is eight
    // seconds against one.
    CHECK(requests == 1);

    // And the values are right, not merely few: a planner that coalesced by
    // returning garbage would also pass the count check.
    fixture.server.setHolding(7, 4242);
    const auto again = driver.read(nodes);
    REQUIRE(again);
    REQUIRE((*again)[7].quality == StatusCode::Good);
    CHECK(*(*again)[7].value.asInt64() == 4242);

    CHECK(driver.disconnect());
}

TEST_CASE("a write reaches the actual register", "[modbus][contract][write]") {
    // The northbound write path's whole point, checked against the slave's own
    // memory rather than by reading back through the same driver - which would
    // pass even if the driver cached the write and never sent it.
    ModbusFixture fixture;
    REQUIRE(fixture.start());

    ModbusDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    SECTION("a single holding register") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{"unit:1/holding:5:int16", 0}, Variant::fromInt16(777)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        REQUIRE(statuses->size() == 1);
        INFO("write: " << (*statuses)[0].toString());
        CHECK((*statuses)[0]);
        CHECK(fixture.server.holding(5) == 777);
    }

    SECTION("a float spans two registers in the declared order") {
        const std::vector<WriteRequest> requests{WriteRequest{
            NodeRef{"unit:1/holding:20:float32:abcd", 0}, Variant::fromFloat(3.14F)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK((*statuses)[0]);
        // 3.14f is 0x4048F5C3. Checked against the SLAVE's registers, so this
        // asserts what went on the wire rather than what our encoder thinks.
        CHECK(fixture.server.holding(20) == 0x4048);
        CHECK(fixture.server.holding(21) == 0xF5C3);
    }

    SECTION("the word order actually changes the wire bytes") {
        const std::vector<WriteRequest> requests{WriteRequest{
            NodeRef{"unit:1/holding:30:float32:cdab", 0}, Variant::fromFloat(3.14F)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK((*statuses)[0]);
        CHECK(fixture.server.holding(30) == 0xF5C3);
        CHECK(fixture.server.holding(31) == 0x4048);
    }

    SECTION("a coil") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{"unit:1/coil:3", 0}, Variant::fromBool(true)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK((*statuses)[0]);
        CHECK(fixture.server.coil(3));
    }

    SECTION("an input register is refused without a frame being sent") {
        const auto before = fixture.server.requestsServed();
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{"unit:1/input:0:int16", 0}, Variant::fromInt16(1)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        REQUIRE_FALSE((*statuses)[0]);
        CHECK((*statuses)[0].code() == StatusCode::BadNotWritable);
        // Nothing went on the wire: the protocol has no function code for this,
        // so sending one and letting the device decide would waste a round trip
        // and report a confusing error.
        CHECK(fixture.server.requestsServed() == before);
    }

    SECTION("a partial failure says which request failed") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{"unit:1/holding:40:int16", 0}, Variant::fromInt16(1)},
            WriteRequest{NodeRef{"unit:1/input:0:int16", 0}, Variant::fromInt16(2)},
            WriteRequest{NodeRef{"unit:1/holding:41:int16", 0}, Variant::fromInt16(3)},
        };
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        REQUIRE(statuses->size() == 3);
        CHECK((*statuses)[0]);
        CHECK_FALSE((*statuses)[1]);
        CHECK((*statuses)[2]);
        // The two that could be written were, which is what "partial failure
        // preserved" has to mean to be useful.
        CHECK(fixture.server.holding(40) == 1);
        CHECK(fixture.server.holding(41) == 3);
    }

    CHECK(driver.disconnect());
}

TEST_CASE("a subscription delivers values from the real slave",
          "[modbus][contract][subscribe]") {
    ModbusFixture fixture;
    REQUIRE(fixture.start());

    ModbusDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    std::vector<NodeRef> received;
    std::vector<VQT> values;
    const std::vector<NodeRef> nodes{NodeRef{"unit:1/holding:0:int16", 0},
                                     NodeRef{"unit:1/coil:0", 0}};

    SubscribeOptions options;
    options.publishingInterval = std::chrono::milliseconds{10};

    REQUIRE(driver.subscribe(nodes, options,
                             [&](std::span<const NodeRef> refs,
                                 std::span<const VQT> samples) {
                                 received.insert(received.end(), refs.begin(),
                                                 refs.end());
                                 values.insert(values.end(), samples.begin(),
                                               samples.end());
                             }));

    fixture.server.setHolding(0, 555);
    fixture.server.setCoil(0, true);

    // Drive the driver's own scan loop, as a Connector worker does.
    for (int i = 0; i < 50 && values.size() < 2; ++i) {
        CHECK(driver.service(std::chrono::milliseconds{20}));
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }

    REQUIRE(values.size() >= 2);

    bool sawRegister = false;
    bool sawCoil = false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        INFO("node " << received[i].address << " = " << values[i].value.toString());
        CHECK(values[i].quality == StatusCode::Good);
        // Every sample carries a source time: step 3's archive keys on it, so a
        // null one would collapse a series onto one row.
        CHECK(values[i].sourceTime.hasValue());
        if (received[i].address == "unit:1/holding:0:int16") {
            sawRegister = true;
            CHECK(values[i].value.type() == DataType::Int16);
        }
        if (received[i].address == "unit:1/coil:0") {
            sawCoil = true;
            CHECK(values[i].value.type() == DataType::Boolean);
        }
    }
    CHECK(sawRegister);
    CHECK(sawCoil);

    CHECK(driver.unsubscribeAll());
    CHECK(driver.disconnect());
}

TEST_CASE("a device exception is reported as what it is",
          "[modbus][contract][errors]") {
    // The slave serves 512 holding registers, so reading past that gets a real
    // ILLEGAL DATA ADDRESS exception from libmodbus's own server. That must
    // arrive as BadNodeIdUnknown - a configuration error, permanent, worth
    // alarming - and not as a generic communication failure, which would send
    // an engineer to check the network for a typo in an address.
    ModbusFixture fixture;
    REQUIRE(fixture.start());

    ModbusDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    const std::vector<NodeRef> nodes{NodeRef{"unit:1/holding:600:int16", 0}};
    const auto values = driver.read(nodes);
    REQUIRE(values);
    REQUIRE(values->size() == 1);
    INFO("quality: " << toString((*values)[0].quality));
    CHECK((*values)[0].quality == StatusCode::BadNodeIdUnknown);

    SECTION("one bad address does not cost the good ones in the same batch") {
        fixture.server.setHolding(1, 99);
        const std::vector<NodeRef> mixed{
            NodeRef{"unit:1/holding:1:int16", 0},
            NodeRef{"unit:1/holding:600:int16", 0},
        };
        const auto mixedValues = driver.read(mixed);
        REQUIRE(mixedValues);
        REQUIRE(mixedValues->size() == 2);
        CHECK((*mixedValues)[0].quality == StatusCode::Good);
        CHECK(*(*mixedValues)[0].value.asInt64() == 99);
        CHECK((*mixedValues)[1].quality != StatusCode::Good);
    }

    CHECK(driver.disconnect());
}
