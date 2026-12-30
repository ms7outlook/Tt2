// The driver contract.
//
// One set of executable assertions every driver must satisfy, in the same shape
// as the store contract - which caught a real divergence between the two
// repository backends on its first run, and is the reason this exists before
// the SPI freezes rather than after.
//
// It runs against:
//   - MockDriver linked directly, and
//   - the same driver dlopen'd through DriverRegistry, so the C shim and the
//     registry's decoder are exercised against each other.
//
// Those two runs are the point. A contract that only ever ran against a linked
// driver would pass with a completely broken ABI layer, and a driver author's
// first real module would be the thing that discovered it.
//
// A real driver gets its own translation unit calling these same functions with
// its own Harness, so the inventory is continuously enforced rather than
// documented once and forgotten.

#ifndef OTGATE_TESTS_DRIVER_CONTRACT_HPP
#define OTGATE_TESTS_DRIVER_CONTRACT_HPP

#include <functional>
#include <string>
#include <vector>

#include "otgate/driver/driver.hpp"

namespace otgate::test::contract {

/// What the contract needs from a driver's test environment beyond IDriver
/// itself.
///
/// `advance` is the interesting one: a driver cannot be tested for
/// subscription delivery without some way to make the endpoint produce a value.
/// For the mock that is a tick; for the OPC UA driver it will be writing to the
/// simulator; for Modbus, poking a register with a second client. Making it the
/// harness's job is what lets one suite cover all of them.
struct DriverHarness {
    explicit DriverHarness(driver::IDriver& target) : driver(target) {}

    driver::IDriver& driver;

    /// A connection config that reaches this harness's endpoint.
    std::function<driver::ConnectionConfig()> config;

    /// Make the endpoint produce new values. Called while connected.
    std::function<void()> advance;

    /// A node that exists and can be written, and a value valid for it.
    std::function<driver::NodeRef()> writableNode;
    std::function<Variant()> writableValue;

    /// A node that exists but must refuse a write. Optional - a protocol where
    /// everything is writable returns an empty address and the check is
    /// skipped rather than faked.
    std::function<driver::NodeRef()> readOnlyNode;

    /// The root to browse from.
    std::function<driver::NodeRef()> browseRoot;
};

// ---------------------------------------------------------------------------
// Identity and lifecycle
// ---------------------------------------------------------------------------

/// info() is stable, non-empty, and reports at least one way to get data.
void infoIsWellFormed(DriverHarness& harness);

/// Fresh drivers start Disconnected; connect reaches Connected; disconnect
/// returns to Disconnected.
void connectReachesConnected(DriverHarness& harness);

/// Both are idempotent. A Connector retries, and a second connect must not
/// fault a working session or leak the first one.
void connectAndDisconnectAreIdempotent(DriverHarness& harness);

/// Every operation refuses before connect, with a Bad status rather than a
/// crash, an empty success, or an exception.
void operationsRefuseBeforeConnect(DriverHarness& harness);

/// Reconnect after disconnect works - the path a Connector takes after every
/// network blip.
void reconnectWorks(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Capability honesty
// ---------------------------------------------------------------------------

/// What info() declares is what the driver actually does. A driver claiming
/// `subscribe` must deliver values; one not claiming `write` must refuse with
/// BadNotSupported rather than silently dropping a setpoint.
///
/// This is the single most important function in the suite. Everything above
/// the driver layer routes work by capability, so a driver that lies here
/// causes a silent failure - a write that reports success and never reaches the
/// device - rather than a visible one.
void declaredCapabilitiesMatchBehaviour(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Browse
// ---------------------------------------------------------------------------

/// Browsing returns entries whose addresses are usable for read and subscribe.
void browseReturnsUsableNodes(DriverHarness& harness);

/// Paging terminates, pages do not overlap, and the cursor is opaque: the
/// caller only ever passes back what it was given.
void browsePagingTerminates(DriverHarness& harness);

/// A full recursive walk visits every node once and terminates. A protocol
/// whose address space contains a cycle (UA references do) must not make a
/// browser loop forever.
void recursiveBrowseTerminates(DriverHarness& harness);

/// A malformed or stale cursor is refused, not treated as "start from the
/// beginning" - which would make a paging loop silently restart and never end.
void malformedBrowseCursorIsRefused(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Read
// ---------------------------------------------------------------------------

/// One VQT per node, in request order. Checked explicitly because a driver that
/// omits a failed node shifts every later value onto the wrong tag - data
/// corruption that no amount of downstream validation can detect.
void readReturnsOneValuePerNodeInOrder(DriverHarness& harness);

/// An unknown node yields a Bad VQT in its slot, not a failed call: one bad
/// address in a batch of 500 must not cost the other 499.
void readOfUnknownNodeIsBadQualityNotFailure(DriverHarness& harness);

/// Reading nothing succeeds with nothing. The Connector calls read() with
/// whatever the operator configured, which can be an empty set.
void readOfNothingSucceeds(DriverHarness& harness);

/// Values carry a source timestamp and a quality that is actually set.
void readValuesCarryQualityAndTime(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Write
// ---------------------------------------------------------------------------

/// A written value is observable by a subsequent read. The whole point of the
/// product's northbound write path.
void writeRoundTrips(DriverHarness& harness);

/// One status per request, in order, with partial failure preserved. A batch of
/// four setpoints where one register is read-only must say *which* one.
void writeReportsPerRequestStatus(DriverHarness& harness);

/// A type mismatch is refused rather than coerced. Writing a string to a float
/// register must fail here, because it fails at the device.
void writeOfWrongTypeIsRefused(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Subscribe
// ---------------------------------------------------------------------------

/// A subscription delivers VQT when the endpoint produces values.
void subscribeDeliversValues(DriverHarness& harness);

/// Subscribing again replaces the previous node set rather than unioning it - a
/// driver that accumulated would keep polling tags the operator deleted.
void resubscribeReplacesTheNodeSet(DriverHarness& harness);

/// After unsubscribeAll, nothing more is delivered. A callback firing into a
/// destroyed Connector worker is a use-after-free, so this one is not a nicety.
void unsubscribeStopsDelivery(DriverHarness& harness);

/// Disconnecting while subscribed is clean, and delivers nothing afterwards.
void disconnectWhileSubscribedIsClean(DriverHarness& harness);

// ---------------------------------------------------------------------------
// Failure behaviour
// ---------------------------------------------------------------------------

/// Failures arrive as Status. A driver that throws across the C boundary is
/// undefined behaviour; one that throws in-process still kills a Connector
/// worker thread, taking 40 other devices with it.
void failuresAreReportedNotThrown(DriverHarness& harness);

/// service() is safe to call in every state, and does not throw.
///
/// The host calls it unconditionally on every worker iteration, including
/// before the first connect and after a disconnect, so a driver that only
/// tolerates it while connected would crash a Connector on startup.
void serviceIsSafeInEveryState(DriverHarness& harness);

/// The list every suite runs, so adding a contract function cannot be
/// forgotten in one of the places it should run.
struct NamedCheck {
    std::string_view name;
    void (*run)(DriverHarness&);
};

[[nodiscard]] std::vector<NamedCheck> allChecks();

}  // namespace otgate::test::contract

#endif  // OTGATE_TESTS_DRIVER_CONTRACT_HPP
