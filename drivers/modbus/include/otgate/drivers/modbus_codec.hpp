// Registers <-> Variant.
//
// This is the file where a mistake is invisible. Every other error in a Modbus
// driver announces itself: a wrong unit id gets an exception response, a wrong
// offset reads zeros or faults, a closed socket fails to connect. A wrong word
// order returns a number.
//
// So the rules here are:
//
//   1. The byte layout is written out explicitly per order, not derived from a
//      clever swap, because a clever swap is exactly as readable as it is
//      wrong.
//   2. The unit tests assert EXACT BYTE PATTERNS from a known float, not a
//      round-trip through encode/decode. A round-trip proves the two functions
//      agree with each other, which they would also do if both were wrong.
//   3. Decoding never invents a value. A short register run is an error, not a
//      zero-padded guess, because a zero-padded guess is a plausible reading of
//      a register that was never on the wire.
//
// Registers arrive from libmodbus as uint16_t in HOST order - it has already
// undone the network byte order of each individual register. So "byte order
// within a register" below means the order of the two bytes as the device laid
// them out, which is what the A/B/C/D naming describes.

#ifndef OTGATE_DRIVERS_MODBUS_CODEC_HPP
#define OTGATE_DRIVERS_MODBUS_CODEC_HPP

#include <cstdint>
#include <span>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/drivers/modbus_address.hpp"
#include "otgate/model/variant.hpp"

namespace otgate::drivers::modbus {

/// Decode the registers covering @p address into a Variant of its declared
/// type.
///
/// @p registers must hold exactly `address.registerCount()` entries, in
/// ascending address order. Fewer is an error rather than a padded value: see
/// rule 3 above.
///
/// The returned Variant carries the address's declared DataType, so a register
/// holding 0 reads as `Int16(0)` rather than as an untyped zero - which matters
/// because step 5's deadband treats a type change as always-archive, and an
/// inconsistent type would make every sample look like a type change.
[[nodiscard]] Result<Variant> decodeRegisters(const Address& address,
                                              std::span<const std::uint16_t> registers);

/// Decode a single bit from a coil or discrete input.
[[nodiscard]] Result<Variant> decodeBit(const Address& address, bool value);

/// Encode @p value into the registers for @p address.
///
/// Returns exactly `address.registerCount()` registers. A value that does not
/// fit the declared type is REFUSED rather than truncated: writing 70000 to a
/// uint16 register as 4464 is a silent setpoint error, and the contract suite's
/// `writeOfWrongTypeIsRefused` exists to pin this down.
[[nodiscard]] Result<std::vector<std::uint16_t>> encodeRegisters(const Address& address,
                                                                 const Variant& value);

/// Encode a value destined for a coil.
[[nodiscard]] Result<bool> encodeBit(const Address& address, const Variant& value);

}  // namespace otgate::drivers::modbus

#endif  // OTGATE_DRIVERS_MODBUS_CODEC_HPP
