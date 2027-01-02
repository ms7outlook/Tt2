// The scan planner.
//
// Modbus has no subscriptions. A driver that wants to report changes has to
// poll, and HOW it polls is the difference between a usable driver and one
// nobody can deploy.
//
// The naive version reads each tag with its own request. A panel with 100
// consecutive holding registers then costs 100 round trips. On TCP with a 5 ms
// RTT that is half a second per scan; on RTU at 9600 baud it is closer to eight
// seconds, and the device is saturated doing nothing useful. The same 100
// registers fetched as one FC03 request is a single round trip.
//
// So the planner groups the subscribed addresses into the smallest set of
// requests that covers them, and that is the whole reason the Modbus driver
// declares `subscribe` rather than leaving the Connector to poll it through
// read(): only the driver sees the entire tag set at once, and coalescing is
// impossible without that view.
//
// Three things bound a block:
//
//   1. The protocol. One response carries at most 125 holding/input registers
//      or 2000 coils - a hard limit from the 253-byte PDU, not a tuning knob.
//   2. The gap. Reading across a hole wastes bytes but saves a round trip, so
//      merging is worth it up to a point. The threshold is configurable
//      because the right answer differs by an order of magnitude between TCP
//      and 9600-baud RTU.
//   3. The address space. Coils, discrete inputs, holding registers and input
//      registers are different storage reached by different function codes, and
//      so is each unit id. A block never spans two of them.

#ifndef OTGATE_DRIVERS_MODBUS_SCAN_PLAN_HPP
#define OTGATE_DRIVERS_MODBUS_SCAN_PLAN_HPP

#include <cstdint>
#include <span>
#include <vector>

#include "otgate/drivers/modbus_address.hpp"

namespace otgate::drivers::modbus {

/// Hard protocol limits. A Modbus response PDU is 253 bytes, which leaves room
/// for 125 16-bit registers or 2000 packed bits. Exceeding either is not a
/// performance question - the device returns an illegal-data-address exception.
inline constexpr std::uint16_t kMaxRegistersPerRead = 125;
inline constexpr std::uint16_t kMaxBitsPerRead = 2000;

/// Write limits differ from read limits, because the request carries the data.
inline constexpr std::uint16_t kMaxRegistersPerWrite = 123;
inline constexpr std::uint16_t kMaxBitsPerWrite = 1968;

struct ScanPlanOptions {
    /// How many unrequested registers may sit inside one block.
    ///
    /// Zero merges only strictly adjacent addresses. The default of 8 is chosen
    /// for TCP: eight wasted registers cost 16 bytes on a link that charges
    /// ~60 bytes of header per request, so the merge pays for itself well
    /// before it stops. An RTU line at 9600 baud wants this higher, which is
    /// why it is a setting.
    std::uint16_t maxGap{8};

    /// Cap on a single block, below the protocol limit, for a device that
    /// cannot honour the full 125. Some PLCs and most cheap gateways fault
    /// above 100 despite the specification; clamped to the protocol limit.
    std::uint16_t maxBlockRegisters{kMaxRegistersPerRead};
    std::uint16_t maxBlockBits{kMaxBitsPerRead};
};

/// One request, and which of the requested addresses it covers.
struct ScanBlock {
    std::uint8_t unit{1};
    Block block{Block::Holding};
    std::uint16_t start{0};
    std::uint16_t count{0};  ///< registers, or bits for a bit block

    /// Indices into the address vector the plan was built from, so a reply can
    /// be decoded back onto the right tags without a second lookup. Kept in
    /// ascending offset order.
    std::vector<std::size_t> members;

    /// Where @p address starts within this block's reply.
    [[nodiscard]] std::uint16_t offsetWithin(const Address& address) const noexcept {
        return static_cast<std::uint16_t>(address.offset - start);
    }
};

/// Group @p addresses into the fewest requests that cover them.
///
/// Addresses may be in any order and may overlap - two tags can legitimately
/// read the same register, for instance an int32 and its low word. The result
/// is ordered by (unit, block, start) so a scan walks the device predictably
/// rather than jumping around its address space.
[[nodiscard]] std::vector<ScanBlock> planScan(std::span<const Address> addresses,
                                              const ScanPlanOptions& options = {});

}  // namespace otgate::drivers::modbus

#endif  // OTGATE_DRIVERS_MODBUS_SCAN_PLAN_HPP
