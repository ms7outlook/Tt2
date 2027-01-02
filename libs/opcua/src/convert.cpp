#include "otgate/opcua/convert.hpp"

#include <open62541/types_generated.h>
#include <open62541/types_generated_handling.h>

#include <array>
#include <charconv>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace otgate::opcua {
namespace {

/// UA reserves the top two bits of a status code for severity.
constexpr UA_StatusCode kSeverityMask = 0xC000'0000U;
constexpr UA_StatusCode kSeverityGood = 0x0000'0000U;
constexpr UA_StatusCode kSeverityUncertain = 0x4000'0000U;
constexpr UA_StatusCode kSeverityBad = 0x8000'0000U;

}  // namespace

// ---------------------------------------------------------------------------

StatusCode fromUaStatus(UA_StatusCode status) noexcept {
    // libs/common's StatusCode holds the real UA numeric codes - all 274 of
    // them - so a known code is a cast.
    if (isKnownStatus(static_cast<StatusCode>(status))) {
        return static_cast<StatusCode>(status);
    }

    // An unknown code keeps its SEVERITY rather than collapsing to a generic
    // error. A server returning a vendor-specific bad code must never have it
    // read as Good, and the severity bits are specified, so this is a fact
    // about the code rather than a guess about the server.
    switch (status & kSeverityMask) {
        case kSeverityGood: return StatusCode::Good;
        case kSeverityUncertain: return StatusCode::Uncertain;
        case kSeverityBad:
        default: return StatusCode::Bad;
    }
}

UA_StatusCode toUaStatus(StatusCode status) noexcept {
    return static_cast<UA_StatusCode>(status);
}

// ---------------------------------------------------------------------------

Timestamp fromUaDateTime(UA_DateTime ticks) noexcept {
    // Both conventions use a zero to mean "no value", but they do NOT agree on
    // what zero is: a UA DateTime of 0 is the 1601 epoch, and a null Timestamp
    // is 0 nanoseconds since 1970. Passing UA's zero through fromUaTicks would
    // produce a real instant in 1601, which a client then plots.
    //
    // So absence is mapped to absence explicitly. An earlier version of this
    // function claimed the two agreed and needed no special case; they do not.
    if (ticks == 0) {
        return Timestamp{};
    }
    return Timestamp::fromUaTicks(static_cast<Timestamp::rep>(ticks));
}

UA_DateTime toUaDateTime(const Timestamp& time) noexcept {
    return time.toUaTicks();
}

// ---------------------------------------------------------------------------

std::string fromUaString(const UA_String& text) {
    if (text.data == nullptr || text.length == 0) {
        return {};
    }
    return std::string{reinterpret_cast<const char*>(text.data), text.length};
}

UA_String borrowUaString(std::string_view text) noexcept {
    UA_String out;
    out.length = text.size();
    // const_cast because UA_String has no const variant; nothing in open62541
    // writes through a string it was handed to read, and the alternative is a
    // copy on every call.
    // UA_String has no
    // const variant and open62541 predates const-correctness here. The comment
    // above records that nothing writes through this pointer; the alternative
    // is a copy of every string on every call.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    out.data = reinterpret_cast<UA_Byte*>(const_cast<char*>(text.data()));
    return out;
}

// ---------------------------------------------------------------------------

