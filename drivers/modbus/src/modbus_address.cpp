#include "otgate/drivers/modbus_address.hpp"

#include <array>
#include <charconv>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace otgate::drivers::modbus {
namespace {

/// Modbus unit ids. 0 is the broadcast address - legal to write to, never legal
/// to read from, and the driver lets the device reject a read rather than
/// refusing the address here, because a gateway may map unit 0 to something
/// real.
constexpr std::uint16_t kMaxUnit = 247;

/// Split on @p sep without allocating a string per piece.
[[nodiscard]] std::vector<std::string_view> split(std::string_view text, char sep) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (true) {
        const auto at = text.find(sep, start);
        if (at == std::string_view::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, at - start));
        start = at + 1;
    }
}

/// Parse a non-negative integer, rejecting anything the whole field is not.
///
/// `from_chars` stops at the first character it cannot use, so "12abc" would
/// otherwise read as 12. Requiring the whole field to be consumed is what makes
/// a typo an error instead of a different address.
[[nodiscard]] Result<std::uint64_t> parseUnsigned(std::string_view text,
                                                  std::string_view what) {
    if (text.empty()) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{"modbus: "} + std::string{what} + " is empty"};
    }
    std::uint64_t value = 0;
    const auto* const end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{"modbus: "} + std::string{what} +
                          " is not a whole number: '" + std::string{text} + "'"};
    }
    return value;
}

struct BlockName {
    std::string_view name;
    Block block;
};

/// The spellings accepted for a block. The first of each pair is canonical;
/// the aliases exist because "hr"/"ir" are what a vendor manual usually prints
/// and rejecting them would be pedantry with a support cost.
constexpr std::array<BlockName, 8> kBlockNames{{
    {"coil", Block::Coil},
    {"discrete", Block::Discrete},
    {"holding", Block::Holding},
    {"input", Block::Input},
    {"do", Block::Coil},      ///< discrete output
    {"di", Block::Discrete},  ///< discrete input
    {"hr", Block::Holding},   ///< holding register
    {"ir", Block::Input},     ///< input register
}};

struct TypeName {
    std::string_view name;
    ValueType type;
};

constexpr std::array<TypeName, 10> kTypeNames{{
    {"bit", ValueType::Bit},
    {"int16", ValueType::Int16},
    {"uint16", ValueType::UInt16},
    {"int32", ValueType::Int32},
    {"uint32", ValueType::UInt32},
    {"int64", ValueType::Int64},
    {"uint64", ValueType::UInt64},
    {"float32", ValueType::Float32},
    {"float64", ValueType::Float64},
    {"string", ValueType::String},
}};

struct OrderName {
    std::string_view name;
    WordOrder order;
};

constexpr std::array<OrderName, 4> kOrderNames{{
    {"abcd", WordOrder::ABCD},
    {"badc", WordOrder::BADC},
    {"cdab", WordOrder::CDAB},
    {"dcba", WordOrder::DCBA},
}};

/// Lowercase a field for comparison. Addresses come from vendor documentation,
/// config files and a UI, so case is not a meaningful distinction here - but it
/// is in the canonical output, which is always lowercase.
[[nodiscard]] std::string lowered(std::string_view text) {
    std::string out{text};
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

/// Every accepted spelling, for an error message that teaches rather than
/// merely refuses.
[[nodiscard]] std::string acceptedBlocks() {
    return "coil|discrete|holding|input (or do|di|hr|ir)";
}

[[nodiscard]] std::string acceptedTypes() {
    return "bit|int16|uint16|int32|uint32|int64|uint64|float32|float64|string:<len>";
}

}  // namespace

// ---------------------------------------------------------------------------

std::string_view blockName(Block block) noexcept {
    switch (block) {
        case Block::Coil: return "coil";
        case Block::Discrete: return "discrete";
        case Block::Holding: return "holding";
        case Block::Input: return "input";
    }
    return "holding";
}

bool blockIsBits(Block block) noexcept {
    return block == Block::Coil || block == Block::Discrete;
}

