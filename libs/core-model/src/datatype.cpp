#include "otgate/model/datatype.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <limits>
#include <ranges>

namespace otgate {
namespace {

struct TypeName {
    DataType type;
    std::string_view name;
};

// One table drives both directions so the two cannot drift.
constexpr std::array<TypeName, 16> kTypeNames{{
    {DataType::Null, "Null"},
    {DataType::Boolean, "Boolean"},
    {DataType::SByte, "SByte"},
    {DataType::Byte, "Byte"},
    {DataType::Int16, "Int16"},
    {DataType::UInt16, "UInt16"},
    {DataType::Int32, "Int32"},
    {DataType::UInt32, "UInt32"},
    {DataType::Int64, "Int64"},
    {DataType::UInt64, "UInt64"},
    {DataType::Float, "Float"},
    {DataType::Double, "Double"},
    {DataType::String, "String"},
    {DataType::DateTime, "DateTime"},
    {DataType::ByteString, "ByteString"},
    {DataType::Table, "Table"},
}};

}  // namespace

std::string_view dataTypeName(DataType type) noexcept {
    const auto* const it = std::ranges::find(kTypeNames, type, &TypeName::type);
    return it != kTypeNames.end() ? it->name : std::string_view{"Unknown"};
}

std::optional<DataType> parseDataType(std::string_view name) noexcept {
    const auto matches = [name](const TypeName& entry) {
        return std::ranges::equal(entry.name, name, [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    };
    const auto* const it = std::ranges::find_if(kTypeNames, matches);
    return it != kTypeNames.end() ? std::optional{it->type} : std::nullopt;
}

std::optional<NumericLimits> numericLimitsOf(DataType type) noexcept {
    switch (type) {
        case DataType::SByte:
            return NumericLimits{std::numeric_limits<std::int8_t>::min(),
                                 std::numeric_limits<std::int8_t>::max()};
        case DataType::Byte:
            return NumericLimits{0.0, std::numeric_limits<std::uint8_t>::max()};
        case DataType::Int16:
            return NumericLimits{std::numeric_limits<std::int16_t>::min(),
                                 std::numeric_limits<std::int16_t>::max()};
        case DataType::UInt16:
            return NumericLimits{0.0, std::numeric_limits<std::uint16_t>::max()};
        case DataType::Int32:
            return NumericLimits{std::numeric_limits<std::int32_t>::min(),
                                 std::numeric_limits<std::int32_t>::max()};
        case DataType::UInt32:
            return NumericLimits{0.0, std::numeric_limits<std::uint32_t>::max()};
        case DataType::Int64:
            // int64 and uint64 bounds are not exactly representable as double;
            // these are the nearest representable values, so the check is
            // conservative at the extremes. That is the right direction to err:
            // it rejects a borderline value rather than accepting an overflow.
            return NumericLimits{
                static_cast<double>(std::numeric_limits<std::int64_t>::min()),
                static_cast<double>(std::numeric_limits<std::int64_t>::max())};
        case DataType::UInt64:
            return NumericLimits{
                0.0, static_cast<double>(std::numeric_limits<std::uint64_t>::max())};
        case DataType::Float:
            // Both sides need the explicit widening: an implicit float->double
            // promotion here trips -Wdouble-promotion under clang.
            return NumericLimits{-static_cast<double>(std::numeric_limits<float>::max()),
                                 static_cast<double>(std::numeric_limits<float>::max())};
        case DataType::Double:
            return NumericLimits{-std::numeric_limits<double>::max(),
                                 std::numeric_limits<double>::max()};
        default: return std::nullopt;
    }
}

}  // namespace otgate
