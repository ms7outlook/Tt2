// The Modbus address grammar.
//
// Modbus has no self-description. A register is sixteen bits with no name, no
// type and no unit, and nothing on the wire says what it means. So the address
// string has to carry everything the driver needs, because there is nowhere
// else for it to come from:
//
//     unit:<id>/<block>:<offset>[:<type>[:<order>]]
//
//     unit:1/holding:0:int16          one register, signed
//     unit:1/holding:100:float32:cdab two registers, word-swapped
//     unit:3/coil:17                  one bit
//     unit:1/input:40:uint32          two registers, big-endian
//     unit:1/holding:200:string:20    twenty bytes of text
//
// THE WORD ORDER IS WHY THIS FILE IS CAREFUL.
//
// A 32-bit value spans two registers, and there is no standard for which half
// comes first. All four permutations exist in the field, often within one
// plant. Read a float with the wrong order and you do not get an error - you
// get a plausible number. 3.14 read as `badc` is 2.19e-38; read as `cdab` it is
// 1.14e12. Neither looks like a failure, both poison a trend, and the archive
// is then quietly wrong in a way no downstream validation can detect.
//
// So the order is part of the address, it is explicit, and the unit tests
// assert exact byte patterns rather than round-tripping through our own
// encoder - which would agree with itself while being wrong.
//
// THE CLASSIC 4xxxxx FORM is accepted too, because every plant engineer has it
// in their documentation and refusing it would mean hand-translating decades of
// tag lists:
//
//     40001 -> unit:1/holding:0:int16     (4xxxx = holding, 1-based)
//     30010 -> unit:1/input:9:int16       (3xxxx = input register)
//     10005 -> unit:1/discrete:4          (1xxxx = discrete input)
//     00012 -> unit:1/coil:11             (0xxxx = coil)
//
// It is accepted on input and REWRITTEN to the canonical form, so what the
// model stores is never ambiguous. The off-by-one lives in exactly one
// function, here, rather than in every engineer's head.

#ifndef OTGATE_DRIVERS_MODBUS_ADDRESS_HPP
#define OTGATE_DRIVERS_MODBUS_ADDRESS_HPP

#include <cstdint>
#include <string>
#include <string_view>

#include "otgate/common/status.hpp"
#include "otgate/model/datatype.hpp"

namespace otgate::drivers::modbus {

/// Which of Modbus's four address spaces. They are genuinely separate: holding
/// register 0 and input register 0 are different storage reached by different
/// function codes, and a device may implement one and not the other.
enum class Block : std::uint8_t {
    Coil,      ///< read/write bit      (FC01 read, FC05/15 write)
    Discrete,  ///< read-only bit       (FC02)
    Holding,   ///< read/write register (FC03 read, FC06/16 write)
    Input,     ///< read-only register  (FC04)
};

[[nodiscard]] std::string_view blockName(Block block) noexcept;
[[nodiscard]] bool blockIsBits(Block block) noexcept;
[[nodiscard]] bool blockIsWritable(Block block) noexcept;

/// How the bytes of a multi-register value are ordered.
///
/// Named by where the most significant byte goes, reading the registers in
/// ascending address order. `abcd` is "big-endian throughout", which the Modbus
/// specification implies for a single register and says nothing about across
/// two.
enum class WordOrder : std::uint8_t {
    ABCD,  ///< big-endian words, big-endian bytes - the common default
    BADC,  ///< big-endian words, bytes swapped within each word
    CDAB,  ///< words swapped, bytes big-endian within each - very common
    DCBA,  ///< fully little-endian
};

[[nodiscard]] std::string_view wordOrderName(WordOrder order) noexcept;

/// What a register (or pair, or run) holds.
///
/// This is the driver's own notion, not `DataType`: `Bit` and `String` need a
/// width and a block kind that `DataType` does not carry. `dataTypeOf` maps it
/// to the model's type.
enum class ValueType : std::uint8_t {
    Bit,      ///< a coil or discrete input
    Int16,    ///< 1 register, signed
    UInt16,   ///< 1 register, unsigned
    Int32,    ///< 2 registers, signed
    UInt32,   ///< 2 registers, unsigned
    Int64,    ///< 4 registers, signed
    UInt64,   ///< 4 registers, unsigned
    Float32,  ///< 2 registers, IEEE 754 single
    Float64,  ///< 4 registers, IEEE 754 double
    String,   ///< `length` bytes, two per register
};

[[nodiscard]] std::string_view valueTypeName(ValueType type) noexcept;
[[nodiscard]] DataType dataTypeOf(ValueType type) noexcept;

/// How many registers (or bits, for Bit) a value of this type occupies.
[[nodiscard]] std::uint16_t registerCountOf(ValueType type,
                                            std::uint16_t stringLength) noexcept;

/// One parsed address.
struct Address {
    std::uint8_t unit{1};        ///< Modbus unit/slave id, 1-247 (0 = broadcast)
    Block block{Block::Holding};
    std::uint16_t offset{0};     ///< ZERO-BASED, always, whatever was parsed
    ValueType type{ValueType::Int16};
    WordOrder order{WordOrder::ABCD};
    std::uint16_t length{0};     ///< bytes, for String only

    /// How many registers or bits this occupies, starting at `offset`.
    [[nodiscard]] std::uint16_t registerCount() const noexcept {
        return registerCountOf(type, length);
    }

    /// One past the last register this touches. Used by the scan planner to
    /// decide whether two addresses are adjacent.
    [[nodiscard]] std::uint32_t endOffset() const noexcept {
        return static_cast<std::uint32_t>(offset) + registerCount();
    }

    /// The canonical spelling. Round-trips through `parseAddress` exactly, which
    /// is what lets a classic `40001` be normalised on the way into the model
    /// and compared by string thereafter.
    [[nodiscard]] std::string toString() const;

    friend bool operator==(const Address&, const Address&) = default;
};

/// Parse either form.
///
/// Returns BadConfigurationError naming what was wrong rather than a generic
/// failure: "unit 300 is out of range 0-247" is actionable at 2am and
/// "bad address" is not. An address that parses but cannot be served by the
/// device is not this function's problem - it fails at read time with the
/// device's own exception code.
[[nodiscard]] Result<Address> parseAddress(std::string_view text);

/// Parse ONLY the classic 4xxxxx/3xxxxx/1xxxxx/0xxxxx form.
///
/// Exposed on its own because step 11's discovery generates addresses from
/// device profiles and needs to translate a vendor's documented register list
/// without going through the canonical spelling first.
[[nodiscard]] Result<Address> parseClassicAddress(std::string_view text,
                                                  std::uint8_t unit);

}  // namespace otgate::drivers::modbus

#endif  // OTGATE_DRIVERS_MODBUS_ADDRESS_HPP