bool blockIsWritable(Block block) noexcept {
    // Discrete inputs and input registers are read-only in the protocol itself:
    // there is no function code that writes them. A write to one must be
    // refused by the driver rather than sent and silently ignored.
    return block == Block::Coil || block == Block::Holding;
}

std::string_view wordOrderName(WordOrder order) noexcept {
    switch (order) {
        case WordOrder::ABCD: return "abcd";
        case WordOrder::BADC: return "badc";
        case WordOrder::CDAB: return "cdab";
        case WordOrder::DCBA: return "dcba";
    }
    return "abcd";
}

std::string_view valueTypeName(ValueType type) noexcept {
    switch (type) {
        case ValueType::Bit: return "bit";
        case ValueType::Int16: return "int16";
        case ValueType::UInt16: return "uint16";
        case ValueType::Int32: return "int32";
        case ValueType::UInt32: return "uint32";
        case ValueType::Int64: return "int64";
        case ValueType::UInt64: return "uint64";
        case ValueType::Float32: return "float32";
        case ValueType::Float64: return "float64";
        case ValueType::String: return "string";
    }
    return "int16";
}

DataType dataTypeOf(ValueType type) noexcept {
    switch (type) {
        case ValueType::Bit: return DataType::Boolean;
        case ValueType::Int16: return DataType::Int16;
        case ValueType::UInt16: return DataType::UInt16;
        case ValueType::Int32: return DataType::Int32;
        case ValueType::UInt32: return DataType::UInt32;
        case ValueType::Int64: return DataType::Int64;
        case ValueType::UInt64: return DataType::UInt64;
        case ValueType::Float32: return DataType::Float;
        case ValueType::Float64: return DataType::Double;
        case ValueType::String: return DataType::String;
    }
    return DataType::Int16;
}

std::uint16_t registerCountOf(ValueType type, std::uint16_t stringLength) noexcept {
    // Bit and Int16 both occupy one
    // addressable unit, but for unrelated reasons: a bit IS the unit, a 16-bit
    // value FILLS one register. Merging the branches would lose that, and the
    // next type added under the wrong one would be a silent off-by-one.
    switch (type) {
        // NOLINTNEXTLINE(bugprone-branch-clone)
        case ValueType::Bit: return 1;  // one bit, but one addressable unit
        case ValueType::Int16:
        case ValueType::UInt16: return 1;
        case ValueType::Int32:
        case ValueType::UInt32:
        case ValueType::Float32: return 2;
        case ValueType::Int64:
        case ValueType::UInt64:
        case ValueType::Float64: return 4;
        case ValueType::String:
            // Two bytes per register, rounded up: an odd length still needs the
            // whole register that carries its last byte.
            return static_cast<std::uint16_t>((stringLength + 1) / 2);
    }
    return 1;
}

// ---------------------------------------------------------------------------

std::string Address::toString() const {
    std::string out = "unit:";
    out += std::to_string(static_cast<unsigned>(unit));
    out += '/';
    out += blockName(block);
    out += ':';
    out += std::to_string(static_cast<unsigned>(offset));

    // A bit in a bit block needs no type: it cannot be anything else, and
    // printing ":bit" would make two spellings of one address.
    const bool typeIsImplied = blockIsBits(block) && type == ValueType::Bit;
    if (!typeIsImplied) {
        out += ':';
        out += valueTypeName(type);
        if (type == ValueType::String) {
            out += ':';
            out += std::to_string(static_cast<unsigned>(length));
        }
    }

    // The order only means something for a value spanning more than one
    // register. Printing it for an int16 would invite the belief that it does
    // something there.
    if (registerCount() > 1 && type != ValueType::String) {
        out += ':';
        out += wordOrderName(order);
    }
    return out;
}

// ---------------------------------------------------------------------------