Result<UaNodeId> parseNodeId(std::string_view text) {
    if (text.empty()) {
        return Status{StatusCode::BadNodeIdInvalid, "opcua: empty node id"};
    }

    std::uint16_t namespaceIndex = 0;
    std::string_view rest = text;

    // ns=<n>; prefix, optional - namespace 0 is implied without it, which is
    // what UA itself does.
    if (rest.starts_with("ns=")) {
        const auto semicolon = rest.find(';');
        if (semicolon == std::string_view::npos) {
            return Status{
                StatusCode::BadNodeIdInvalid,
                "opcua: node id '" + std::string{text} + "' has ns= but no ';'"};
        }
        const std::string_view digits = rest.substr(3, semicolon - 3);
        std::uint32_t parsedNamespace = 0;
        const auto* const end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, parsedNamespace);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            return Status{StatusCode::BadNodeIdInvalid,
                          "opcua: '" + std::string{digits} +
                              "' is not a namespace index in '" + std::string{text} +
                              "'"};
        }
        if (parsedNamespace > 0xFFFFU) {
            return Status{StatusCode::BadNodeIdInvalid,
                          "opcua: namespace index " + std::to_string(parsedNamespace) +
                              " is out of range 0-65535"};
        }
        namespaceIndex = static_cast<std::uint16_t>(parsedNamespace);
        rest = rest.substr(semicolon + 1);
    }

    if (rest.size() < 2 || rest[1] != '=') {
        return Status{StatusCode::BadNodeIdInvalid,
                      "opcua: node id '" + std::string{text} +
                          "' needs an identifier of the form i=, s=, g= or b="};
    }

    const char kind = rest[0];
    const std::string_view identifier = rest.substr(2);
    UaNodeId out;

    switch (kind) {
        case 'i': {
            std::uint32_t numeric = 0;
            const auto* const end = identifier.data() + identifier.size();
            const auto parsed = std::from_chars(identifier.data(), end, numeric);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                return Status{StatusCode::BadNodeIdInvalid,
                              "opcua: '" + std::string{identifier} +
                                  "' is not a numeric identifier in '" +
                                  std::string{text} + "'"};
            }
            out.adopt(UA_NODEID_NUMERIC(namespaceIndex, numeric));
            return out;
        }
        case 's': {
            if (identifier.empty()) {
                return Status{
                    StatusCode::BadNodeIdInvalid,
                    "opcua: empty string identifier in '" + std::string{text} + "'"};
            }
            // UA_NODEID_STRING_ALLOC copies, which is required: the holder
            // outlives `text`.
            const std::string copied{identifier};
            out.adopt(UA_NODEID_STRING_ALLOC(namespaceIndex, copied.c_str()));
            return out;
        }
        case 'g': {
            UA_Guid guid;
            const std::string copied{identifier};
            const UA_String asString = borrowUaString(copied);
            if (UA_Guid_parse(&guid, asString) != UA_STATUSCODE_GOOD) {
                return Status{StatusCode::BadNodeIdInvalid,
                              "opcua: '" + std::string{identifier} +
                                  "' is not a GUID in '" + std::string{text} + "'"};
            }
            out.adopt(UA_NODEID_GUID(namespaceIndex, guid));
            return out;
        }
        case 'b': {
            // Base64, as UA's own textual form specifies.
            UA_ByteString decoded = UA_BYTESTRING_NULL;
            const std::string copied{identifier};
            const UA_String asString = borrowUaString(copied);
            if (UA_ByteString_fromBase64(&decoded, &asString) != UA_STATUSCODE_GOOD) {
                return Status{StatusCode::BadNodeIdInvalid,
                              "opcua: '" + std::string{identifier} +
                                  "' is not base64 in '" + std::string{text} + "'"};
            }
            UA_NodeId built;
            UA_NodeId_init(&built);
            built.namespaceIndex = namespaceIndex;
            built.identifierType = UA_NODEIDTYPE_BYTESTRING;
            built.identifier.byteString = decoded;  // takes ownership
            out.adopt(built);
            return out;
        }
        default:
            return Status{StatusCode::BadNodeIdInvalid,
                          std::string{"opcua: unknown identifier kind '"} + kind +
                              "' in '" + std::string{text} +
                              "'. Expected i=, s=, g= or b="};
    }
}

std::string formatNodeId(const UA_NodeId& id) {
    std::string out;
    // Namespace 0 is omitted, matching UA's own textual form - and matching
    // what parseNodeId accepts, so the round-trip is exact rather than merely
    // equivalent.
    if (id.namespaceIndex != 0) {
        out += "ns=";
        out += std::to_string(id.namespaceIndex);
        out += ';';
    }

    switch (id.identifierType) {
        case UA_NODEIDTYPE_NUMERIC:
            out += "i=";
            out += std::to_string(id.identifier.numeric);
            break;
        case UA_NODEIDTYPE_STRING:
            out += "s=";
            out += fromUaString(id.identifier.string);
            break;
        case UA_NODEIDTYPE_GUID: {
            UA_String printed = UA_STRING_NULL;
            UA_Guid_print(&id.identifier.guid, &printed);
            out += "g=";
            out += fromUaString(printed);
            UA_String_clear(&printed);
            break;
        }
        case UA_NODEIDTYPE_BYTESTRING: {
            UA_String encoded = UA_STRING_NULL;
            UA_ByteString_toBase64(&id.identifier.byteString, &encoded);
            out += "b=";
            out += fromUaString(encoded);
            UA_String_clear(&encoded);
            break;
        }
        default: out += "i=0"; break;
    }
    return out;
}

