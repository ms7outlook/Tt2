// The Modbus driver.
//
// Declares `subscribe`, `write` and `poll`:
//
//   subscribe  the primary path. The driver owns its scan loop, because only
//              the driver sees the whole tag set and therefore only the driver
//              can coalesce adjacent registers into block reads. See
//              scan_plan.hpp for why that is the difference between a usable
//              and an unusable driver.
//   poll       the fallback the Connector takes when a subscription was
//              refused. Declaring both is not double-counting:
//              apps/connector/src/connector.cpp polls only
//              `if (!subscribed_ && caps.poll)`.
//   write      FC05/06/15/16, coalesced the same way as reads.
//
// It does NOT declare `browse` or `discovery`, and that is a statement of fact
// rather than an omission. Modbus has no self-description: a register is
// sixteen bits with no name, no type and no unit, and nothing on the wire says
// what it means. A driver that faked a tree would be lying to the contract
// suite, and the suite is built to catch exactly that (see
// declaredCapabilitiesMatchBehaviour). What discovery there is - probing which
// register ranges answer, and matching a device profile - arrives in step 11
// and produces addresses, not a browse tree.
//
// TCP and RTU are one driver, not two. libmodbus presents the same API for
// both, so the difference is confined to connect() and to which settings are
// read. The endpoint scheme selects:
//
//     tcp://10.0.4.17:502
//     rtu:///dev/ttyUSB0          with baud/parity/databits/stopbits settings
//
// THREADING: per the SPI, one thread per datasource. Every method below runs on
// it, including the scan issued from service(), so the libmodbus context needs
// no locking. state() is the documented exception and reads an atomic through
// DriverBase.

#ifndef OTGATE_DRIVERS_MODBUS_DRIVER_HPP
#define OTGATE_DRIVERS_MODBUS_DRIVER_HPP

#include <chrono>
#include <memory>
#include <span>
#include <vector>

#include "otgate/driver/driver_base.hpp"
#include "otgate/drivers/scan_plan.hpp"

namespace otgate::drivers::modbus {

/// Counters for the tests and for step 16's health monitoring. Not part of the
/// SPI - the contract suite reaches a driver only through IDriver - but the
/// scan planner's whole justification is a claim about request counts, and a
/// claim about performance that nothing measures is an opinion.
struct ModbusStats {
    std::uint64_t blockReads{0};      ///< requests actually issued
    std::uint64_t registersRead{0};   ///< registers fetched, wasted ones included
    std::uint64_t tagsPublished{0};
    std::uint64_t readErrors{0};
    std::uint64_t writes{0};
    std::uint64_t reconnects{0};
};

class ModbusDriver final : public driver::DriverBase {
public:
    ModbusDriver();
    ~ModbusDriver() override;

    ModbusDriver(const ModbusDriver&) = delete;
    ModbusDriver& operator=(const ModbusDriver&) = delete;
    ModbusDriver(ModbusDriver&&) = delete;
    ModbusDriver& operator=(ModbusDriver&&) = delete;

    [[nodiscard]] Status connect(const driver::ConnectionConfig& config) override;
    [[nodiscard]] Status disconnect() override;

    [[nodiscard]] Result<std::vector<VQT>> read(
        std::span<const driver::NodeRef> nodes) override;
    [[nodiscard]] Result<std::vector<Status>> write(
        std::span<const driver::WriteRequest> requests) override;

    [[nodiscard]] Status subscribe(std::span<const driver::NodeRef> nodes,
                                   const driver::SubscribeOptions& options,
                                   driver::DataCallback callback) override;
    [[nodiscard]] Status unsubscribeAll() override;

    [[nodiscard]] Status service(std::chrono::milliseconds budget) override;

    /// Test and diagnostic surface.
    [[nodiscard]] ModbusStats stats() const;

    /// The plan the current subscription is scanning, so a test can assert that
    /// 100 consecutive registers really did become one request rather than
    /// inferring it from timing.
    [[nodiscard]] std::vector<ScanBlock> currentPlan() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::drivers::modbus

#endif  // OTGATE_DRIVERS_MODBUS_DRIVER_HPP
