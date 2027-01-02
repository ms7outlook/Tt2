// The driver contract, run against the OPC UA client driver and a REAL UA
// server.
//
// The server is open62541's own `UA_Server` - the OPC Foundation's reference
// implementation, and the same library the driver uses as a client. That makes
// this a stronger claim than a third-party simulator would give: if the driver
// and the reference server disagree, the driver is wrong.
//
// Run TWICE, linked and through the C ABI, as every driver is. The ABI run is
// the freeze check for THIS driver.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "driver_contract.hpp"
#include "opcua_server.hpp"
#include "otgate/driver/registry.hpp"
#include "otgate/drivers/opcua_client_driver.hpp"

using namespace otgate;
using namespace otgate::driver;
using namespace otgate::test;
using namespace otgate::test::contract;
using otgate::drivers::opcua::OpcUaClientDriver;

namespace {

/// The canonical addresses of the test server's nodes, in the textual NodeId
/// form the model stores.
constexpr const char* kTemperature = "ns=2;s=Plant.Line1.Temperature";
constexpr const char* kCounter = "ns=2;s=Plant.Line1.Counter";
constexpr const char* kRunning = "ns=2;s=Plant.Line1.Running";
constexpr const char* kBatchId = "ns=2;s=Plant.Line1.BatchId";

struct OpcUaFixture {
    OpcUaTestServer server;
    double nextValue{100.0};

    [[nodiscard]] bool start() { return server.start(); }

    [[nodiscard]] ConnectionConfig config() {
        ConnectionConfig config;
        config.endpoint = server.endpoint();
        config.timeout = std::chrono::seconds{5};
        return config;
    }

    /// Change values on the server, as a second client or the process itself
    /// would, then drive the client so open62541 delivers its notifications.
    ///
    /// The second half is not a test convenience: open62541's client does all
    /// its work inside `UA_Client_run_iterate`, which the Connector's worker
    /// calls continuously. A harness that only changed the value would be
    /// standing in for a Connector that had stopped running.
    void advance(IDriver& driver) {
        nextValue += 1.0;
        server.setDouble("Plant.Line1.Temperature", nextValue);
        server.setInt32("Plant.Line1.Counter", static_cast<std::int32_t>(nextValue));
        server.setBool("Plant.Line1.Running", static_cast<int>(nextValue) % 2 == 0);

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds{1500};
        while (std::chrono::steady_clock::now() < deadline) {
            static_cast<void>(driver.service(std::chrono::milliseconds{20}));
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }
};

[[nodiscard]] DriverHarness harnessFor(IDriver& driver, OpcUaFixture& fixture) {
    DriverHarness harness{driver};
    harness.config = [&fixture] { return fixture.config(); };
    harness.advance = [&fixture, &driver] { fixture.advance(driver); };

    harness.writableNode = [] { return NodeRef{kTemperature, 0}; };
    harness.writableValue = [] { return Variant::fromDouble(42.5); };
    // Counter is read-only in the server's own AccessLevel, so the refusal
    // comes from the server rather than from the driver guessing.
    harness.readOnlyNode = [] { return NodeRef{kCounter, 0}; };
    // Empty means the Objects folder, which is where a UA server's real content
    // lives - starting at the true root would hand back the type system first.
    harness.browseRoot = [] { return NodeRef{"", 0}; };
    return harness;
}

[[nodiscard]] std::filesystem::path opcuaModulePath() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR} /
           "libotgate_driver_opcua-client.so";
}

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("driver contract: linked OPC UA driver against a real server",
          "[opcua][contract]") {
    for (const auto& check : allChecks()) {
        DYNAMIC_SECTION("linked: " << check.name) {
            OpcUaFixture fixture;
            REQUIRE(fixture.start());

            OpcUaClientDriver driver;
            auto harness = harnessFor(driver, fixture);
            check.run(harness);
        }
    }
}

