#include "otgate/drivers/scan_plan.hpp"

#include <algorithm>
#include <cstddef>
#include <tuple>

namespace otgate::drivers::modbus {
namespace {

/// An address plus where it came from, so the plan can report membership by
/// index after sorting.
struct Indexed {
    Address address;
    std::size_t index;
};

}  // namespace

std::vector<ScanBlock> planScan(std::span<const Address> addresses,
                                const ScanPlanOptions& options) {
    if (addresses.empty()) {
        return {};
    }

    // Clamp to the protocol limits. A caller asking for 500 registers per block
    // gets 125 rather than a device exception at scan time - the limit is a
    // property of Modbus, not of the configuration, so it is enforced here
    // instead of being validated somewhere the operator has to notice.
    const std::uint16_t registerCap =
        std::min(options.maxBlockRegisters, kMaxRegistersPerRead);
    const std::uint16_t bitCap = std::min(options.maxBlockBits, kMaxBitsPerRead);

    std::vector<Indexed> sorted;
    sorted.reserve(addresses.size());
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        sorted.push_back(Indexed{addresses[i], i});
    }

    // Sort by address space first, then by offset. Sorting by offset within a
    // space is what makes a single forward pass sufficient; sorting by space
    // first is what stops a block ever spanning two of them.
    std::sort(sorted.begin(), sorted.end(), [](const Indexed& a, const Indexed& b) {
        return std::tie(a.address.unit, a.address.block, a.address.offset) <
               std::tie(b.address.unit, b.address.block, b.address.offset);
    });

    std::vector<ScanBlock> blocks;

    for (const auto& entry : sorted) {
        const Address& address = entry.address;
        const bool isBits = blockIsBits(address.block);
        const std::uint16_t cap = isBits ? bitCap : registerCap;

        // A single address wider than the cap cannot be read at all. That is a
        // configuration error rather than a planning one - a 250-byte string
        // needs 125 registers and fits exactly, anything beyond cannot - and it
        // is caught by parseAddress's length limit. Clamping here would produce
        // a short read that decodes as a truncated value, so the block is
        // emitted at its true size and the read fails loudly at the device.
        const std::uint16_t needed = address.registerCount();

        const bool canExtend = [&]() {
            if (blocks.empty()) {
                return false;
            }
            const ScanBlock& last = blocks.back();
            if (last.unit != address.unit || last.block != address.block) {
                return false;
            }
            // Already covered, or overlapping: an int32 and its low word share
            // registers, and both are legitimate tags.
            const std::uint32_t lastEnd =
                static_cast<std::uint32_t>(last.start) + last.count;
            if (address.offset < lastEnd) {
                const std::uint32_t wouldEnd = address.endOffset();
                return wouldEnd <= static_cast<std::uint32_t>(last.start) + cap;
            }
            // A gap, which is worth crossing only up to the threshold.
            const std::uint32_t gap = address.offset - lastEnd;
            if (gap > options.maxGap) {
                return false;
            }
            const std::uint32_t wouldEnd = address.endOffset();
            return wouldEnd - last.start <= cap;
        }();

        if (canExtend) {
            ScanBlock& last = blocks.back();
            const auto wouldEnd = static_cast<std::uint16_t>(address.endOffset());
            last.count = static_cast<std::uint16_t>(
                std::max<std::uint32_t>(last.count, wouldEnd - last.start));
            last.members.push_back(entry.index);
            continue;
        }

        ScanBlock fresh;
        fresh.unit = address.unit;
        fresh.block = address.block;
        fresh.start = address.offset;
        fresh.count = needed;
        fresh.members.push_back(entry.index);
        blocks.push_back(std::move(fresh));
    }

    return blocks;
}

}  // namespace otgate::drivers::modbus
