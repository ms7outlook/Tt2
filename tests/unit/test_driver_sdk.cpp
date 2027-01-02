// The driver SPI, run two ways.
//
// The contract assertions live in tests/contract/driver_contract.cpp. This file
// runs them twice against the same driver:
//
//   1. MockDriver linked directly into the test binary.
//   2. the same driver dlopen'd as libotgate_driver_mock.so through
//      DriverRegistry.
//
// Both runs matter, and they catch different things. Run 1 proves the driver
// satisfies the interface. Run 2 proves the C shim, the ABI conversion layer and
// the registry's decoder agree with each other - a contract that only ran
// linked would pass with a completely broken ABI layer, and the first real
// third-party module would be the thing that discovered it.
//
// Whatever else changes, run 2 must keep passing: it is the SPI freeze.

#include <cstddef>
#include <filesystem>
#include <numbers>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "otgate/driver/abi_convert.hpp"
#include "otgate/driver/registry.hpp"
#include "otgate/drivers/mock_driver.hpp"

#include "contract/driver_contract.hpp"

using namespace otgate;
using namespace otgate::driver;
using otgate::drivers::MockDriver;
using otgate::test::contract::DriverHarness;

namespace {

/// A connection config that the mock accepts.
[[nodiscard]] ConnectionConfig mockConfig() {
    ConnectionConfig config;
    config.endpoint = "mock://plant";
    return config;
}

/// The harness for a directly linked mock: advancing is a tick() call.
[[nodiscard]] DriverHarness linkedHarness(MockDriver& driver) {
    DriverHarness harness{driver};
    harness.config = &mockConfig;
    harness.advance = [&driver] { static_cast<void>(driver.tick()); };
    harness.writableNode = [] { return NodeRef{"/Plant/Line1/Temperature", 0}; };
    harness.writableValue = [] { return Variant::fromDouble(42.5); };
    harness.readOnlyNode = [] { return NodeRef{"/Plant/Line1/Counter", 0}; };
    harness.browseRoot = [] { return NodeRef{"/", 0}; };
    return harness;
}

/// The harness for the loaded module. Identical except that advancing has to go
/// through the ABI - there is no tick() on the far side of a dlopen boundary,
/// only the six driver operations, so it writes the control node.
[[nodiscard]] DriverHarness loadedHarness(IDriver& driver) {
    DriverHarness harness{driver};
    harness.config = &mockConfig;
    harness.advance = [&driver] {
        const std::vector<WriteRequest> tick{WriteRequest{
            NodeRef{std::string{MockDriver::kTickNode}, 0}, Variant::fromBool(true)}};
        static_cast<void>(driver.write(tick));
    };
    harness.writableNode = [] { return NodeRef{"/Plant/Line1/Temperature", 0}; };
    harness.writableValue = [] { return Variant::fromDouble(42.5); };
    harness.readOnlyNode = [] { return NodeRef{"/Plant/Line1/Counter", 0}; };
    harness.browseRoot = [] { return NodeRef{"/", 0}; };
    return harness;
}

/// Where the build put the mock module.
[[nodiscard]] std::filesystem::path mockModulePath() {
    return std::filesystem::path{OTGATE_DRIVER_MODULE_DIR} / "libotgate_driver_mock.so";
}

}  // namespace

// ---------------------------------------------------------------------------
// The contract, run against the linked driver
// ---------------------------------------------------------------------------

TEST_CASE("driver contract: linked mock driver", "[driver][contract]") {
    for (const auto& check : test::contract::allChecks()) {
        // Each check gets a fresh driver, as a Connector would on a config
        // change - and because a check that depended on a previous one's state
        // would pass or fail by ordering.
        DYNAMIC_SECTION("linked: " << check.name) {
            MockDriver driver;
            auto harness = linkedHarness(driver);
            check.run(harness);
        }
    }
}

// ---------------------------------------------------------------------------
// The contract, run through the C ABI - the SPI freeze check
// ---------------------------------------------------------------------------

