// Data types, numbered to match OPC UA built-in type ids.
//
// The numbering is not cosmetic: the northbound server maps a SourceItem's
// declared type straight onto the UA Variable's DataType attribute, and a UA
// client uses that attribute to decide how to decode the value. Keeping the ids
// identical makes that a lookup rather than a translation table.

#ifndef OTGATE_MODEL_DATATYPE_HPP
#define OTGATE_MODEL_DATATYPE_HPP

#include <cstdint>
#include <optional>
#include <string_view>

namespace otgate {

enum class DataType : std::uint8_t {
    Null = 0,
    Boolean = 1,
    SByte = 2,  ///< int8
    Byte = 3,   ///< uint8
    Int16 = 4,
    UInt16 = 5,
    Int32 = 6,
    UInt32 = 7,
    Int64 = 8,
    UInt64 = 9,
    Float = 10,
    Double = 11,
    String = 12,
    DateTime = 13,
    ByteString = 15,

    /// Not a UA built-in. Tabular data held as a JSON string, as Inmation's
    /// TableHolder does. Projected northbound as a String variable, because UA
    /// has no table type and a JSON string is what a consumer can actually use.
    Table = 200,
};

[[nodiscard]] std::string_view dataTypeName(DataType type) noexcept;
[[nodiscard]] std::optional<DataType> parseDataType(std::string_view name) noexcept;

[[nodiscard]] constexpr bool isNumeric(DataType type) noexcept {
    switch (type) {
        case DataType::SByte:
        case DataType::Byte:
        case DataType::Int16:
        case DataType::UInt16:
        case DataType::Int32:
        case DataType::UInt32:
        case DataType::Int64:
        case DataType::UInt64:
        case DataType::Float:
        case DataType::Double: return true;
        default: return false;
    }
}

[[nodiscard]] constexpr bool isInteger(DataType type) noexcept {
    return isNumeric(type) && type != DataType::Float && type != DataType::Double;
}

[[nodiscard]] constexpr bool isSigned(DataType type) noexcept {
    switch (type) {
        case DataType::SByte:
        case DataType::Int16:
        case DataType::Int32:
        case DataType::Int64: return true;
        default: return false;
    }
}

/// Whether a deadband can be computed for this type. Only numeric values have a
/// meaningful magnitude; a string tag either changed or it did not.
[[nodiscard]] constexpr bool supportsDeadband(DataType type) noexcept {
    return isNumeric(type);
}

/// Inclusive representable range for integer types, as doubles.
/// Used to range-check before narrowing a widened value back to its declared
/// type - a driver reporting 70000 for a UInt16 register is a bug worth
/// catching at the boundary rather than silently truncating to 4464.
struct NumericLimits {
    double min;
    double max;
};

[[nodiscard]] std::optional<NumericLimits> numericLimitsOf(DataType type) noexcept;

}  // namespace otgate

#endif  // OTGATE_MODEL_DATATYPE_HPP
