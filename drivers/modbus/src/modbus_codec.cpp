#include "otgate/drivers/modbus_codec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace otgate::drivers::modbus {
namespace {

/// The two independent transforms that make up a word order.
///
/// Naming the bytes of a 32-bit value A B C D from most significant, and
/// writing R0 for the register at the lower address:
///
///   abcd  R0=AB R1=CD   no swap, no reverse   (big-endian throughout)
///   badc  R0=BA R1=DC   swap,    no reverse   (bytes swapped in each register)
///   cdab  R0=CD R1=AB   no swap, reverse      (registers in reverse order)
///   dcba  R0=DC R1=BA   swap,    reverse      (fully little-endian)
///
/// So the four orders are two booleans, not four hand-written layouts. That is
/// stated as a decomposition rather than discovered as a trick, and the unit
/// tests assert the byte patterns above LITERALLY - from a known float, against
/// hand-computed registers - so the decomposition is proven rather than
/// believed. A round-trip through encode and decode would prove only that these
/// two functions agree with each other.
struct OrderTransform {
    bool swapBytesInRegister;
    bool reverseRegisterOrder;
};

[[nodiscard]] constexpr OrderTransform transformOf(WordOrder order) noexcept {
    switch (order) {
        case WordOrder::ABCD: return {false, false};
        case WordOrder::BADC: return {true, false};
        case WordOrder::CDAB: return {false, true};
        case WordOrder::DCBA: return {true, true};
    }
    return {false, false};
}

/// Registers -> the value's bytes in big-endian order, undoing the order.
[[nodiscard]] std::vector<std::uint8_t> toBigEndianBytes(
    std::span<const std::uint16_t> registers, WordOrder order) {
    const auto transform = transformOf(order);

    std::vector<std::uint16_t> words{registers.begin(), registers.end()};
    if (transform.reverseRegisterOrder) {
        std::reverse(words.begin(), words.end());
    }

    std::vector<std::uint8_t> bytes;
    bytes.reserve(words.size() * 2);
    for (const std::uint16_t word : words) {
        const auto high = static_cast<std::uint8_t>((word >> 8) & 0xFFU);
        const auto low = static_cast<std::uint8_t>(word & 0xFFU);
        if (transform.swapBytesInRegister) {
            bytes.push_back(low);
            bytes.push_back(high);
        } else {
            bytes.push_back(high);
            bytes.push_back(low);
        }
    }
    return bytes;
}

/// The value's bytes in big-endian order -> registers, applying the order.
[[nodiscard]] std::vector<std::uint16_t> fromBigEndianBytes(
    std::span<const std::uint8_t> bytes, WordOrder order) {
    const auto transform = transformOf(order);

    std::vector<std::uint16_t> words;
    words.reserve(bytes.size() / 2);
    for (std::size_t i = 0; i + 1 < bytes.size(); i += 2) {
        const std::uint8_t first = transform.swapBytesInRegister ? bytes[i + 1] : bytes[i];
        const std::uint8_t second =
            transform.swapBytesInRegister ? bytes[i] : bytes[i + 1];
        words.push_back(static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(first) << 8) | second));
    }
    if (transform.reverseRegisterOrder) {
        std::reverse(words.begin(), words.end());
    }
    return words;
}

/// Assemble an unsigned integer from big-endian bytes.
[[nodiscard]] std::uint64_t assemble(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t value = 0;
    for (const std::uint8_t byte : bytes) {
        value = (value << 8) | byte;
    }
    return value;
}