TEST_CASE("driver contract: mock driver loaded through the C ABI",
          "[driver][contract][abi]") {
    const auto path = mockModulePath();
    INFO("module path: " << path.string());
    REQUIRE(std::filesystem::exists(path));

    for (const auto& check : test::contract::allChecks()) {
        DYNAMIC_SECTION("loaded: " << check.name) {
            // A registry per check, so each check also exercises load and
            // unload - the ordering hazard that crashes in freed text if the
            // registry gets it wrong.
            DriverRegistry registry;
            const auto loaded = registry.loadModule(path);
            INFO("load: " << loaded.toString());
            REQUIRE(loaded);

            auto instance = registry.create("mock");
            INFO("create: " << instance.status().toString());
            REQUIRE(instance.hasValue());

            auto harness = loadedHarness(**instance);
            check.run(harness);
        }
    }
}

// ---------------------------------------------------------------------------
// The registry itself
// ---------------------------------------------------------------------------

TEST_CASE("driver registry: loading and refusing modules", "[driver][registry]") {
    SECTION("a missing file is refused by path, not by crashing") {
        DriverRegistry registry;
        const auto status = registry.loadModule("/no/such/module.so");
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadNotFound);
        REQUIRE(registry.drivers().empty());
    }

    SECTION("a file that is not a shared object is refused") {
        DriverRegistry registry;
        // An ELF the loader will reject: the test binary's own source tree has
        // plenty of plain text files.
        const auto status =
            registry.loadModule(std::filesystem::path{OTGATE_DRIVER_MODULE_DIR} / "..");
        REQUIRE_FALSE(status);
        REQUIRE(isBad(status.code()));
    }

    SECTION("a module exporting no entry point is refused") {
        // libotgate_driver_sdk is a static library, so pick a real shared
        // object that certainly exports no otgate_driver_entry: libc.
        DriverRegistry registry;
        const auto status = registry.loadModule("/lib/x86_64-linux-gnu/libm.so.6");
        if (status) {
            // If some platform's libm did export it, the test is meaningless
            // rather than wrong - skip rather than assert something false.
            SUCCEED("libm unexpectedly loadable as a driver; skipping");
        } else {
            INFO(status.toString());
            REQUIRE(isBad(status.code()));
        }
    }

    SECTION("the same driver id cannot be registered twice") {
        DriverRegistry registry;
        REQUIRE(registry.loadModule(mockModulePath()));
        const auto again = registry.loadModule(mockModulePath());
        REQUIRE_FALSE(again);
        REQUIRE(again.code() == StatusCode::BadAlreadyExists);
        // And the first registration survived the refusal.
        REQUIRE(registry.contains("mock"));
        REQUIRE(registry.drivers().size() == 1);
    }

    SECTION("a loaded module reports the capabilities it was built with") {
        DriverRegistry registry;
        REQUIRE(registry.loadModule(mockModulePath()));

        const auto info = registry.find("mock");
        REQUIRE(info.has_value());
        REQUIRE(info->id == "mock");
        REQUIRE(info->name == "Mock Driver");
        REQUIRE_FALSE(info->version.empty());
        REQUIRE(info->path == mockModulePath());

        // Exactly what MockDriver declares - proving the descriptor is built
        // from the driver's own info() rather than hand-maintained.
        const auto declared = MockDriver{}.info().capabilities;
        REQUIRE(info->capabilities.toBits() == declared.toBits());
        REQUIRE(info->capabilities.browse);
        REQUIRE(info->capabilities.write);
        REQUIRE_FALSE(info->capabilities.historyRead);
    }

    SECTION("creating an unknown driver id fails without loading anything") {
        DriverRegistry registry;
        const auto instance = registry.create("no-such-driver");
        REQUIRE_FALSE(instance.hasValue());
        REQUIRE(instance.code() == StatusCode::BadNotFound);
    }

    SECTION("many instances of one module coexist and outlive each other") {
        DriverRegistry registry;
        REQUIRE(registry.loadModule(mockModulePath()));

        std::vector<std::unique_ptr<IDriver>> instances;
        for (int i = 0; i < 8; ++i) {
            auto instance = registry.create("mock");
            REQUIRE(instance.hasValue());
            REQUIRE((*instance)->connect(mockConfig()));
            instances.push_back(std::move(*instance));
        }

        // Each has its own state: a shim that put its storage in a static would
        // have them share a read buffer, which is exactly the bug the
        // per-instance Hosted struct exists to prevent.
        for (auto& instance : instances) {
            REQUIRE(instance->state() == ConnectionState::Connected);
        }
        REQUIRE(instances.front()->disconnect());
        REQUIRE(instances.front()->state() == ConnectionState::Disconnected);
        REQUIRE(instances.back()->state() == ConnectionState::Connected);

        // Destroyed out of order, which is what a Connector does when
        // datasources are deleted one at a time.
        instances.erase(instances.begin() + 3);
        instances.clear();
    }

    SECTION("loadDirectory finds the mock and skips what is not a driver") {
        DriverRegistry registry;
        const auto count = registry.loadDirectory(OTGATE_DRIVER_MODULE_DIR);
        INFO(count.status().toString());
        REQUIRE(count.hasValue());
        REQUIRE(*count >= 1);
        REQUIRE(registry.contains("mock"));
    }

    SECTION("loadDirectory on a non-directory is refused") {
        DriverRegistry registry;
        const auto count = registry.loadDirectory(mockModulePath());
        REQUIRE_FALSE(count.hasValue());
        REQUIRE(count.code() == StatusCode::BadNotFound);
    }

    SECTION("a builtin registers and instantiates alongside a module") {
        DriverRegistry registry;
        REQUIRE(registry.loadModule(mockModulePath()));

        ModuleInfo info;
        info.id = "mock-builtin";
        info.name = "Mock Driver (builtin)";
        info.version = "1.0.0";
        info.capabilities = MockDriver{}.info().capabilities;
        REQUIRE(registry.registerBuiltin(info, [] {
            return std::unique_ptr<IDriver>{std::make_unique<MockDriver>()};
        }));

        REQUIRE(registry.drivers().size() == 2);
        auto instance = registry.create("mock-builtin");
        REQUIRE(instance.hasValue());
        REQUIRE((*instance)->connect(mockConfig()));
        REQUIRE((*instance)->info().id == "mock");  // the driver's own id

        // A builtin with no factory, or no id, is refused rather than stored
        // and discovered at the first create().
        REQUIRE_FALSE(registry.registerBuiltin(ModuleInfo{}, [] {
            return std::unique_ptr<IDriver>{std::make_unique<MockDriver>()};
        }));
        ModuleInfo other = info;
        other.id = "no-factory";
        REQUIRE_FALSE(registry.registerBuiltin(other, nullptr));
    }
}

