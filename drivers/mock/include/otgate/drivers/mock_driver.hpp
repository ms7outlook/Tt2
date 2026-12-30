// The mock driver - a real driver that talks to nothing.
//
// Not a test double. It is a full IDriver implementation with a scriptable
// endpoint, and it is what the Connector, the Core and the end-to-end suite are
// developed against before any hardware or simulator exists. Three jobs:
//
//   1. It is the reference a new driver author copies. Everything the contract
//      suite checks is demonstrated here once, correctly.
//   2. It makes failure testable. Real devices fail at inconvenient moments and
//      cannot be asked to do so on demand; this one can be told to refuse the
//      next connect, go faulted mid-subscription, return bad quality for one
//      tag, or stall for a configurable delay.
//   3. It is the only driver whose values are predictable enough to assert on
//      exactly, which is what lets the store-and-forward test prove "no gaps
//      and no duplicates" rather than "roughly the right number of samples".
//
// The address syntax is deliberately trivial - a bare node name, optionally
// prefixed with a folder path - because the point is to exercise the SPI, not
// to invent a protocol.
//
// ONE CONTROL NODE: writing to "/Control/Tick" advances the simulated endpoint
// by one tick, exactly as tick() does. It exists because the contract suite has
// to drive this driver through the C ABI as well as through this header, and
// across the ABI there is no tick() to call - only the six driver operations. A
// publish thread on a timer would also work but would make the suite depend on
// wall-clock scheduling, and the tests that matter most later ("exactly 200
// samples, no gaps, no duplicates" across a reconnect) need the endpoint to
// produce a known number of values, not approximately that many.

#ifndef OTGATE_DRIVERS_MOCK_DRIVER_HPP
#define OTGATE_DRIVERS_MOCK_DRIVER_HPP

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "otgate/driver/driver_base.hpp"

namespace otgate::drivers {

/// One node on the mock endpoint.
struct MockNode {
    std::string path;  ///< "/Plant/Line1/Temperature"
    Variant value;
    StatusCode quality{StatusCode::Good};
    bool writable{true};

    /// Added to `value` on every poll or publish, for a signal that moves
    /// without anyone writing to it. Zero holds the value still.
    double increment{0.0};
};

/// What the mock pretends its endpoint is doing. Set through connection
/// settings so a test configures it the same way an operator configures a real
/// driver - through the model - rather than by reaching into the object.
struct MockBehaviour {
    /// Fail this many connect() calls before the first success. Models a device
    /// that is still booting.
    int failConnects{0};

    /// Fail every call with this code once connected. Models a device that
    /// accepts a socket and then refuses to answer.
    std::optional<StatusCode> failOperations;

    /// Artificial latency on every operation.
    std::chrono::milliseconds latency{0};

    /// Go Faulted after this many publish ticks. Zero never faults.
    int faultAfterTicks{0};

    /// Tick automatically from service(), at most this often. Zero (the
    /// default) means the endpoint only advances when something ticks it
    /// explicitly.
    ///
    /// OPT-IN deliberately. The contract suite needs an endpoint that produces
    /// a known number of values and nothing else, so "exactly 200 samples, no
    /// gaps, no duplicates" is a statement about the code and not about how
    /// loaded the CI runner was. The Connector suite needs the opposite - a
    /// stream that keeps coming while the Core is dead - so it turns this on
    /// with `driver.mock.autoTickMs`. One driver serves both because the choice
    /// is the test's, not the driver's.
    std::chrono::milliseconds autoTick{0};
};

class MockDriver final : public driver::DriverBase {
public:
    MockDriver();
    ~MockDriver() override;

    MockDriver(const MockDriver&) = delete;
    MockDriver& operator=(const MockDriver&) = delete;
    MockDriver(MockDriver&&) = delete;
    MockDriver& operator=(MockDriver&&) = delete;

    // -- IDriver ------------------------------------------------------------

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

    // -- Test control -------------------------------------------------------
    //
    // Only reachable when the driver is linked directly, which is how the unit
    // and contract suites use it. Through the C ABI a driver is configured
    // entirely by connection settings, exactly like a real one.

    /// Replace the endpoint's nodes. Addresses are the node paths.
    void setNodes(std::vector<MockNode> nodes);
    void setBehaviour(MockBehaviour behaviour);

    /// Advance the simulated endpoint by one tick: apply every node's
    /// increment and publish to the subscriber. Returns how many values were
    /// delivered.
    ///
    /// Driven explicitly rather than by a timer, so a test asserting "exactly
    /// 200 samples with no gaps" gets exactly 200 samples and does not depend
    /// on wall-clock scheduling.
    std::size_t tick();

    /// Force a quality for one node, to test that bad readings are archived
    /// and hidden from trends rather than dropped.
    void setQuality(std::string_view path, StatusCode quality);

    [[nodiscard]] int connectAttempts() const noexcept;

    /// The nodes a test can expect on a freshly constructed mock.
    [[nodiscard]] static std::vector<MockNode> defaultNodes();

    /// Writing anything to this address ticks the endpoint. Named here so the
    /// contract suite does not hard-code the string.
    static constexpr std::string_view kTickNode = "/Control/Tick";

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::drivers

#endif  // OTGATE_DRIVERS_MOCK_DRIVER_HPP