Result<Address> parseClassicAddress(std::string_view text, std::uint8_t unit) {
    const auto digits = parseUnsigned(text, "classic address");
    if (!digits) {
        return digits.status();
    }
    const std::uint64_t raw = *digits;

    // The classic convention is a leading digit naming the block and a 1-based
    // number within it. The ranges are the traditional 5-digit ones, widened to
    // the 6-digit form (4xxxxx) that devices with more than 9999 registers use.
    //
    // THE OFF-BY-ONE LIVES HERE AND NOWHERE ELSE. 40001 is holding register
    // ZERO. Getting this wrong by one shifts an entire tag list by one
    // register, which reads as plausible numbers from the neighbouring tag -
    // the worst kind of wrong.
    struct Range {
        std::uint64_t low;
        std::uint64_t high;
        Block block;
    };
    constexpr std::array<Range, 8> kRanges{{
        {1, 9'999, Block::Coil},              // 0xxxx (leading zero elided)
        {10'001, 19'999, Block::Discrete},    // 1xxxx
        {30'001, 39'999, Block::Input},       // 3xxxx
        {40'001, 49'999, Block::Holding},     // 4xxxx
        {100'001, 165'536, Block::Discrete},  // 1xxxxx
        {300'001, 365'536, Block::Input},     // 3xxxxx
        {400'001, 465'536, Block::Holding},   // 4xxxxx
        {0, 0, Block::Coil},                  // sentinel: handled below
    }};

    for (const auto& range : kRanges) {
        if (range.low == 0) {
            continue;
        }
        if (raw < range.low || raw > range.high) {
            continue;
        }
        const std::uint64_t zeroBased = raw - range.low;
        if (zeroBased > std::numeric_limits<std::uint16_t>::max()) {
            return Status{StatusCode::BadConfigurationError,
                          "modbus: classic address " + std::string{text} +
                              " is beyond the 65535-register space"};
        }
        Address address;
        address.unit = unit;
        address.block = range.block;
        address.offset = static_cast<std::uint16_t>(zeroBased);
        address.type = blockIsBits(range.block) ? ValueType::Bit : ValueType::Int16;
        return address;
    }

    return Status{StatusCode::BadConfigurationError,
                  "modbus: '" + std::string{text} +
                      "' is not a classic address. Expected 1-9999 (coil), 10001-19999 "
                      "(discrete), 30001-39999 (input register) or 40001-49999 (holding "
                      "register), or their 6-digit forms"};
}

// ---------------------------------------------------------------------------

Result<Address> parseAddress(std::string_view text) {
    if (text.empty()) {
        return Status{StatusCode::BadConfigurationError, "modbus: empty address"};
    }

    // The classic form is bare digits. Anything containing a separator is the
    // canonical form, so "40001" is classic and "unit:1/holding:0" is not, with
    // no ambiguity between them.
    if (text.find_first_of(":/") == std::string_view::npos) {
        return parseClassicAddress(text, 1);
    }

    // unit:<id>/<rest>
    const auto slash = text.find('/');
    if (slash == std::string_view::npos) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: address '" + std::string{text} +
                          "' has no '/': expected unit:<id>/<block>:<offset>[:<type>"
                          "[:<order>]]"};
    }

    const std::string_view unitPart = text.substr(0, slash);
    const std::string_view rest = text.substr(slash + 1);

    const auto unitFields = split(unitPart, ':');
    if (unitFields.size() != 2 || lowered(unitFields[0]) != "unit") {
        return Status{
            StatusCode::BadConfigurationError,
            "modbus: address '" + std::string{text} + "' must start with 'unit:<id>/'"};
    }
    const auto unitValue = parseUnsigned(unitFields[1], "unit id");
    if (!unitValue) {
        return unitValue.status();
    }
    if (*unitValue > kMaxUnit) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: unit " + std::to_string(*unitValue) +
                          " is out of range 0-" + std::to_string(kMaxUnit)};
    }

    Address address;
    address.unit = static_cast<std::uint8_t>(*unitValue);

    const auto fields = split(rest, ':');
    if (fields.size() < 2) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: address '" + std::string{text} +
                          "' needs at least <block>:<offset> after the unit"};
    }

    // Block.
    const std::string blockText = lowered(fields[0]);
    bool blockFound = false;
    for (const auto& candidate : kBlockNames) {
        if (blockText == candidate.name) {
            address.block = candidate.block;
            blockFound = true;
            break;
        }
    }
    if (!blockFound) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: unknown block '" + blockText + "' in '" +
                          std::string{text} + "'. Expected " + acceptedBlocks()};
    }

    // Offset.
    const auto offsetValue = parseUnsigned(fields[1], "offset");
    if (!offsetValue) {
        return offsetValue.status();
    }
    if (*offsetValue > std::numeric_limits<std::uint16_t>::max()) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: offset " + std::to_string(*offsetValue) +
                          " is beyond the 65535-register space"};
    }
    address.offset = static_cast<std::uint16_t>(*offsetValue);

    // Type, defaulting by block: a bit block holds bits and a register block
    // holds int16 unless told otherwise. int16 is the default because it is
    // what a bare register means in every vendor manual.
    address.type = blockIsBits(address.block) ? ValueType::Bit : ValueType::Int16;

    std::size_t next = 2;
    if (fields.size() > next) {
        const std::string typeText = lowered(fields[next]);
        bool typeFound = false;
        for (const auto& candidate : kTypeNames) {
            if (typeText == candidate.name) {
                address.type = candidate.type;
                typeFound = true;
                break;
            }
        }
        if (!typeFound) {
            return Status{StatusCode::BadConfigurationError,
                          "modbus: unknown type '" + typeText + "' in '" +
                              std::string{text} + "'. Expected " + acceptedTypes()};
        }
        ++next;

        // A string carries its length in the next field. Without it the driver
        // cannot know how many registers to read, so it is required rather than
        // defaulted - a guessed length would read the wrong number of registers
        // and truncate or over-read someone's batch id.
        if (address.type == ValueType::String) {
            if (fields.size() <= next) {
                return Status{StatusCode::BadConfigurationError,
                              "modbus: 'string' needs a byte length, as "
                              "string:<len>, in '" +
                                  std::string{text} + "'"};
            }
            const auto lengthValue = parseUnsigned(fields[next], "string length");
            if (!lengthValue) {
                return lengthValue.status();
            }
            if (*lengthValue == 0 || *lengthValue > 250) {
                return Status{StatusCode::BadConfigurationError,
                              "modbus: string length " + std::to_string(*lengthValue) +
                                  " is out of range 1-250 (one response holds at "
                                  "most 125 registers)"};
            }
            address.length = static_cast<std::uint16_t>(*lengthValue);
            ++next;
        }
    }

    // Word order.
    if (fields.size() > next) {
        const std::string orderText = lowered(fields[next]);
        bool orderFound = false;
        for (const auto& candidate : kOrderNames) {
            if (orderText == candidate.name) {
                address.order = candidate.order;
                orderFound = true;
                break;
            }
        }
        if (!orderFound) {
            return Status{StatusCode::BadConfigurationError,
                          "modbus: unknown word order '" + orderText + "' in '" +
                              std::string{text} + "'. Expected abcd|badc|cdab|dcba"};
        }
        ++next;
    }

    if (fields.size() > next) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: trailing field '" + std::string{fields[next]} + "' in '" +
                          std::string{text} + "'"};
    }

    // Cross-checks that catch a contradiction the grammar alone allows.
    if (blockIsBits(address.block) && address.type != ValueType::Bit) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: block '" + std::string{blockName(address.block)} +
                          "' holds single bits, so type '" +
                          std::string{valueTypeName(address.type)} +
                          "' cannot be read from it"};
    }
    if (!blockIsBits(address.block) && address.type == ValueType::Bit) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: block '" + std::string{blockName(address.block)} +
                          "' holds 16-bit registers, not bits. Use int16/uint16, "
                          "or address a coil or discrete input"};
    }

    // A value must fit inside the address space it starts in. Reading past the
    // end returns a device exception at best and the start of the space at
    // worst, depending on the device.
    if (address.endOffset() > 0x1'0000U) {
        return Status{StatusCode::BadConfigurationError,
                      "modbus: a " + std::string{valueTypeName(address.type)} +
                          " at offset " + std::to_string(address.offset) +
                          " runs past the end of the 65536-register space"};
    }

    return address;
}

}  // namespace otgate::drivers::modbus