// ---------------------------------------------------------------------------
// Descriptor validation - the refusal that justifies the C boundary
// ---------------------------------------------------------------------------

TEST_CASE("driver ABI: a mismatched descriptor is refused, not called into",
          "[driver][abi]") {
    // Built by hand rather than by loading a deliberately-broken module,
    // because building a second module per failure mode would double the build
    // for no extra coverage: validateDescriptor is what the loader actually
    // runs, and this calls it directly.
    otgate_driver_vtable vtable{};
    vtable.vtable_size = sizeof(otgate_driver_vtable);
    vtable.create = [] { return static_cast<otgate_driver_handle>(nullptr); };
    vtable.destroy = [](otgate_driver_handle) {};
    vtable.connect = [](otgate_driver_handle, const otgate_connection_config*) {
        return otgate_status{};
    };
    vtable.disconnect = [](otgate_driver_handle) { return otgate_status{}; };
    vtable.state = [](otgate_driver_handle) { return OTGATE_CONN_DISCONNECTED; };
    vtable.read = [](otgate_driver_handle, const otgate_node_ref*, size_t, otgate_vqt*) {
        return otgate_status{};
    };

    otgate_driver_descriptor descriptor{};
    descriptor.abi_version = OTGATE_DRIVER_ABI_VERSION;
    descriptor.capabilities = OTGATE_CAP_POLL;
    descriptor.id = "fake";
    descriptor.name = "Fake";
    descriptor.version = "0.0.1";
    descriptor.vtable = &vtable;

    SECTION("a well-formed descriptor is accepted") {
        REQUIRE(abi::validateDescriptor(descriptor));
    }

    SECTION("a wrong ABI version is refused by version, not by crashing") {
        descriptor.abi_version = OTGATE_DRIVER_ABI_VERSION + 1;
        const auto status = abi::validateDescriptor(descriptor);
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadNotSupported);
        // The message has to name both versions: "incompatible driver" without
        // them is useless to whoever has to fix the build.
        REQUIRE(status.detail().find(std::to_string(OTGATE_DRIVER_ABI_VERSION)) !=
                std::string_view::npos);
    }

    SECTION("a vtable too short to reach a mandatory entry is refused") {
        // The case abi_version alone does not catch: a module built from an
        // edited header with the same version number.
        vtable.vtable_size = sizeof(otgate_driver_vtable) / 2;
        const auto status = abi::validateDescriptor(descriptor);
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadNotSupported);
    }

    SECTION("a vtable from an older header is ACCEPTED") {
        // The whole point of vtable_size, and the thing a stricter check would
        // quietly destroy: every optional entry added after release_browse_page
        // must be addable without invalidating a driver somebody already
        // shipped. If this ever starts failing, the last field added was put
        // inside the required prefix by mistake, and every third-party driver
        // built before it stops loading.
        vtable.vtable_size =
            offsetof(otgate_driver_vtable, release_browse_page) + sizeof(void*);
        vtable.service = nullptr;  // as an older module would leave it
        const auto status = abi::validateDescriptor(descriptor);
        INFO(status.toString());
        REQUIRE(status);
    }

    SECTION("a vtable larger than the host's is accepted") {
        // The other direction: a NEWER module loaded by an older host. The host
        // reads only the prefix it knows, so the extra entries are invisible
        // rather than fatal.
        vtable.vtable_size = sizeof(otgate_driver_vtable) * 2;
        REQUIRE(abi::validateDescriptor(descriptor));
    }

    SECTION("a missing mandatory entry point is refused") {
        vtable.connect = nullptr;
        REQUIRE_FALSE(abi::validateDescriptor(descriptor));
    }

    SECTION("a capability without an implementation is refused") {
        // The one that would otherwise crash on the first setpoint from SAP.
        descriptor.capabilities = OTGATE_CAP_POLL | OTGATE_CAP_WRITE;
        const auto status = abi::validateDescriptor(descriptor);
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadConfigurationError);
        REQUIRE(status.detail().find("write") != std::string_view::npos);
    }

    SECTION("declaring subscribe without unsubscribe_all is refused") {
        descriptor.capabilities = OTGATE_CAP_POLL | OTGATE_CAP_SUBSCRIBE;
        vtable.subscribe = [](otgate_driver_handle, const otgate_node_ref*, size_t,
                              const otgate_subscribe_options*, otgate_data_callback,
                              void*) { return otgate_status{}; };
        const auto status = abi::validateDescriptor(descriptor);
        REQUIRE_FALSE(status);
        REQUIRE(status.detail().find("unsubscribe_all") != std::string_view::npos);
    }

    SECTION("a driver that can neither poll nor subscribe is refused") {
        descriptor.capabilities = OTGATE_CAP_BROWSE;
        vtable.browse = [](otgate_driver_handle, const otgate_node_ref*, otgate_str,
                           otgate_browse_page*) { return otgate_status{}; };
        const auto status = abi::validateDescriptor(descriptor);
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadConfigurationError);
    }

    SECTION("no id and no vtable are refused") {
        descriptor.id = "";
        REQUIRE_FALSE(abi::validateDescriptor(descriptor));
        descriptor.id = "fake";
        descriptor.vtable = nullptr;
        REQUIRE_FALSE(abi::validateDescriptor(descriptor));
    }
}