TEST_CASE("driver contract: OPC UA driver loaded through the C ABI",
          "[opcua][contract][abi]") {
    const auto modulePath = opcuaModulePath();
    INFO("module: " << modulePath.string());
    REQUIRE(std::filesystem::exists(modulePath));

    DriverRegistry registry;
    const auto loaded = registry.loadModule(modulePath);
    INFO("load: " << loaded.toString());
    REQUIRE(loaded);

    for (const auto& check : allChecks()) {
        DYNAMIC_SECTION("abi: " << check.name) {
            OpcUaFixture fixture;
            REQUIRE(fixture.start());

            auto instance = registry.create("opcua-client");
            INFO("create: " << instance.status().toString());
            REQUIRE(instance);

            auto harness = harnessFor(**instance, fixture);
            check.run(harness);
        }
    }
}

// ---------------------------------------------------------------------------
// Behaviour only a real UA server can prove
// ---------------------------------------------------------------------------

TEST_CASE("browsing finds the whole plant tree", "[opcua][contract][browse]") {
    // UA's headline advantage over Modbus: the server describes itself, so the
    // tag tree arrives without anybody typing an address.
    OpcUaFixture fixture;
    REQUIRE(fixture.start());

    OpcUaClientDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    SECTION("the Objects folder contains Plant") {
        const auto page = driver.browse(NodeRef{"", 0}, BrowseCursor{});
        INFO("browse: " << page.status().toString());
        REQUIRE(page);

        bool foundPlant = false;
        for (const auto& entry : page->entries) {
            INFO("entry: " << entry.name << " at " << entry.node.address);
            if (entry.name == "Plant") {
                foundPlant = true;
                CHECK(entry.hasChildren);
                CHECK_FALSE(entry.isValue);
            }
        }
        CHECK(foundPlant);
    }

    SECTION("a recursive walk reaches the leaves and reports their kind") {
        // Bounded: UA references form a graph, not a tree, so an unbounded
        // walk of a real server can revisit nodes. The contract's
        // recursiveBrowseTerminates covers cycle-safety; this one checks that
        // the walk finds the things we put there.
        std::vector<std::string> values;
        std::vector<NodeRef> queue{NodeRef{"", 0}};
        int visited = 0;

        while (!queue.empty() && visited < 100) {
            const NodeRef current = queue.back();
            queue.pop_back();
            ++visited;

            const auto page = driver.browse(current, BrowseCursor{});
            if (!page) {
                continue;
            }
            for (const auto& entry : page->entries) {
                if (entry.isValue) {
                    values.push_back(entry.node.address);
                } else if (entry.hasChildren) {
                    queue.push_back(entry.node);
                }
            }
        }

        INFO("found " << values.size() << " value nodes in " << visited << " browses");
        // The five Line1 variables plus Line2's one.
        CHECK(values.size() >= 6);

        bool foundTemperature = false;
        for (const auto& address : values) {
            if (address == kTemperature) {
                foundTemperature = true;
            }
        }
        CHECK(foundTemperature);
    }

    SECTION("a browsed address is immediately usable for a read") {
        // The point of browse: what it returns must work as an address without
        // translation. A driver that returned a display name here would look
        // fine in a UI and fail at every read.
        const auto page = driver.browse(NodeRef{"ns=2;s=Plant.Line1", 0},
                                        BrowseCursor{});
        REQUIRE(page);
        REQUIRE_FALSE(page->entries.empty());

        std::vector<NodeRef> leaves;
        for (const auto& entry : page->entries) {
            if (entry.isValue) {
                leaves.push_back(entry.node);
            }
        }
        REQUIRE_FALSE(leaves.empty());

        const auto values = driver.read(leaves);
        REQUIRE(values);
        REQUIRE(values->size() == leaves.size());
        for (std::size_t i = 0; i < values->size(); ++i) {
            INFO("node " << leaves[i].address << " quality "
                         << toString((*values)[i].quality));
            CHECK((*values)[i].quality == StatusCode::Good);
        }
    }

    CHECK(driver.disconnect());
}

