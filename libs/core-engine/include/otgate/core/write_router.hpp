// Northbound write -> the device that owns the tag.
//
// This is the path the whole product exists for. SAP writes a setpoint to one
// OPC UA endpoint; it has to arrive at a holding register on a Modbus device
// behind a particular Connector, and SAP has to be told whether it got there.
//
// TWO THINGS THIS DELIBERATELY DOES NOT DO.
//
// It does not broadcast. An earlier version of the Connector's write handling
// sent each write to every datasource and let the drivers sort out which
// address was theirs. That works right up until one driver is slightly too
// permissive about an address it does not own, and then a setpoint lands on the
// wrong device. In a plant that is not a bug report, it is an incident. So
// ownership is resolved from the model - every SourceItem has exactly one
// owning Connector - and a write goes to that Connector or to nobody.
//
// It does not return early. A write reports the device's answer, not the fact
// that a message was sent. An ERP that is told "written" when the value is
// sitting in a queue will happily report a batch as started before the line has
// taken the setpoint. So the call blocks until the owning Connector answers or
// the deadline passes, and a timeout is reported as a timeout - never as
// success, and never as a generic failure that hides whether the device might
// still apply it.

#ifndef OTGATE_CORE_WRITE_ROUTER_HPP
#define OTGATE_CORE_WRITE_ROUTER_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/variant.hpp"

namespace otgate::core {

struct WriteTarget {
    ObjectId objectId;
    Variant value;
};

/// Sends a write to one Connector and returns its per-item statuses.
///
/// Supplied by the owner rather than called directly, so the router can be
/// tested without a socket: the routing decision is the part that must be
/// right, and it has nothing to do with the transport.
using WriteDispatch = std::function<Result<std::vector<Status>>(
    ObjectId connectorId, std::span<const WriteTarget> items,
    std::chrono::milliseconds timeout)>;

class WriteRouter {
public:
    explicit WriteRouter(WriteDispatch dispatch) : dispatch_(std::move(dispatch)) {}

    /// Record which Connector owns an item. Called when a configuration is
    /// applied, never per write.
    void setOwner(ObjectId itemId, ObjectId connectorId);

    void forget(ObjectId itemId);
    void forgetConnector(ObjectId connectorId);
    void clear();

    [[nodiscard]] std::size_t knownItems() const noexcept { return owners_.size(); }

    /// Which Connector owns an item, if any.
    [[nodiscard]] std::optional<ObjectId> ownerOf(ObjectId itemId) const;

    /// Write a set of items, returning one status per item in request order.
    ///
    /// Items are grouped by owning Connector so that a write spanning three
    /// devices behind one Connector is one round trip, not three - but the
    /// result is always re-ordered back to match the request, because a caller
    /// that wrote four setpoints needs to know which of ITS four failed.
    ///
    /// An item with no known owner gets BadNodeIdUnknown and does not prevent
    /// the others from being written. Refusing the whole request because one id
    /// was stale would make a 500-tag write fail on a single renamed tag.
    [[nodiscard]] std::vector<Status> write(
        std::span<const WriteTarget> items,
        std::chrono::milliseconds timeout = std::chrono::seconds{10});

private:
    WriteDispatch dispatch_;
    std::unordered_map<ObjectId, ObjectId> owners_;
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_WRITE_ROUTER_HPP