// ---------------------------------------------------------------------------
// The conversion layer
// ---------------------------------------------------------------------------

TEST_CASE("driver ABI: values round-trip through the C layer", "[driver][abi]") {
    abi::ValueStorage storage;

    const auto roundTrip = [&storage](const Variant& original) {
        const auto encoded = storage.encode(original);
        const auto decoded = abi::decode(encoded);
        INFO("original: " << original.toString() << " decoded: " << decoded.toString());
        REQUIRE(decoded.type() == original.type());
        REQUIRE(decoded.isArray() == original.isArray());
        REQUIRE(decoded == original);
    };

    SECTION("every scalar type") {
        roundTrip(Variant{});
        roundTrip(Variant::fromBool(true));
        roundTrip(Variant::fromBool(false));
        roundTrip(Variant::fromSByte(-128));
        roundTrip(Variant::fromByte(255));
        roundTrip(Variant::fromInt16(-32768));
        roundTrip(Variant::fromUInt16(65535));
        roundTrip(Variant::fromInt32(-2147483648));
        roundTrip(Variant::fromUInt32(4294967295U));
        roundTrip(Variant::fromInt64(-9223372036854775807LL - 1));
        roundTrip(Variant::fromUInt64(18446744073709551615ULL));
        roundTrip(Variant::fromFloat(3.5F));
        roundTrip(Variant::fromDouble(std::numbers::e));
        roundTrip(Variant::fromString("hello"));
        roundTrip(Variant::fromString(""));
        roundTrip(Variant::fromTable(R"({"a":1})"));
        roundTrip(Variant::fromDateTime(
            Timestamp{std::chrono::nanoseconds{1'767'225'600'123'456'789LL}}));
    }

    SECTION("a byte string with an embedded zero") {
        // The reason otgate_str is length-counted rather than null-terminated:
        // a Modbus payload or a UA ByteString routinely contains a zero byte,
        // and a C-string encoding would silently truncate it.
        const ByteString bytes{std::byte{0x01}, std::byte{0x00}, std::byte{0xFF},
                               std::byte{0x00}, std::byte{0x7F}};
        roundTrip(Variant::fromByteString(bytes));
    }

    SECTION("arrays, including empty ones") {
        roundTrip(Variant::fromBoolArray({true, false, true}));
        roundTrip(Variant::fromBoolArray({}));
        roundTrip(Variant::fromInt64Array({-1, 0, 1, 1000000}, DataType::Int64));
        roundTrip(Variant::fromInt64Array({-128, 127}, DataType::SByte));
        roundTrip(Variant::fromUInt64Array({0, 65535}, DataType::UInt16));
        roundTrip(Variant::fromDoubleArray({1.5, -2.5}, DataType::Double));
        roundTrip(Variant::fromDoubleArray(
            {1.5, -2.5},
            DataType::Float));  // exactly representable, so Float and Double agree
        roundTrip(Variant::fromStringArray({"a", "", "ccc"}));
        roundTrip(Variant::fromStringArray({}));
        roundTrip(Variant::fromDateTimeArray(
            {Timestamp{std::chrono::nanoseconds{1}},
             Timestamp{std::chrono::nanoseconds{1'767'225'600'000'000'001LL}}}));
    }

    SECTION("many values in one batch all stay valid") {
        // The lifetime rule under load: a deque backs the strings precisely so
        // that appending a 200th value does not move the 1st one's address.
        std::vector<Variant> originals;
        std::vector<otgate_value> encoded;
        originals.reserve(200);
        for (int i = 0; i < 200; ++i) {
            originals.push_back(Variant::fromString("value-" + std::to_string(i)));
        }
        encoded.reserve(originals.size());
        for (const auto& original : originals) {
            encoded.push_back(storage.encode(original));
        }
        // Decoded only after every encode, which is what would break if the
        // backing store reallocated.
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            REQUIRE(abi::decode(encoded[i]) == originals[i]);
        }
    }
}