// ---------------------------------------------------------------------------

const UA_DataType* uaTypeFor(DataType type) noexcept {
    switch (type) {
        case DataType::Boolean: return &UA_TYPES[UA_TYPES_BOOLEAN];
        case DataType::SByte: return &UA_TYPES[UA_TYPES_SBYTE];
        case DataType::Byte: return &UA_TYPES[UA_TYPES_BYTE];
        case DataType::Int16: return &UA_TYPES[UA_TYPES_INT16];
        case DataType::UInt16: return &UA_TYPES[UA_TYPES_UINT16];
        case DataType::Int32: return &UA_TYPES[UA_TYPES_INT32];
        case DataType::UInt32: return &UA_TYPES[UA_TYPES_UINT32];
        case DataType::Int64: return &UA_TYPES[UA_TYPES_INT64];
        case DataType::UInt64: return &UA_TYPES[UA_TYPES_UINT64];
        case DataType::Float: return &UA_TYPES[UA_TYPES_FLOAT];
        case DataType::Double: return &UA_TYPES[UA_TYPES_DOUBLE];
        case DataType::DateTime: return &UA_TYPES[UA_TYPES_DATETIME];
        case DataType::ByteString: return &UA_TYPES[UA_TYPES_BYTESTRING];
        case DataType::String:
        case DataType::Table:
            // A Table is JSON text, so it travels as a String. UA has no table
            // built-in, and inventing a structured type for it would make every
            // generic UA client unable to read it - which defeats the point of
            // being the one northbound endpoint.
            return &UA_TYPES[UA_TYPES_STRING];
        case DataType::Null: return nullptr;
    }
    return nullptr;
}

DataType dataTypeForUa(const UA_DataType* type) noexcept {
    if (type == nullptr) {
        return DataType::Null;
    }
    switch (type->typeKind) {
        case UA_DATATYPEKIND_BOOLEAN: return DataType::Boolean;
        case UA_DATATYPEKIND_SBYTE: return DataType::SByte;
        case UA_DATATYPEKIND_BYTE: return DataType::Byte;
        case UA_DATATYPEKIND_INT16: return DataType::Int16;
        case UA_DATATYPEKIND_UINT16: return DataType::UInt16;
        case UA_DATATYPEKIND_INT32: return DataType::Int32;
        case UA_DATATYPEKIND_UINT32: return DataType::UInt32;
        case UA_DATATYPEKIND_INT64: return DataType::Int64;
        case UA_DATATYPEKIND_UINT64: return DataType::UInt64;
        case UA_DATATYPEKIND_FLOAT: return DataType::Float;
        case UA_DATATYPEKIND_DOUBLE: return DataType::Double;
        case UA_DATATYPEKIND_STRING: return DataType::String;
        case UA_DATATYPEKIND_DATETIME: return DataType::DateTime;
        case UA_DATATYPEKIND_BYTESTRING: return DataType::ByteString;
        // A UA enumeration is an Int32 on the wire, and a plant server uses
        // them for state values that have to be archivable.
        case UA_DATATYPEKIND_ENUM: return DataType::Int32;
        // LocalizedText and QualifiedName carry text plus metadata. Reducing
        // them to their text loses the locale, which is the right trade: a
        // trend of a device's status string is useful and a trend of a struct
        // is not.
        // NOLINTNEXTLINE(bugprone-branch-clone)
        case UA_DATATYPEKIND_LOCALIZEDTEXT:
        case UA_DATATYPEKIND_QUALIFIEDNAME: return DataType::String;
        // The same result for a different reason, kept as its own group because
        // the comments are why each mapping is defensible. Merged into one
        // branch it would read as an accident.
        case UA_DATATYPEKIND_GUID:
        case UA_DATATYPEKIND_NODEID:
        case UA_DATATYPEKIND_EXPANDEDNODEID: return DataType::String;
        case UA_DATATYPEKIND_STATUSCODE: return DataType::UInt32;

        // A STRUCTURE travels as its binary encoding.
        //
        // This is what declaring `structuredTypes` has to mean to be honest. A
        // plant server's ServerStatus, an alarm's condition record, a vendor's
        // custom struct - none decomposes into a scalar, and refusing them
        // would make every such node permanently invisible. Keeping the encoded
        // bytes loses nothing: the value is recoverable, it is archivable, and
        // a decoder added later can interpret it without the archive having to
        // be re-collected.
        //
        // What it deliberately does NOT do is pretend a struct is a number or
        // flatten it to a string, either of which would put something
        // meaningless on a trend.
        case UA_DATATYPEKIND_STRUCTURE:
        case UA_DATATYPEKIND_OPTSTRUCT:
        case UA_DATATYPEKIND_UNION:
        case UA_DATATYPEKIND_EXTENSIONOBJECT:
        case UA_DATATYPEKIND_DATAVALUE:
        case UA_DATATYPEKIND_DIAGNOSTICINFO: return DataType::ByteString;

        default: return DataType::Null;
    }
}

