// The OPC UA client driver.
//
// The other half of the step-6 pair. Where Modbus is a protocol with no
// self-description and no subscriptions, UA has both - so between them they
// prove the SPI frozen in step 4 against each end of the problem space, and
// everything in Tier 2 and 3 is a variation on one of these two shapes.
//
// Declares `browse`, `subscribe`, `read`, `write` and `structuredTypes`.
//
// `historyRead` stays FALSE, deliberately. UA has HistoryRead and this driver
// could call it, but the object that consumes it - `HistoryTransporter` - is
// step 11. Declaring the capability now would make the contract suite assert a
// path nothing calls, and the suite's `declaredCapabilitiesMatchBehaviour`
// check exists precisely to stop a driver claiming more than it does.
//
// `discovery` also stays false for now: `probe()` is appended to the vtable in
// step 13, where the discovery pipeline that calls it is built. The ABI permits
// that append without a version bump (see abi.h), which is why the freeze was
// written with `vtable_size` in the first place.
//
// THREADING - the constraint that shapes this file.
//
// open62541's client is single-threaded when driven by `UA_Client_run_iterate`,
// and that is the ONLY way it satisfies the SPI's one-thread-per-datasource
// contract. `service()` calls `run_iterate`, which is where open62541 invokes
// its own callbacks - so a monitored-item notification arrives on the datasource
// thread by construction rather than by marshalling. Using open62541's async
// API instead would introduce a second thread and break the contract silently.
// The plan says so explicitly and so does this comment, so that a later change
// cannot quietly do it.
//
// SECURITY. Full, as chosen: anonymous, username/password, and Basic256Sha256
// with certificates. The password never travels in the model - see
// `driver.credentialRef` in connect(), and docs/drivers.md for why.

#ifndef OTGATE_DRIVERS_OPCUA_CLIENT_DRIVER_HPP
#define OTGATE_DRIVERS_OPCUA_CLIENT_DRIVER_HPP

#include <chrono>
#include <memory>
#include <span>
#include <vector>

#include "otgate/driver/driver_base.hpp"

namespace otgate::drivers::opcua {

/// Counters for the tests and for step 16's health monitoring.
struct OpcUaStats {
    std::uint64_t reads{0};
    std::uint64_t writes{0};
    std::uint64_t browseCalls{0};
    std::uint64_t nodesBrowsed{0};
    std::uint64_t notifications{0};   ///< monitored-item data changes delivered
    std::uint64_t events{0};          ///< A&C events delivered
    std::uint64_t reconnects{0};
    std::uint64_t serviceFaults{0};
};

class OpcUaClientDriver final : public driver::DriverBase {
public:
    OpcUaClientDriver();
    ~OpcUaClientDriver() override;

    OpcUaClientDriver(const OpcUaClientDriver&) = delete;
    OpcUaClientDriver& operator=(const OpcUaClientDriver&) = delete;
    OpcUaClientDriver(OpcUaClientDriver&&) = delete;
    OpcUaClientDriver& operator=(OpcUaClientDriver&&) = delete;

    [[nodiscard]] Status connect(const driver::ConnectionConfig& config) override;
    [[nodiscard]] Status disconnect() override;

    [[nodiscard]] Result<driver::BrowsePage> browse(
        const driver::NodeRef& parent, const driver::BrowseCursor& cursor) override;

    [[nodiscard]] Result<std::vector<VQT>> read(
        std::span<const driver::NodeRef> nodes) override;
    [[nodiscard]] Result<std::vector<Status>> write(
        std::span<const driver::WriteRequest> requests) override;

    [[nodiscard]] Status subscribe(std::span<const driver::NodeRef> nodes,
                                   const driver::SubscribeOptions& options,
                                   driver::DataCallback callback) override;
    [[nodiscard]] Status unsubscribeAll() override;

    [[nodiscard]] Status service(std::chrono::milliseconds budget) override;

    [[nodiscard]] OpcUaStats stats() const;

    /// Public only because open62541's notification callback is a free C
    /// function that receives the Impl as its context and has to name the type.
    /// Nothing outside this driver's own translation unit touches it.
    struct Impl;

private:
    /// Fill in each variable entry's data type and writability.
    ///
    /// UA's Browse service returns neither, but the model cannot create a tag
    /// without the type and cannot offer a setpoint without the writability -
    /// so a second Read service call describes the whole page at once.
    void describeVariables(driver::BrowsePage& page);

    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::drivers::opcua

#endif  // OTGATE_DRIVERS_OPCUA_CLIENT_DRIVER_HPP