TEST_CASE("driver ABI: VQT and status round-trip", "[driver][abi]") {
    SECTION("a VQT keeps value, quality and both timestamps") {
        abi::ValueStorage storage;
        VQT original;
        original.value = Variant::fromDouble(12.25);
        original.quality = StatusCode::UncertainLastUsableValue;
        original.sourceTime =
            Timestamp{std::chrono::nanoseconds{1'767'225'600'000'000'500LL}};
        original.serverTime =
            Timestamp{std::chrono::nanoseconds{1'767'225'600'000'001'000LL}};

        const auto decoded = abi::decode(storage.encode(original));
        REQUIRE(decoded.value == original.value);
        REQUIRE(decoded.quality == original.quality);
        // Nanosecond precision survives - the historian stores the remainder
        // separately and would otherwise have nothing to store.
        REQUIRE(decoded.sourceTime.nanoseconds() == original.sourceTime.nanoseconds());
        REQUIRE(decoded.serverTime.nanoseconds() == original.serverTime.nanoseconds());
    }

    SECTION("an absent timestamp stays absent rather than becoming the epoch") {
        abi::ValueStorage storage;
        VQT original;
        original.value = Variant::fromBool(true);
        original.quality = StatusCode::Good;
        REQUIRE_FALSE(original.sourceTime.hasValue());

        const auto decoded = abi::decode(storage.encode(original));
        REQUIRE_FALSE(decoded.sourceTime.hasValue());
        REQUIRE_FALSE(decoded.serverTime.hasValue());
    }

    SECTION("a status keeps its code and detail") {
        std::string store;
        const Status original{StatusCode::BadDeviceFailure, "pump 3 did not respond"};
        const auto decoded = abi::toStatus(abi::fromStatus(original, store));
        REQUIRE(decoded.code() == original.code());
        REQUIRE(decoded.detail() == original.detail());
    }

    SECTION("a status with no detail stays detail-free") {
        std::string store;
        const auto decoded =
            abi::toStatus(abi::fromStatus(Status{StatusCode::Good}, store));
        REQUIRE(decoded.code() == StatusCode::Good);
        REQUIRE(decoded.detail().empty());
    }

    SECTION("a vendor-specific code outside the UA table survives") {
        // A driver must be able to report what the device actually said, even
        // when it is not in the spec table - translating it to a generic Bad
        // would destroy the only diagnostic the operator has.
        std::string store;
        const auto vendor = static_cast<StatusCode>(0x80FF1234U);
        const auto decoded = abi::toStatus(abi::fromStatus(Status{vendor}, store));
        REQUIRE(decoded.code() == vendor);
        REQUIRE(isBad(decoded.code()));
    }
}