namespace {

/// Read one scalar element at @p index out of a UA array (or the scalar itself
/// at index 0) into the widened storage a Variant keeps.
[[nodiscard]] Result<Variant::Storage> readElement(const UA_Variant& value,
                                                   std::size_t index) {
    const auto* const bytes = static_cast<const std::uint8_t*>(value.data);
    const void* const element = bytes + (index * value.type->memSize);

    switch (value.type->typeKind) {
        case UA_DATATYPEKIND_BOOLEAN:
            return Variant::Storage{*static_cast<const UA_Boolean*>(element)};
        case UA_DATATYPEKIND_SBYTE:
            return Variant::Storage{
                static_cast<std::int64_t>(*static_cast<const UA_SByte*>(element))};
        case UA_DATATYPEKIND_BYTE:
            return Variant::Storage{
                static_cast<std::uint64_t>(*static_cast<const UA_Byte*>(element))};
        case UA_DATATYPEKIND_INT16:
            return Variant::Storage{
                static_cast<std::int64_t>(*static_cast<const UA_Int16*>(element))};
        case UA_DATATYPEKIND_UINT16:
            return Variant::Storage{
                static_cast<std::uint64_t>(*static_cast<const UA_UInt16*>(element))};
        case UA_DATATYPEKIND_INT32:
        case UA_DATATYPEKIND_ENUM:
            return Variant::Storage{
                static_cast<std::int64_t>(*static_cast<const UA_Int32*>(element))};
        case UA_DATATYPEKIND_UINT32:
            return Variant::Storage{
                static_cast<std::uint64_t>(*static_cast<const UA_UInt32*>(element))};
        case UA_DATATYPEKIND_STATUSCODE:
            return Variant::Storage{
                static_cast<std::uint64_t>(*static_cast<const UA_StatusCode*>(element))};
        case UA_DATATYPEKIND_INT64:
            return Variant::Storage{
                static_cast<std::int64_t>(*static_cast<const UA_Int64*>(element))};
        case UA_DATATYPEKIND_UINT64:
            return Variant::Storage{
                static_cast<std::uint64_t>(*static_cast<const UA_UInt64*>(element))};
        case UA_DATATYPEKIND_FLOAT:
            return Variant::Storage{
                static_cast<double>(*static_cast<const UA_Float*>(element))};
        case UA_DATATYPEKIND_DOUBLE:
            return Variant::Storage{*static_cast<const UA_Double*>(element)};
        case UA_DATATYPEKIND_STRING:
            return Variant::Storage{
                fromUaString(*static_cast<const UA_String*>(element))};
        case UA_DATATYPEKIND_DATETIME:
            return Variant::Storage{
                fromUaDateTime(*static_cast<const UA_DateTime*>(element))};
        case UA_DATATYPEKIND_BYTESTRING: {
            const auto* const raw = static_cast<const UA_ByteString*>(element);
            ByteString out;
            if (raw->data != nullptr && raw->length > 0) {
                // UA_Byte is `unsigned char` and ByteString holds std::byte,
                // so this is a per-element conversion rather than an assign -
                // the two are layout-compatible but not implicitly convertible.
                out.resize(raw->length);
                std::memcpy(out.data(), raw->data, raw->length);
            }
            return Variant::Storage{std::move(out)};
        }
        case UA_DATATYPEKIND_LOCALIZEDTEXT: {
            const auto* const raw = static_cast<const UA_LocalizedText*>(element);
            return Variant::Storage{fromUaString(raw->text)};
        }
        case UA_DATATYPEKIND_QUALIFIEDNAME: {
            const auto* const raw = static_cast<const UA_QualifiedName*>(element);
            return Variant::Storage{fromUaString(raw->name)};
        }
        case UA_DATATYPEKIND_GUID: {
            UA_String printed = UA_STRING_NULL;
            UA_Guid_print(static_cast<const UA_Guid*>(element), &printed);
            std::string text = fromUaString(printed);
            UA_String_clear(&printed);
            return Variant::Storage{std::move(text)};
        }
        case UA_DATATYPEKIND_NODEID:
            return Variant::Storage{
                formatNodeId(*static_cast<const UA_NodeId*>(element))};
        case UA_DATATYPEKIND_EXPANDEDNODEID:
            return Variant::Storage{
                formatNodeId(static_cast<const UA_ExpandedNodeId*>(element)->nodeId)};
        default:
            return Status{
                StatusCode::BadDataTypeIdUnknown,
                std::string{"opcua: no mapping for UA type '"} +
                    (value.type->typeName != nullptr ? value.type->typeName : "?") + "'"};
    }
}

}  // namespace