/// Split an unsigned integer into @p width big-endian bytes.
[[nodiscard]] std::vector<std::uint8_t> disassemble(std::uint64_t value,
                                                    std::size_t width) {
    std::vector<std::uint8_t> bytes(width, 0);
    for (std::size_t i = 0; i < width; ++i) {
        bytes[width - 1 - i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
    return bytes;
}

[[nodiscard]] Status wrongCount(const Address& address, std::size_t got) {
    return Status{StatusCode::BadInternalError,
                  "modbus: decoding " + std::string{valueTypeName(address.type)} +
                      " at " + address.toString() + " needs " +
                      std::to_string(address.registerCount()) + " register(s), got " +
                      std::to_string(got)};
}

/// Reject a value the declared type cannot hold.
///
/// Truncation is never the right answer for a setpoint. Writing 70000 into a
/// uint16 register as 4464 is a silent error with physical consequences, so it
/// fails here with the number named.
[[nodiscard]] Status outOfRange(const Address& address, const std::string& shown) {
    return Status{StatusCode::BadOutOfRange,
                  "modbus: " + shown + " does not fit a " +
                      std::string{valueTypeName(address.type)} + " at " +
                      address.toString()};
}

}  // namespace

// ---------------------------------------------------------------------------

Result<Variant> decodeBit(const Address& address, bool value) {
    if (address.type != ValueType::Bit) {
        return Status{StatusCode::BadInternalError,
                      "modbus: decodeBit called for a register type at " +
                          address.toString()};
    }
    return Variant::fromBool(value);
}

Result<Variant> decodeRegisters(const Address& address,
                                std::span<const std::uint16_t> registers) {
    if (address.type == ValueType::Bit) {
        return Status{StatusCode::BadInternalError,
                      "modbus: decodeRegisters called for a bit at " +
                          address.toString()};
    }
    if (registers.size() != address.registerCount()) {
        return wrongCount(address, registers.size());
    }

    if (address.type == ValueType::String) {
        // Text is laid out two characters per register, first character in the
        // high byte. The word order is not applied: it describes numeric
        // layout, and a device that reverses its text does so within the
        // register, which is a different (and far rarer) problem than a
        // byte-swapped float.
        std::string text;
        text.reserve(address.length);
        for (const std::uint16_t word : registers) {
            text.push_back(static_cast<char>((word >> 8) & 0xFFU));
            text.push_back(static_cast<char>(word & 0xFFU));
        }
        text.resize(address.length);
        // Trailing NULs are padding, not content: a 20-byte field holding
        // "BATCH-7" is that string, and keeping the NULs would make it compare
        // unequal to itself everywhere above.
        if (const auto nul = text.find('\0'); nul != std::string::npos) {
            text.resize(nul);
        }
        return Variant::fromString(std::move(text));
    }

    const auto bytes = toBigEndianBytes(registers, address.order);
    const std::uint64_t raw = assemble(bytes);

    switch (address.type) {
        case ValueType::Int16:
            return Variant::fromInt16(static_cast<std::int16_t>(
                static_cast<std::uint16_t>(raw)));
        case ValueType::UInt16:
            return Variant::fromUInt16(static_cast<std::uint16_t>(raw));
        case ValueType::Int32:
            return Variant::fromInt32(static_cast<std::int32_t>(
                static_cast<std::uint32_t>(raw)));
        case ValueType::UInt32:
            return Variant::fromUInt32(static_cast<std::uint32_t>(raw));
        case ValueType::Int64:
            return Variant::fromInt64(static_cast<std::int64_t>(raw));
        case ValueType::UInt64:
            return Variant::fromUInt64(raw);
        case ValueType::Float32: {
            // memcpy, not a reinterpret_cast: type-punning through a pointer is
            // undefined behaviour and UBSan is part of this project's gate.
            const auto bits = static_cast<std::uint32_t>(raw);
            float value = 0.0F;
            std::memcpy(&value, &bits, sizeof(value));
            return Variant::fromFloat(value);
        }
        case ValueType::Float64: {
            double value = 0.0;
            std::memcpy(&value, &raw, sizeof(value));
            return Variant::fromDouble(value);
        }
        case ValueType::Bit:
        case ValueType::String:
            break;
    }
    return Status{StatusCode::BadInternalError,
                  "modbus: unhandled type decoding " + address.toString()};
}

// ---------------------------------------------------------------------------

Result<bool> encodeBit(const Address& address, const Variant& value) {
    if (address.type != ValueType::Bit) {
        return Status{StatusCode::BadInternalError,
                      "modbus: encodeBit called for a register type at " +
                          address.toString()};
    }
    // The DECLARED type is checked first, deliberately. Variant::asBool()
    // coerces any non-zero number to true - reasonable for reading a register
    // used as a flag, wrong for writing a coil, because it would turn a
    // mistyped setpoint of 2 into a coil command. A unit test caught this file
    // doing exactly that.
    if (value.type() == DataType::Boolean) {
        if (const auto flag = value.asBool(); flag) {
            return *flag;
        }
    }
    // A numeric 0/1 is accepted because a northbound client writing to a coil
    // through OPC UA may well send an integer, and refusing it would make a
    // correct intent fail. Anything else is refused rather than coerced.
    if (const auto number = value.asInt64(); number) {
        if (*number == 0 || *number == 1) {
            return *number == 1;
        }
        return Status{StatusCode::BadOutOfRange,
                      "modbus: a coil takes 0 or 1, got " + std::to_string(*number) +
                          " at " + address.toString()};
    }
    return Status{StatusCode::BadTypeMismatch,
                  "modbus: cannot write a " + std::string{dataTypeName(value.type())} +
                      " to the coil at " + address.toString()};
}

Result<std::vector<std::uint16_t>> encodeRegisters(const Address& address,
                                                   const Variant& value) {
    if (address.type == ValueType::Bit) {
        return Status{StatusCode::BadInternalError,
                      "modbus: encodeRegisters called for a bit at " +
                          address.toString()};
    }

    if (address.type == ValueType::String) {
        const auto text = value.asString();
        if (!text) {
            return Status{StatusCode::BadTypeMismatch,
                          "modbus: cannot write a " +
                              std::string{dataTypeName(value.type())} +
                              " to the string field at " + address.toString()};
        }
        if (text->size() > address.length) {
            return Status{StatusCode::BadOutOfRange,
                          "modbus: '" + *text + "' is " +
                              std::to_string(text->size()) + " bytes and the field at " +
                              address.toString() + " holds " +
                              std::to_string(address.length)};
        }
        // NUL-padded to the full field width. Writing only the characters
        // supplied would leave the tail of a previous, longer value in place -
        // so "BATCH-7" over "BATCH-1234" would read back as "BATCH-734".
        std::vector<std::uint16_t> registers(address.registerCount(), 0);
        for (std::size_t i = 0; i < text->size(); ++i) {
            const auto byte = static_cast<std::uint8_t>((*text)[i]);
            if (i % 2 == 0) {
                // static_cast<unsigned>, not uint16_t: a uint16_t promotes to
                // int before the shift, and the signed-to-unsigned conversion
                // in the following | is a -Wsign-conversion error under clang.
                registers[i / 2] = static_cast<std::uint16_t>(
                    (registers[i / 2] & 0x00FFU) |
                    (static_cast<unsigned>(byte) << 8U));
            } else {
                registers[i / 2] =
                    static_cast<std::uint16_t>((registers[i / 2] & 0xFF00U) | byte);
            }
        }
        return registers;
    }

    // Floats first: a double that happens to be integral must still be written
    // as a float, and asInt64 would accept it.
    if (address.type == ValueType::Float32 || address.type == ValueType::Float64) {
        const auto number = value.asDouble();
        if (!number) {
            return Status{StatusCode::BadTypeMismatch,
                          "modbus: cannot write a " +
                              std::string{dataTypeName(value.type())} + " to the " +
                              std::string{valueTypeName(address.type)} + " at " +
                              address.toString()};
        }
        if (address.type == ValueType::Float32) {
            // A double outside float range becomes inf when narrowed, which
            // would reach the device as a valid-looking IEEE infinity.
            if (std::isfinite(*number) &&
                std::abs(*number) > static_cast<double>(std::numeric_limits<float>::max())) {
                return outOfRange(address, std::to_string(*number));
            }
            const auto narrowed = static_cast<float>(*number);
            std::uint32_t bits = 0;
            std::memcpy(&bits, &narrowed, sizeof(bits));
            return fromBigEndianBytes(disassemble(bits, 4), address.order);
        }
        std::uint64_t bits = 0;
        const double wide = *number;
        std::memcpy(&bits, &wide, sizeof(bits));
        return fromBigEndianBytes(disassemble(bits, 8), address.order);
    }

    // Integers. Signed and unsigned are range-checked against the declared
    // width separately, because -1 is a valid int16 and not a valid uint16, and
    // 40000 is the reverse.
    struct IntRange {
        std::int64_t low;
        std::uint64_t high;
        bool isSigned;
        std::size_t width;
    };
    const IntRange range = [&]() -> IntRange {
        switch (address.type) {
            case ValueType::Int16: return {-32768, 32767, true, 2};
            case ValueType::UInt16: return {0, 65535, false, 2};
            case ValueType::Int32: return {-2147483648LL, 2147483647ULL, true, 4};
            case ValueType::UInt32: return {0, 4294967295ULL, false, 4};
            case ValueType::Int64:
                return {std::numeric_limits<std::int64_t>::min(),
                        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
                        true, 8};
            case ValueType::UInt64:
                return {0, std::numeric_limits<std::uint64_t>::max(), false, 8};
            default: return {0, 0, false, 2};
        }
    }();

    if (range.isSigned) {
        const auto number = value.asInt64();
        if (!number) {
            return Status{StatusCode::BadTypeMismatch,
                          "modbus: cannot write a " +
                              std::string{dataTypeName(value.type())} + " to the " +
                              std::string{valueTypeName(address.type)} + " at " +
                              address.toString()};
        }
        if (*number < range.low ||
            (*number > 0 && static_cast<std::uint64_t>(*number) > range.high)) {
            return outOfRange(address, std::to_string(*number));
        }
        // Two's complement, masked to the declared width, so -1 in an int16
        // becomes 0xFFFF and not 0xFFFFFFFFFFFFFFFF.
        const auto mask = range.width == 8
                              ? std::numeric_limits<std::uint64_t>::max()
                              : ((std::uint64_t{1} << (range.width * 8)) - 1);
        const std::uint64_t raw = static_cast<std::uint64_t>(*number) & mask;
        return fromBigEndianBytes(disassemble(raw, range.width), address.order);
    }

    const auto number = value.asUInt64();
    if (!number) {
        // A negative value reaching an unsigned register is a configuration
        // error worth naming precisely, not a generic type mismatch: it is
        // usually the wrong type on the tag rather than the wrong value.
        if (const auto signedValue = value.asInt64(); signedValue && *signedValue < 0) {
            return outOfRange(address, std::to_string(*signedValue));
        }
        return Status{StatusCode::BadTypeMismatch,
                      "modbus: cannot write a " +
                          std::string{dataTypeName(value.type())} + " to the " +
                          std::string{valueTypeName(address.type)} + " at " +
                          address.toString()};
    }
    if (*number > range.high) {
        return outOfRange(address, std::to_string(*number));
    }
    return fromBigEndianBytes(disassemble(*number, range.width), address.order);
}

}  // namespace otgate::drivers::modbus