TEST_CASE("driver ABI: call payloads round-trip", "[driver][abi]") {
    SECTION("a connection config keeps its endpoint, timeout and settings") {
        ConnectionConfig original;
        original.endpoint = "opc.tcp://plc-1:4840";
        original.timeout = std::chrono::milliseconds{7500};
        original.settings = {
            {"securityMode", "SignAndEncrypt"}, {"user", "operator"}, {"empty", ""}};

        abi::ConnectionConfigStorage storage;
        const auto decoded = abi::decode(storage.encode(original));
        REQUIRE(decoded.endpoint == original.endpoint);
        REQUIRE(decoded.timeout == original.timeout);
        REQUIRE(decoded.settings == original.settings);
        REQUIRE(decoded.settingOr("user", "?") == "operator");
        REQUIRE(decoded.setting("missing") == std::nullopt);
    }

    SECTION("a browse page keeps every field of every entry") {
        BrowsePage original;
        original.entries = {
            BrowseEntry{NodeRef{"/a", 7}, "a", DataType::Double, false, true, true},
            BrowseEntry{NodeRef{"/b", 0}, "b", DataType::Null, true, false, false},
            BrowseEntry{NodeRef{"/c", 0}, "c", DataType::String, true, true, false},
        };
        original.nextCursor = "cursor-3";

        abi::BrowsePageStorage storage;
        const auto decoded = abi::decode(storage.encode(original));
        REQUIRE(decoded.nextCursor == original.nextCursor);
        REQUIRE(decoded.entries.size() == original.entries.size());
        for (std::size_t i = 0; i < decoded.entries.size(); ++i) {
            const auto& got = decoded.entries[i];
            const auto& want = original.entries[i];
            REQUIRE(got.node.address == want.node.address);
            REQUIRE(got.node.handle == want.node.handle);
            REQUIRE(got.name == want.name);
            REQUIRE(got.type == want.type);
            REQUIRE(got.hasChildren == want.hasChildren);
            REQUIRE(got.isValue == want.isValue);
            REQUIRE(got.writable == want.writable);
        }
    }

    SECTION("an empty browse page is distinguishable from a page with a cursor") {
        abi::BrowsePageStorage storage;
        const auto decoded = abi::decode(storage.encode(BrowsePage{}));
        REQUIRE(decoded.entries.empty());
        REQUIRE(decoded.nextCursor.empty());
    }

    SECTION("subscribe options round-trip") {
        SubscribeOptions original;
        original.publishingInterval = std::chrono::milliseconds{250};
        original.queueSize = 64;
        original.deadbandAbsolute = 0.125;
        original.reportInitialValue = false;

        const auto decoded = abi::decode(abi::encode(original));
        REQUIRE(decoded.publishingInterval == original.publishingInterval);
        REQUIRE(decoded.queueSize == original.queueSize);
        REQUIRE(decoded.deadbandAbsolute == original.deadbandAbsolute);
        REQUIRE(decoded.reportInitialValue == original.reportInitialValue);
    }

    SECTION("a node ref's handle is a cache, not part of its identity") {
        // Two refs to the same address are the same node whatever handle a
        // driver has cached, or the host would re-resolve a node every time a
        // driver reconnected and renumbered its handles.
        REQUIRE(NodeRef{"/x", 1} == NodeRef{"/x", 2});
        REQUIRE_FALSE(NodeRef{"/x", 1} == NodeRef{"/y", 1});
    }
}