namespace {

/// Is this a type whose value travels as its binary encoding?
///
/// Kept next to `dataTypeForUa`'s structure cases so the two cannot drift: a
/// type mapped to ByteString there but not recognised here would be read
/// through the wrong pointer, which produces plausible-looking garbage rather
/// than an error.
[[nodiscard]] bool isStructuredType(const UA_DataType* type) noexcept {
    if (type == nullptr) {
        return false;
    }
    switch (type->typeKind) {
        case UA_DATATYPEKIND_STRUCTURE:
        case UA_DATATYPEKIND_OPTSTRUCT:
        case UA_DATATYPEKIND_UNION:
        case UA_DATATYPEKIND_EXTENSIONOBJECT:
        case UA_DATATYPEKIND_DATAVALUE:
        case UA_DATATYPEKIND_DIAGNOSTICINFO: return true;
        default: return false;
    }
}

}  // namespace

Result<Variant> fromUaVariant(const UA_Variant& value) {
    if (UA_Variant_isEmpty(&value) || value.type == nullptr) {
        return Variant{};
    }

    const DataType declared = dataTypeForUa(value.type);
    if (declared == DataType::Null) {
        return Status{StatusCode::BadDataTypeIdUnknown,
                      std::string{"opcua: '"} +
                          (value.type->typeName != nullptr ? value.type->typeName : "?") +
                          "' has no mapping"};
    }

    // A STRUCTURE travels as its binary encoding, not as a decomposed value.
    //
    // `dataTypeForUa` maps these to ByteString, so without this branch the
    // scalar path below would read a UA_ServerStatusDataType through a
    // UA_ByteString pointer and hand back garbage that LOOKED like data - the
    // worst possible failure, because nothing would report an error.
    //
    // Re-encoding keeps the value recoverable and archivable without claiming
    // to understand it. A decoder added in a later step can interpret the bytes
    // without the archive having to be re-collected, which flattening to a
    // string would have made impossible.
    if (isStructuredType(value.type)) {
        if (!UA_Variant_isScalar(&value)) {
            return Status{
                StatusCode::BadDataTypeIdUnknown,
                std::string{"opcua: arrays of '"} +
                    (value.type->typeName != nullptr ? value.type->typeName : "?") +
                    "' are not representable"};
        }
        UA_ByteString encoded;
        UA_ByteString_init(&encoded);
        const UA_StatusCode status = UA_encodeBinary(value.data, value.type, &encoded);
        if (status != UA_STATUSCODE_GOOD) {
            UA_ByteString_clear(&encoded);
            return fromUaStatus(status);
        }
        ByteString bytes(encoded.length);
        if (encoded.length > 0 && encoded.data != nullptr) {
            std::memcpy(bytes.data(), encoded.data, encoded.length);
        }
        UA_ByteString_clear(&encoded);
        return Variant::fromByteString(std::move(bytes));
    }

    if (UA_Variant_isScalar(&value)) {
        auto storage = readElement(value, 0);
        if (!storage) {
            return storage.status();
        }
        return Variant::make(declared, std::move(*storage));
    }

    // An array. The widened storage means a UA Int16[] and a UA Int32[] both
    // become vector<int64_t>, with the DECLARED type distinguishing them - which
    // is the distinction step 2 built Variant around.
    const std::size_t count = value.arrayLength;

    switch (declared) {
        case DataType::Boolean: {
            std::vector<bool> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<bool>(*element));
            }
            return Variant::fromBoolArray(std::move(out));
        }
        case DataType::SByte:
        case DataType::Int16:
        case DataType::Int32:
        case DataType::Int64: {
            std::vector<std::int64_t> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<std::int64_t>(*element));
            }
            return Variant::fromInt64Array(std::move(out), declared);
        }
        case DataType::Byte:
        case DataType::UInt16:
        case DataType::UInt32:
        case DataType::UInt64: {
            std::vector<std::uint64_t> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<std::uint64_t>(*element));
            }
            return Variant::fromUInt64Array(std::move(out), declared);
        }
        case DataType::Float:
        case DataType::Double: {
            std::vector<double> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<double>(*element));
            }
            return Variant::fromDoubleArray(std::move(out), declared);
        }
        case DataType::String:
        case DataType::Table: {
            std::vector<std::string> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<std::string>(*element));
            }
            return Variant::fromStringArray(std::move(out));
        }
        case DataType::DateTime: {
            std::vector<Timestamp> out;
            out.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                auto element = readElement(value, i);
                if (!element) {
                    return element.status();
                }
                out.push_back(std::get<Timestamp>(*element));
            }
            return Variant::fromDateTimeArray(std::move(out));
        }
        case DataType::ByteString:
            // A ByteString[] has no storage alternative in step 2's Variant,
            // and no plant server has been seen to expose one. Refused rather
            // than silently delivering only its first element.
            return Status{StatusCode::BadDataTypeIdUnknown,
                          "opcua: ByteString arrays are not representable"};
        case DataType::Null: break;
    }
    return Status{StatusCode::BadDataTypeIdUnknown,
                  "opcua: no array mapping for " + std::string{dataTypeName(declared)}};
}