TEST_CASE("reads carry the server's own types and timestamps",
          "[opcua][contract][read]") {
    OpcUaFixture fixture;
    REQUIRE(fixture.start());

    OpcUaClientDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    fixture.server.setDouble("Plant.Line1.Temperature", 21.75);
    fixture.server.setInt32("Plant.Line1.Counter", 9876);
    fixture.server.setBool("Plant.Line1.Running", false);
    fixture.server.setString("Plant.Line1.BatchId", "BATCH-4242");

    const std::vector<NodeRef> nodes{
        NodeRef{kTemperature, 0}, NodeRef{kCounter, 0},
        NodeRef{kRunning, 0},     NodeRef{kBatchId, 0},
    };
    const auto values = driver.read(nodes);
    REQUIRE(values);
    REQUIRE(values->size() == 4);

    // The DECLARED type comes from the server, not from our storage width. A
    // UA Int32 must read as Int32, because step 5's deadband treats a type
    // change as always-archive.
    CHECK((*values)[0].value.type() == DataType::Double);
    CHECK(*(*values)[0].value.asDouble() == Catch::Approx(21.75));
    CHECK((*values)[1].value.type() == DataType::Int32);
    CHECK(*(*values)[1].value.asInt64() == 9876);
    CHECK((*values)[2].value.type() == DataType::Boolean);
    CHECK((*values)[2].value.asBool() == false);
    CHECK((*values)[3].value.type() == DataType::String);
    CHECK(*(*values)[3].value.asString() == "BATCH-4242");

    for (const auto& sample : *values) {
        CHECK(sample.quality == StatusCode::Good);
        // Both timestamps: the gap between them is the only way to tell a slow
        // poll from a slow device, which is why step 3's archive keeps both.
        CHECK(sample.sourceTime.hasValue());
        CHECK(sample.serverTime.hasValue());
    }

    SECTION("an unknown node is a bad quality in its slot, not a failed call") {
        const std::vector<NodeRef> mixed{
            NodeRef{kTemperature, 0},
            NodeRef{"ns=2;s=Plant.Line1.DoesNotExist", 0},
            NodeRef{kCounter, 0},
        };
        const auto mixedValues = driver.read(mixed);
        REQUIRE(mixedValues);
        REQUIRE(mixedValues->size() == 3);
        CHECK((*mixedValues)[0].quality == StatusCode::Good);
        INFO("unknown node: " << toString((*mixedValues)[1].quality));
        CHECK((*mixedValues)[1].quality == StatusCode::BadNodeIdUnknown);
        // One bad address in a batch of 500 must not cost the other 499.
        CHECK((*mixedValues)[2].quality == StatusCode::Good);
    }

    CHECK(driver.disconnect());
}

TEST_CASE("a write reaches the server's address space",
          "[opcua][contract][write]") {
    OpcUaFixture fixture;
    REQUIRE(fixture.start());

    OpcUaClientDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    SECTION("a double") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{kTemperature, 0}, Variant::fromDouble(99.25)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        INFO("write: " << (*statuses)[0].toString());
        CHECK((*statuses)[0]);
        // Checked against the SERVER's own value, not read back through the
        // driver - which would pass even if the driver had cached it.
        CHECK(fixture.server.readDouble("Plant.Line1.Temperature") ==
              Catch::Approx(99.25));
    }

    SECTION("a boolean and a string") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{kRunning, 0}, Variant::fromBool(false)},
            WriteRequest{NodeRef{kBatchId, 0}, Variant::fromString("BATCH-7")},
        };
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK((*statuses)[0]);
        CHECK((*statuses)[1]);
        CHECK_FALSE(fixture.server.readBool("Plant.Line1.Running"));
        CHECK(fixture.server.readString("Plant.Line1.BatchId") == "BATCH-7");
    }

    SECTION("a read-only node is refused BY THE SERVER") {
        const auto before = fixture.server.readInt32("Plant.Line1.Counter");
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{kCounter, 0}, Variant::fromInt32(1)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        REQUIRE_FALSE((*statuses)[0]);
        INFO("refusal: " << (*statuses)[0].toString());
        // A real AccessLevel refusal from a real server, reported as the UA
        // code the server sent rather than flattened to a generic failure.
        CHECK((*statuses)[0].code() == StatusCode::BadNotWritable);
        CHECK(fixture.server.readInt32("Plant.Line1.Counter") == before);
    }

    SECTION("a partial failure says which request failed") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{kTemperature, 0}, Variant::fromDouble(1.5)},
            WriteRequest{NodeRef{kCounter, 0}, Variant::fromInt32(2)},
            WriteRequest{NodeRef{kRunning, 0}, Variant::fromBool(true)},
        };
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        REQUIRE(statuses->size() == 3);
        CHECK((*statuses)[0]);
        CHECK_FALSE((*statuses)[1]);
        CHECK((*statuses)[2]);
        CHECK(fixture.server.readDouble("Plant.Line1.Temperature") ==
              Catch::Approx(1.5));
        CHECK(fixture.server.readBool("Plant.Line1.Running"));
    }

    SECTION("a malformed address fails without touching the others") {
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{"not a node id", 0}, Variant::fromDouble(1.0)},
            WriteRequest{NodeRef{kTemperature, 0}, Variant::fromDouble(3.5)},
        };
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK_FALSE((*statuses)[0]);
        CHECK((*statuses)[0].code() == StatusCode::BadNodeIdInvalid);
        CHECK((*statuses)[1]);
        CHECK(fixture.server.readDouble("Plant.Line1.Temperature") ==
              Catch::Approx(3.5));
    }

    CHECK(driver.disconnect());
}