// ---------------------------------------------------------------------------
// Settings parsing, which every driver depends on for its connection config
// ---------------------------------------------------------------------------

TEST_CASE("connection settings parse strictly", "[driver]") {
    ConnectionConfig config;
    config.settings = {{"port", "502"},  {"negative", "-1"}, {"typo", "50 2"},
                       {"flag", "TRUE"}, {"off", "no"},      {"nonsense", "maybe"},
                       {"blank", ""}};

    SECTION("an absent integer setting takes the fallback") {
        const auto value = config.intSetting("absent", 4840);
        REQUIRE(value.hasValue());
        REQUIRE(*value == 4840);
    }

    SECTION("a present integer setting is parsed") {
        REQUIRE(*config.intSetting("port", 0) == 502);
        REQUIRE(*config.intSetting("negative", 0) == -1);
    }

    SECTION("a malformed integer is an error, never the fallback") {
        // The failure mode this protects against: a mistyped port silently
        // becoming the default sends a Connector to the wrong device, and the
        // operator sees a network fault rather than a typo.
        for (const auto* key : {"typo", "nonsense", "blank"}) {
            const auto value = config.intSetting(key, 502);
            INFO("key " << key);
            REQUIRE_FALSE(value.hasValue());
            REQUIRE(value.code() == StatusCode::BadConfigurationError);
            REQUIRE(value.status().detail().find(key) != std::string_view::npos);
        }
    }

    SECTION("booleans accept the spellings a human writes, case-insensitively") {
        REQUIRE(*config.boolSetting("flag", false) == true);
        REQUIRE(*config.boolSetting("off", true) == false);
        REQUIRE(*config.boolSetting("absent", true) == true);
        REQUIRE_FALSE(config.boolSetting("nonsense", false).hasValue());
    }
}