// ---------------------------------------------------------------------------

Result<UaVariant> toUaVariant(const Variant& value) {
    UaVariant out;
    if (value.isNull()) {
        return out;
    }

    const UA_DataType* const type = uaTypeFor(value.type());
    if (type == nullptr) {
        return Status{StatusCode::BadDataTypeIdUnknown,
                      "opcua: no UA type for " + std::string{dataTypeName(value.type())}};
    }

    // Arrays are handled per declared type, narrowing from the widened storage
    // back to the UA width - a Variant declared Int16 holding int64 storage must
    // go out as a UA Int16, or a client reading it gets a different type than
    // the server advertised.
    if (value.isArray()) {
        const std::size_t count = value.size();
        // A scoped buffer per branch, copied into the variant by
        // UA_Variant_setArrayCopy so the holder owns a single allocation that
        // UA_Variant_clear knows how to free.
        switch (value.type()) {
            case DataType::Boolean: {
                const auto* const source =
                    std::get_if<std::vector<bool>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                // vector<bool> is a bitfield, so it has no contiguous buffer to
                // hand over - it has to be materialised.
                // NOT std::vector<UA_Boolean>: UA_Boolean is `bool`, so that is
                // std::vector<bool> - a bitfield with no data() to hand over.
                // - std::array needs a compile-time size and std::vector<bool>
                // has no data(), which is the whole reason for this branch.
                // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays)
                const auto buffer = std::make_unique<UA_Boolean[]>(count);
                for (std::size_t i = 0; i < count; ++i) {
                    buffer[i] = (*source)[i];
                }
                UA_Variant_setArrayCopy(out.get(), buffer.get(), count, type);
                return out;
            }
            case DataType::SByte:
            case DataType::Int16:
            case DataType::Int32:
            case DataType::Int64: {
                const auto* const source =
                    std::get_if<std::vector<std::int64_t>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                switch (value.type()) {
                    case DataType::SByte: {
                        std::vector<UA_SByte> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_SByte>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    case DataType::Int16: {
                        std::vector<UA_Int16> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_Int16>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    case DataType::Int32: {
                        std::vector<UA_Int32> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_Int32>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    default: {
                        std::vector<UA_Int64> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = (*source)[i];
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                }
            }
            case DataType::Byte:
            case DataType::UInt16:
            case DataType::UInt32:
            case DataType::UInt64: {
                const auto* const source =
                    std::get_if<std::vector<std::uint64_t>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                switch (value.type()) {
                    case DataType::Byte: {
                        std::vector<UA_Byte> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_Byte>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    case DataType::UInt16: {
                        std::vector<UA_UInt16> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_UInt16>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    case DataType::UInt32: {
                        std::vector<UA_UInt32> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = static_cast<UA_UInt32>((*source)[i]);
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                    default: {
                        std::vector<UA_UInt64> buffer(count);
                        for (std::size_t i = 0; i < count; ++i) {
                            buffer[i] = (*source)[i];
                        }
                        UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                        return out;
                    }
                }
            }
            case DataType::Float:
            case DataType::Double: {
                const auto* const source =
                    std::get_if<std::vector<double>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                if (value.type() == DataType::Float) {
                    std::vector<UA_Float> buffer(count);
                    for (std::size_t i = 0; i < count; ++i) {
                        buffer[i] = static_cast<UA_Float>((*source)[i]);
                    }
                    UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                    return out;
                }
                UA_Variant_setArrayCopy(out.get(), source->data(), count, type);
                return out;
            }
            case DataType::String:
            case DataType::Table: {
                const auto* const source =
                    std::get_if<std::vector<std::string>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                std::vector<UA_String> buffer(count);
                for (std::size_t i = 0; i < count; ++i) {
                    buffer[i] = borrowUaString((*source)[i]);
                }
                // setArrayCopy deep-copies each UA_String, so the borrowed
                // views do not have to outlive this call.
                UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                return out;
            }
            case DataType::DateTime: {
                const auto* const source =
                    std::get_if<std::vector<Timestamp>>(&value.storage());
                if (source == nullptr) {
                    break;
                }
                std::vector<UA_DateTime> buffer(count);
                for (std::size_t i = 0; i < count; ++i) {
                    buffer[i] = toUaDateTime((*source)[i]);
                }
                UA_Variant_setArrayCopy(out.get(), buffer.data(), count, type);
                return out;
            }
            default: break;
        }
        return Status{StatusCode::BadDataTypeIdUnknown,
                      "opcua: cannot encode a " +
                          std::string{dataTypeName(value.type())} + " array"};
    }

    // Scalars. Each narrows from the widened storage to the UA width, and
    // setScalarCopy takes its own copy so nothing here has to outlive the call.
    switch (value.type()) {
        case DataType::Boolean: {
            const UA_Boolean raw = value.asBool().value_or(false);
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::SByte: {
            const auto raw = static_cast<UA_SByte>(value.asInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Byte: {
            const auto raw = static_cast<UA_Byte>(value.asUInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Int16: {
            const auto raw = static_cast<UA_Int16>(value.asInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::UInt16: {
            const auto raw = static_cast<UA_UInt16>(value.asUInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Int32: {
            const auto raw = static_cast<UA_Int32>(value.asInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::UInt32: {
            const auto raw = static_cast<UA_UInt32>(value.asUInt64().value_or(0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Int64: {
            const UA_Int64 raw = value.asInt64().value_or(0);
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::UInt64: {
            const UA_UInt64 raw = value.asUInt64().value_or(0);
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Float: {
            const auto raw = static_cast<UA_Float>(value.asDouble().value_or(0.0));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Double: {
            const UA_Double raw = value.asDouble().value_or(0.0);
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::String:
        case DataType::Table: {
            const auto text = value.asString().value_or(std::string{});
            const UA_String raw = borrowUaString(text);
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::DateTime: {
            const UA_DateTime raw =
                toUaDateTime(value.asDateTime().value_or(Timestamp{}));
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::ByteString: {
            const ByteString* const bytes = value.asByteString();
            UA_ByteString raw = UA_BYTESTRING_NULL;
            if (bytes != nullptr && !bytes->empty()) {
                raw.length = bytes->size();
                // std::byte* -> UA_Byte*: a reinterpret_cast, not a
                // const_cast. Both are single-byte objects, so the aliasing is
                // legal; the const_cast is because UA_ByteString has no const
                // form and setScalarCopy only reads it.
                // As above: UA_ByteString is not const-correct, and
                // setScalarCopy only reads it. BEGIN/END rather than NEXTLINE
                // because the statement wraps and the cast lands on its second
                // line.
                // NOLINTBEGIN(cppcoreguidelines-pro-type-const-cast)
                raw.data =
                    reinterpret_cast<UA_Byte*>(const_cast<std::byte*>(bytes->data()));
                // NOLINTEND(cppcoreguidelines-pro-type-const-cast)
            }
            UA_Variant_setScalarCopy(out.get(), &raw, type);
            return out;
        }
        case DataType::Null: break;
    }
    return Status{StatusCode::BadDataTypeIdUnknown,
                  "opcua: cannot encode " + std::string{dataTypeName(value.type())}};
}

// ---------------------------------------------------------------------------

VQT fromUaDataValue(const UA_DataValue& value) {
    VQT out;

    if (value.hasStatus) {
        out.quality = fromUaStatus(value.status);
    }

    if (value.hasValue) {
        auto decoded = fromUaVariant(value.value);
        if (decoded) {
            // the
            // analyzer cannot relate Result's operator bool to whether its
            // storage holds a value, so every checked `if (r) { *r }` in the
            // codebase looks like a read of garbage to it. Checked on the line
            // above.
            // NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign)
            out.value = std::move(*decoded);
        } else if (out.quality == StatusCode::Good) {
            // A value that arrived but could not be decoded must not be
            // reported as Good with no value - that would archive an absent
            // reading as a real one.
            out.quality = decoded.code();
        }
    }

    // A server that omits the source timestamp leaves it null, which Timestamp
    // represents as zero - and step 3's ingest substitutes the server time
    // rather than inventing one here, so that the substitution is visible in
    // one place.
    if (value.hasSourceTimestamp) {
        out.sourceTime = fromUaDateTime(value.sourceTimestamp);
    }
    if (value.hasServerTimestamp) {
        out.serverTime = fromUaDateTime(value.serverTimestamp);
    }

    return out;
}

Result<UaDataValue> toUaDataValue(const VQT& sample) {
    UaDataValue out;

    auto encoded = toUaVariant(sample.value);
    if (!encoded) {
        return encoded.status();
    }
    out->value = encoded->release();
    out->hasValue = true;

    out->status = toUaStatus(sample.quality);
    out->hasStatus = true;

    // An absent timestamp is reported as ABSENT rather than as a real instant,
    // because a client would otherwise plot it as a point.
    //
    // The test is Timestamp::hasValue(), NOT `toUaTicks() != 0`. A null
    // Timestamp is zero NANOSECONDS, and toUaTicks() adds the 1601->1970 epoch
    // offset, so a null timestamp's tick count is 116444736000000000 and the
    // zero test never fires. Caught by a unit test after this file's own
    // comment asserted the opposite.
    if (sample.sourceTime.hasValue()) {
        out->sourceTimestamp = toUaDateTime(sample.sourceTime);
        out->hasSourceTimestamp = true;
    }
    if (sample.serverTime.hasValue()) {
        out->serverTimestamp = toUaDateTime(sample.serverTime);
        out->hasServerTimestamp = true;
    }

    return out;
}

}  // namespace otgate::opcua