TEST_CASE("a subscription delivers changes from the real server",
          "[opcua][contract][subscribe]") {
    OpcUaFixture fixture;
    REQUIRE(fixture.start());

    OpcUaClientDriver driver;
    REQUIRE(driver.connect(fixture.config()));

    std::vector<NodeRef> received;
    std::vector<VQT> values;
    const std::vector<NodeRef> nodes{NodeRef{kTemperature, 0}, NodeRef{kCounter, 0}};

    SubscribeOptions options;
    options.publishingInterval = std::chrono::milliseconds{50};
    options.reportInitialValue = true;

    REQUIRE(driver.subscribe(nodes, options,
                             [&](std::span<const NodeRef> refs,
                                 std::span<const VQT> samples) {
                                 received.insert(received.end(), refs.begin(),
                                                 refs.end());
                                 values.insert(values.end(), samples.begin(),
                                               samples.end());
                             }));

    // The initial values arrive through run_iterate, not from subscribe itself -
    // UA delivers them as the subscription's first publish.
    for (int i = 0; i < 100 && values.size() < 2; ++i) {
        CHECK(driver.service(std::chrono::milliseconds{20}));
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    INFO("initial values: " << values.size());
    REQUIRE(values.size() >= 2);

    const std::size_t afterInitial = values.size();

    fixture.server.setDouble("Plant.Line1.Temperature", 55.5);
    for (int i = 0; i < 100 && values.size() <= afterInitial; ++i) {
        CHECK(driver.service(std::chrono::milliseconds{20}));
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(values.size() > afterInitial);

    bool sawTheChange = false;
    for (std::size_t i = afterInitial; i < values.size(); ++i) {
        if (received[i].address == kTemperature &&
            values[i].value.asDouble().value_or(0.0) == Catch::Approx(55.5)) {
            sawTheChange = true;
            CHECK(values[i].quality == StatusCode::Good);
            CHECK(values[i].value.type() == DataType::Double);
            CHECK(values[i].sourceTime.hasValue());
        }
    }
    CHECK(sawTheChange);

    SECTION("unsubscribe stops delivery") {
        CHECK(driver.unsubscribeAll());
        const std::size_t before = values.size();
        fixture.server.setDouble("Plant.Line1.Temperature", 77.7);
        for (int i = 0; i < 40; ++i) {
            CHECK(driver.service(std::chrono::milliseconds{20}));
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        // A callback firing into a destroyed Connector worker is a
        // use-after-free, so this is not a nicety.
        CHECK(values.size() == before);
    }

    CHECK(driver.disconnect());
}

TEST_CASE("the driver does not claim what it cannot do",
          "[opcua][contract][capabilities]") {
    OpcUaClientDriver driver;
    const auto info = driver.info();

    CHECK(info.capabilities.browse);
    CHECK(info.capabilities.subscribe);
    CHECK(info.capabilities.write);
    CHECK(info.capabilities.structuredTypes);

    // historyRead stays false until step 11 builds the HistoryTransporter that
    // consumes it, and discovery until step 13 appends probe() to the vtable.
    // Declaring either now would make the contract assert a path nothing calls -
    // which is precisely what declaredCapabilitiesMatchBehaviour exists to
    // catch, so these two assertions are the plan held to its word.
    CHECK_FALSE(info.capabilities.historyRead);
    CHECK_FALSE(info.capabilities.discovery);
}

// ---------------------------------------------------------------------------
// The security matrix
// ---------------------------------------------------------------------------
//
// Every row is against a REAL open62541 server configured that way, with
// certificates generated at test time rather than committed - a committed
// certificate expires, and a test that starts failing on a date is worse than
// no test.
//
// What this pins down is not that security "works" but that a REFUSAL IS
// REPORTED AS WHAT IT IS. A wrong password reported as a generic connection
// failure sends an engineer to check the network; reported as
// BadUserAccessDenied it sends them to the credential. On a plant network at
// 3am that distinction is the whole value of the field.
//
// Note what the password rows do NOT do: put a password in `config.settings`.
// The model carries only `credentialRef`, and the secret is resolved locally
// from a 0600 file. Testing it any other way would test a path the product
// does not have.

namespace {

/// Write a credentials file the way a Connector's operator would, in the
/// session's own temporary directory and at mode 0600.
class CredentialsFile {
public:
    explicit CredentialsFile(const std::string& line) {
        path_ = std::filesystem::temp_directory_path() /
                ("otgate-test-credentials-" + std::to_string(::getpid()) + "-" +
                 std::to_string(counter()) + ".conf");
        std::ofstream out{path_};
        out << line << "\n";
        out.close();
        std::filesystem::permissions(path_, std::filesystem::perms::owner_read |
                                                std::filesystem::perms::owner_write);
    }

    ~CredentialsFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    CredentialsFile(const CredentialsFile&) = delete;
    CredentialsFile& operator=(const CredentialsFile&) = delete;
    CredentialsFile(CredentialsFile&&) = delete;
    CredentialsFile& operator=(CredentialsFile&&) = delete;

    [[nodiscard]] std::string path() const { return path_.string(); }

private:
    static int counter() {
        static int next = 0;
        return ++next;
    }

    std::filesystem::path path_;
};

void setSetting(ConnectionConfig& config, const std::string& key,
                const std::string& value) {
    config.settings.emplace_back(key, value);
}

}  // namespace

TEST_CASE("UA security: anonymous", "[opcua][security]") {
    OpcUaTestServer server;
    OpcUaTestServer::Security security;
    security.anonymous = true;
    REQUIRE(server.start(security));

    OpcUaClientDriver driver;
    ConnectionConfig config;
    config.endpoint = server.endpoint();
    config.timeout = std::chrono::seconds{5};

    const auto status = driver.connect(config);
    INFO("connect: " << status.toString());
    CHECK(status);
    CHECK(driver.state() == ConnectionState::Connected);
    CHECK(driver.disconnect());
}

TEST_CASE("UA security: username and password", "[opcua][security]") {
    OpcUaTestServer server;
    OpcUaTestServer::Security security;
    // Anonymous OFF, as a locked-down plant server has it: otherwise a driver
    // that silently fell back to anonymous would pass every row below.
    security.anonymous = false;
    security.username = "operator";
    security.password = "correct-horse-battery-staple";
    // ENCRYPTED, because open62541's server refuses a username token over an
    // unencrypted channel at all - and it is right to: a password sent over
    // `#None` is readable by anyone on the plant network. So this is the shape
    // a real locked-down server has, and the only shape in which the username
    // path can be tested honestly. (The row below pins that refusal down
    // separately, so the protection is asserted rather than assumed.)
    security.encryption = true;
    REQUIRE(server.start(security));

    ConnectionConfig config;
    config.endpoint = server.endpoint();
    config.timeout = std::chrono::seconds{15};
    setSetting(config, "securityMode", "signandencrypt");
    setSetting(config, "securityPolicy", "Basic256Sha256");
    setSetting(config, "trustAnyServer", "true");

    SECTION("the right password connects") {
        const CredentialsFile credentials{"plant-ua=correct-horse-battery-staple"};
        OpcUaClientDriver driver;
        setSetting(config, "username", "operator");
        setSetting(config, "credentialRef", "plant-ua");
        setSetting(config, "credentialsFile", credentials.path());

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE(status);
        CHECK(driver.state() == ConnectionState::Connected);

        // Connected is not the claim - a session that can actually read is.
        const auto values = driver.read(std::vector<NodeRef>{NodeRef{kTemperature, 0}});
        REQUIRE(values);
        CHECK((*values)[0].quality == StatusCode::Good);
        CHECK(driver.disconnect());
    }

    SECTION("a wrong password is BadUserAccessDenied, not a generic failure") {
        const CredentialsFile credentials{"plant-ua=wrong"};
        OpcUaClientDriver driver;
        setSetting(config, "username", "operator");
        setSetting(config, "credentialRef", "plant-ua");
        setSetting(config, "credentialsFile", credentials.path());

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE_FALSE(status);
        // THE ASSERTION THIS BLOCK EXISTS FOR. A credential problem must be
        // distinguishable from a network problem, because the two send an
        // engineer to completely different places.
        CHECK(status.code() == StatusCode::BadUserAccessDenied);
        CHECK(driver.state() != ConnectionState::Connected);
    }

    SECTION("an unknown user is refused the same way") {
        const CredentialsFile credentials{"plant-ua=correct-horse-battery-staple"};
        OpcUaClientDriver driver;
        setSetting(config, "username", "nobody");
        setSetting(config, "credentialRef", "plant-ua");
        setSetting(config, "credentialsFile", credentials.path());

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE_FALSE(status);
        CHECK(status.code() == StatusCode::BadUserAccessDenied);
    }

    SECTION("a username with no credentialRef is refused BEFORE connecting") {
        OpcUaClientDriver driver;
        setSetting(config, "username", "operator");

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE_FALSE(status);
        // A configuration error, not an access error: nothing was sent. This
        // is the design rule held to its word - there is no `password` setting
        // to fall back to, so a misconfiguration cannot quietly become a
        // password in MongoDB.
        CHECK(status.code() == StatusCode::BadConfigurationError);
    }

    SECTION("a missing credentials file is a configuration error") {
        OpcUaClientDriver driver;
        setSetting(config, "username", "operator");
        setSetting(config, "credentialRef", "plant-ua");
        setSetting(config, "credentialsFile", "/nonexistent/credentials.conf");

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE_FALSE(status);
        CHECK(status.code() == StatusCode::BadConfigurationError);
        // And the message names the reference, never the secret it would have
        // held - this string reaches the log.
        CHECK(status.toString().find("correct-horse") == std::string::npos);
    }

    SECTION("anonymous is refused when the server does not offer it") {
        OpcUaClientDriver driver;
        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        // The point: a driver that fell back to anonymous on a server that
        // refuses it would look fine here and leak access in the field.
        CHECK_FALSE(status);
        CHECK(driver.state() != ConnectionState::Connected);
    }
}

TEST_CASE("UA security: a password is never sent over an unencrypted channel",
          "[opcua][security]") {
    // Asserted rather than assumed, because it is the one protection in this
    // file that does NOT come from our code - open62541's server refuses a
    // username token on a `#None` channel, and that refusal is the reason the
    // matrix above runs encrypted.
    //
    // It is worth a test of its own: if a future open62541 relaxed it, or a
    // future configuration here set `allowNonePolicyPassword`, a plant
    // password would start crossing the network in clear and every other row
    // would still pass.
    OpcUaTestServer server;
    OpcUaTestServer::Security security;
    security.anonymous = false;
    security.username = "operator";
    security.password = "correct-horse-battery-staple";
    security.encryption = false;  // no encrypting policy at all
    REQUIRE(server.start(security));

    const CredentialsFile credentials{"plant-ua=correct-horse-battery-staple"};
    OpcUaClientDriver driver;
    ConnectionConfig config;
    config.endpoint = server.endpoint();
    config.timeout = std::chrono::seconds{5};
    setSetting(config, "username", "operator");
    setSetting(config, "credentialRef", "plant-ua");
    setSetting(config, "credentialsFile", credentials.path());

    const auto status = driver.connect(config);
    INFO("connect: " << status.toString());
    // Even with the CORRECT password. The channel, not the credential, is what
    // is wrong here.
    CHECK_FALSE(status);
    CHECK(driver.state() != ConnectionState::Connected);
}

TEST_CASE("UA security: Basic256Sha256 with certificates",
          "[opcua][security][pki]") {
    OpcUaTestServer server;
    OpcUaTestServer::Security security;
    security.encryption = true;
    REQUIRE(server.start(security));
    REQUIRE_FALSE(server.certificate().empty());

    ConnectionConfig config;
    config.endpoint = server.endpoint();
    config.timeout = std::chrono::seconds{15};

    SECTION("an encrypted session reads and writes real values") {
        OpcUaClientDriver driver;
        setSetting(config, "securityMode", "signandencrypt");
        setSetting(config, "securityPolicy", "Basic256Sha256");
        setSetting(config, "trustAnyServer", "true");

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        REQUIRE(status);

        server.setDouble("Plant.Line1.Temperature", 33.25);
        const auto values = driver.read(std::vector<NodeRef>{NodeRef{kTemperature, 0}});
        REQUIRE(values);
        CHECK((*values)[0].quality == StatusCode::Good);
        CHECK(*(*values)[0].value.asDouble() == Catch::Approx(33.25));

        // And a write over the encrypted channel, because the gateway's whole
        // southbound purpose is bidirectional.
        const std::vector<WriteRequest> requests{
            WriteRequest{NodeRef{kTemperature, 0}, Variant::fromDouble(44.5)}};
        const auto statuses = driver.write(requests);
        REQUIRE(statuses);
        CHECK((*statuses)[0]);
        CHECK(server.readDouble("Plant.Line1.Temperature") == Catch::Approx(44.5));

        CHECK(driver.disconnect());
    }

    SECTION("an untrusted server certificate is REFUSED") {
        OpcUaClientDriver driver;
        setSetting(config, "securityMode", "signandencrypt");
        setSetting(config, "securityPolicy", "Basic256Sha256");
        // A trust list that exists and is empty, and trustAnyServer
        // deliberately NOT set. A driver that accepted here would make
        // encryption theatre: the channel would be private with whoever
        // answered the address, which is exactly what a man in the middle
        // provides.
        setSetting(config, "trustList", "/nonexistent/trust");

        const auto status = driver.connect(config);
        INFO("connect: " << status.toString());
        CHECK_FALSE(status);
        CHECK(driver.state() != ConnectionState::Connected);
    }

    SECTION("asking for encryption a server does not offer fails cleanly") {
        // A second server with no encryption at all, so the requested policy
        // genuinely is not on offer.
        OpcUaTestServer plain;
        REQUIRE(plain.start());

        OpcUaClientDriver driver;
        ConnectionConfig plainConfig;
        plainConfig.endpoint = plain.endpoint();
        plainConfig.timeout = std::chrono::seconds{10};
        setSetting(plainConfig, "securityMode", "signandencrypt");
        setSetting(plainConfig, "securityPolicy", "Basic256Sha256");
        setSetting(plainConfig, "trustAnyServer", "true");

        const auto status = driver.connect(plainConfig);
        INFO("connect: " << status.toString());
        // Refused, not silently downgraded to an unencrypted channel - a
        // downgrade would mean a configuration asking for encryption got none
        // and said nothing.
        CHECK_FALSE(status);
        CHECK(driver.state() != ConnectionState::Connected);
    }
}
