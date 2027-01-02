#include "bson_codec.hpp"

#include <bit>
#include <cstring>
#include <optional>
#include <variant>
#include <vector>

#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>

namespace otgate::repository::codec {
namespace {

using namespace std::string_view_literals;

using bsoncxx::builder::basic::kvp;
using bsoncxx::builder::basic::make_document;
using bsoncxx::builder::basic::sub_array;
using bsoncxx::builder::basic::sub_document;

/// UInt64 values above int64's maximum have no BSON representation that is both
/// exact and numeric: double loses precision above 2^53 and decimal128 would
/// make every read go through a string conversion. Storing the bit pattern in
/// an int64 is exact, and the declared type in the envelope says how to read it
/// back, so a 64-bit counter that has wrapped past 2^63 survives the round trip
/// instead of quietly becoming a different number.
[[nodiscard]] std::int64_t toStoredInt(std::uint64_t value) {
    return std::bit_cast<std::int64_t>(value);
}

[[nodiscard]] std::uint64_t fromStoredInt(std::int64_t value) {
    return std::bit_cast<std::uint64_t>(value);
}

[[nodiscard]] Status decodingError(std::string what) {
    return Status{StatusCode::BadDecodingError, std::move(what)};
}

/// Fetch an element, or nullopt when absent. A missing field is not an error at
/// this level - several are genuinely optional - so the caller decides.
[[nodiscard]] std::optional<bsoncxx::document::element> fieldOf(
    const bsoncxx::document::view& doc, std::string_view key) {
    const auto element = doc[key];
    if (!element) {
        return std::nullopt;
    }
    return element;
}

/// Templated on the element type: in bsoncxx an array element is NOT publicly
/// derived from a document element, so one overload cannot serve both.
template<typename Element>
[[nodiscard]] Result<std::int64_t> readInt(const Element& element, std::string_view key) {
    switch (element.type()) {
        case bsoncxx::type::k_int32:
            return static_cast<std::int64_t>(element.get_int32());
        case bsoncxx::type::k_int64: return element.get_int64().value;
        default:
            return decodingError("field '" + std::string{key} + "' is not an integer");
    }
}

template<typename Element>
[[nodiscard]] Result<std::string> readString(const Element& element,
                                             std::string_view key) {
    if (element.type() != bsoncxx::type::k_string) {
        return decodingError("field '" + std::string{key} + "' is not a string");
    }
    return std::string{element.get_string().value};
}

/// Append the value half of a Variant envelope.
///
/// Templated on the builder so the same code serves a standalone envelope
/// document and one nested inside another document.
template<typename Builder>
void appendValue(Builder& doc, const Variant& variant) {
    std::visit(
        [&doc](const auto& held) {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                // Nothing: a null Variant writes no value field at all, so
                // "no value" never reads back as a zero.
            } else if constexpr (std::is_same_v<T, bool> ||
                                 std::is_same_v<T, std::int64_t> ||
                                 std::is_same_v<T, double> ||
                                 std::is_same_v<T, std::string>) {
                // BSON has a native type for each of these, so the value goes in
                // as-is and the declared type in `dt` is what distinguishes, say,
                // Int16 from Int32 on the way back.
                doc.append(kvp(field::kValue, held));
            } else if constexpr (std::is_same_v<T, std::uint64_t>) {
                doc.append(kvp(field::kValue, toStoredInt(held)));
            } else if constexpr (std::is_same_v<T, Timestamp>) {
                doc.append(kvp(field::kValue, [&held](sub_document stamp) {
                    stamp.append(kvp("ms"sv, held.toBsonMillis()));
                    stamp.append(kvp("ns"sv, held.subMillisecondNanos()));
                }));
            } else if constexpr (std::is_same_v<T, ByteString>) {
                doc.append(kvp(
                    field::kValue,
                    bsoncxx::types::b_binary{
                        bsoncxx::binary_sub_type::k_binary,
                        static_cast<std::uint32_t>(held.size()),
                        reinterpret_cast<
                            const std::
                                uint8_t*>(  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                            held.data())}));
            } else if constexpr (std::is_same_v<T, std::vector<bool>>) {
                doc.append(kvp(field::kValue, [&held](sub_array array) {
                    for (const bool v : held) {
                        array.append(v);
                    }
                }));
            } else if constexpr (std::is_same_v<T, std::vector<std::uint64_t>>) {
                doc.append(kvp(field::kValue, [&held](sub_array array) {
                    for (const std::uint64_t v : held) {
                        array.append(toStoredInt(v));
                    }
                }));
            } else if constexpr (std::is_same_v<T, std::vector<Timestamp>>) {
                doc.append(kvp(field::kValue, [&held](sub_array array) {
                    for (const Timestamp v : held) {
                        array.append([&v](sub_document stamp) {
                            stamp.append(kvp("ms"sv, v.toBsonMillis()));
                            stamp.append(kvp("ns"sv, v.subMillisecondNanos()));
                        });
                    }
                }));
            } else {
                // int64, double and string arrays all append natively.
                doc.append(kvp(field::kValue, [&held](sub_array array) {
                    for (const auto& v : held) {
                        array.append(v);
                    }
                }));
            }
        },
        variant.storage());
}

[[nodiscard]] Timestamp readStampSubdoc(const bsoncxx::document::view& doc) {
    const auto ms = doc["ms"];
    const auto ns = doc["ns"];
    const std::int64_t millis =
        ms && ms.type() == bsoncxx::type::k_int64 ? ms.get_int64().value : 0;
    const std::int32_t nanos =
        ns && ns.type() == bsoncxx::type::k_int32 ? ns.get_int32().value : 0;
    return Timestamp::fromBsonMillis(millis, nanos);
}

/// Rebuild the widened storage for @p declared from the stored BSON value.
[[nodiscard]] Result<Variant::Storage> decodeStorage(
    const bsoncxx::document::element& element, DataType declared,
    bool isArray) {  // NOLINT(readability-function-cognitive-complexity)
    if (!isArray) {
        switch (declared) {
            case DataType::Boolean:
                if (element.type() != bsoncxx::type::k_bool) {
                    return decodingError("Boolean variant is not a BSON bool");
                }
                return Variant::Storage{element.get_bool().value};

            case DataType::SByte:
            case DataType::Int16:
            case DataType::Int32:
            case DataType::Int64: {
                auto value = readInt(element, field::kValue);
                if (!value) {
                    return value.status();
                }
                return Variant::Storage{*value};
            }

            case DataType::Byte:
            case DataType::UInt16:
            case DataType::UInt32:
            case DataType::UInt64: {
                auto value = readInt(element, field::kValue);
                if (!value) {
                    return value.status();
                }
                return Variant::Storage{fromStoredInt(*value)};
            }

            case DataType::Float:
            case DataType::Double:
                if (element.type() != bsoncxx::type::k_double) {
                    return decodingError("floating-point variant is not a BSON double");
                }
                return Variant::Storage{element.get_double().value};

            case DataType::String:
            case DataType::Table: {
                auto value = readString(element, field::kValue);
                if (!value) {
                    return value.status();
                }
                return Variant::Storage{*std::move(value)};
            }

            case DataType::DateTime:
                if (element.type() != bsoncxx::type::k_document) {
                    return decodingError("DateTime variant is not a sub-document");
                }
                return Variant::Storage{readStampSubdoc(element.get_document().value)};

            case DataType::ByteString: {
                if (element.type() != bsoncxx::type::k_binary) {
                    return decodingError("ByteString variant is not BSON binary");
                }
                const auto binary = element.get_binary();
                ByteString bytes(binary.size);
                if (binary.size > 0) {
                    std::memcpy(bytes.data(), binary.bytes, binary.size);
                }
                return Variant::Storage{std::move(bytes)};
            }

            case DataType::Null: return Variant::Storage{};
        }
        return decodingError("unknown declared data type");
    }

    if (element.type() != bsoncxx::type::k_array) {
        return decodingError("array variant is not a BSON array");
    }
    const auto array = element.get_array().value;

    switch (declared) {
        case DataType::Boolean: {
            std::vector<bool> values;
            for (const auto& item : array) {
                if (item.type() != bsoncxx::type::k_bool) {
                    return decodingError("Boolean[] contains a non-bool element");
                }
                values.push_back(item.get_bool().value);
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::SByte:
        case DataType::Int16:
        case DataType::Int32:
        case DataType::Int64: {
            std::vector<std::int64_t> values;
            for (const auto& item : array) {
                auto value = readInt(item, field::kValue);
                if (!value) {
                    return value.status();
                }
                values.push_back(*value);
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::Byte:
        case DataType::UInt16:
        case DataType::UInt32:
        case DataType::UInt64: {
            std::vector<std::uint64_t> values;
            for (const auto& item : array) {
                auto value = readInt(item, field::kValue);
                if (!value) {
                    return value.status();
                }
                values.push_back(fromStoredInt(*value));
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::Float:
        case DataType::Double: {
            std::vector<double> values;
            for (const auto& item : array) {
                if (item.type() != bsoncxx::type::k_double) {
                    return decodingError("Double[] contains a non-double element");
                }
                values.push_back(item.get_double().value);
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::String:
        case DataType::Table: {
            std::vector<std::string> values;
            for (const auto& item : array) {
                auto value = readString(item, field::kValue);
                if (!value) {
                    return value.status();
                }
                values.push_back(*std::move(value));
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::DateTime: {
            std::vector<Timestamp> values;
            for (const auto& item : array) {
                if (item.type() != bsoncxx::type::k_document) {
                    return decodingError("DateTime[] contains a non-document element");
                }
                values.push_back(readStampSubdoc(item.get_document().value));
            }
            return Variant::Storage{std::move(values)};
        }
        case DataType::ByteString:
        case DataType::Null: break;
    }
    return decodingError("data type does not support arrays");
}

}  // namespace

// ---------------------------------------------------------------------------
// Timestamps
// ---------------------------------------------------------------------------

void appendTimestamp(sub_document& builder, std::string_view dateKey,
                     std::string_view nanosKey, Timestamp stamp) {
    if (stamp.isNone()) {
        // Writing neither field keeps "no source time" distinguishable from the
        // epoch after a round trip, which a default-zero Date would not.
        return;
    }
    builder.append(kvp(dateKey, bsoncxx::types::b_date{
                                    std::chrono::milliseconds{stamp.toBsonMillis()}}));
    if (const auto nanos = stamp.subMillisecondNanos(); nanos != 0) {
        builder.append(kvp(nanosKey, nanos));
    }
}

Timestamp readTimestamp(const bsoncxx::document::view& doc, std::string_view dateKey,
                        std::string_view nanosKey) {
    const auto date = doc[dateKey];
    if (!date || date.type() != bsoncxx::type::k_date) {
        return Timestamp::none();
    }
    const auto millis = date.get_date().to_int64();
    std::int32_t nanos = 0;
    if (const auto remainder = doc[nanosKey];
        remainder && remainder.type() == bsoncxx::type::k_int32) {
        nanos = remainder.get_int32().value;
    }
    return Timestamp::fromBsonMillis(millis, nanos);
}

// ---------------------------------------------------------------------------
// Variant
// ---------------------------------------------------------------------------

bsoncxx::document::value encodeVariant(const Variant& value) {
    bsoncxx::builder::basic::document builder;
    builder.append(kvp(field::kType, static_cast<std::int32_t>(value.type())));
    if (value.isArray()) {
        // Only written when true: the flag costs bytes in every stored property
        // and every archived value, and absent means scalar.
        builder.append(kvp(field::kIsArray, true));
    }
    appendValue(builder, value);
    return builder.extract();
}

Result<Variant> decodeVariant(const bsoncxx::document::view& doc) {
    const auto typeField = fieldOf(doc, field::kType);
    if (!typeField) {
        return decodingError("variant envelope has no declared type");
    }
    auto typeNumber = readInt(*typeField, field::kType);
    if (!typeNumber) {
        return typeNumber.status();
    }
    const auto declared = static_cast<DataType>(*typeNumber);

    bool isArray = false;
    if (const auto arrayField = doc[field::kIsArray];
        arrayField && arrayField.type() == bsoncxx::type::k_bool) {
        isArray = arrayField.get_bool().value;
    }

    const auto valueField = fieldOf(doc, field::kValue);
    if (!valueField) {
        if (declared != DataType::Null) {
            return decodingError("variant declares a type but carries no value");
        }
        return Variant{};
    }
    if (declared == DataType::Null) {
        return decodingError("null variant carries a value");
    }

    auto storage = decodeStorage(*valueField, declared, isArray);
    if (!storage) {
        return storage.status();
    }
    // Variant::make re-checks that the value fits the declared width, so a
    // document edited outside the gateway cannot inject a UInt16 of 70000.
    return Variant::make(declared, *std::move(storage));
}

// ---------------------------------------------------------------------------
// History samples
// ---------------------------------------------------------------------------

bsoncxx::document::value encodeSampleId(const HistorySample& sample) {
    return make_document(kvp(field::kId, [&sample](sub_document id) {
        id.append(
            kvp(field::kObject, static_cast<std::int64_t>(sample.objectId.value())));
        appendTimestamp(id, field::kTime, field::kTimeNanos, sample.vqt.sourceTime);
    }));
}

bsoncxx::document::value encodeSample(const HistorySample& sample) {
    return make_document(
        kvp(field::kId,
            [&sample](sub_document id) {
                id.append(kvp(field::kObject,
                              static_cast<std::int64_t>(sample.objectId.value())));
                appendTimestamp(id, field::kTime, field::kTimeNanos,
                                sample.vqt.sourceTime);
            }),
        kvp(field::kQuality,
            static_cast<std::int64_t>(static_cast<std::uint32_t>(sample.vqt.quality))),
        kvp(field::kValue, encodeVariant(sample.vqt.value)),
        kvp(field::kServerTime, [&sample](sub_document stamp) {
            appendTimestamp(stamp, "d", "n", sample.vqt.serverTime);
        }));
}

Result<HistorySample> decodeSample(const bsoncxx::document::view& doc) {
    const auto idField = fieldOf(doc, field::kId);
    if (!idField || idField->type() != bsoncxx::type::k_document) {
        return decodingError("history document has no composite _id");
    }
    const auto id = idField->get_document().value;

    const auto objectField = fieldOf(id, field::kObject);
    if (!objectField) {
        return decodingError("history _id has no object id");
    }
    auto objectNumber = readInt(*objectField, field::kObject);
    if (!objectNumber) {
        return objectNumber.status();
    }

    HistorySample sample;
    sample.objectId = ObjectId{static_cast<ObjectId::value_type>(*objectNumber)};
    sample.vqt.sourceTime = readTimestamp(id, field::kTime, field::kTimeNanos);

    if (const auto quality = doc[field::kQuality]) {
        auto code = readInt(quality, field::kQuality);
        if (!code) {
            return code.status();
        }
        sample.vqt.quality = static_cast<StatusCode>(static_cast<std::uint32_t>(*code));
    }

    if (const auto value = doc[field::kValue];
        value && value.type() == bsoncxx::type::k_document) {
        auto decoded = decodeVariant(value.get_document().value);
        if (!decoded) {
            return decoded.status();
        }
        sample.vqt.value = *std::move(decoded);
    }

    if (const auto server = doc[field::kServerTime];
        server && server.type() == bsoncxx::type::k_document) {
        sample.vqt.serverTime = readTimestamp(server.get_document().value, "d", "n");
    }

    return sample;
}

// ---------------------------------------------------------------------------
// Objects
// ---------------------------------------------------------------------------

bsoncxx::document::value encodeObject(const Object& object) {
    return make_document(
        kvp(field::kId, static_cast<std::int64_t>(object.id.value())),
        kvp(field::kKind, objectKindName(object.kind)),
        kvp(field::kPath, object.path.toString()),
        // The segment array is what makes a subtree query an index scan rather
        // than a regex over every path in the model.
        kvp(field::kSegments,
            [&object](sub_array array) {
                for (const auto& segment : object.path.segments()) {
                    array.append(segment);
                }
            }),
        kvp(field::kDepth, static_cast<std::int32_t>(object.path.depth())),
        kvp(field::kParent, static_cast<std::int64_t>(object.parent.value())),
        kvp(field::kDescription, object.description),
        kvp(field::kProperties,
            [&object](sub_document props) {
                for (const auto& [key, value] : object.properties) {
                    props.append(kvp(key, encodeVariant(value)));
                }
            }),
        kvp(field::kState, objectStateName(object.state)),
        kvp(field::kStatusDetail, object.statusDetail),
        kvp(field::kConfigVersion, static_cast<std::int64_t>(object.configVersion)),
        // Denormalised so "every archivable tag" is one indexed predicate
        // instead of a kind list the query layer has to keep in step with
        // isArchivable().
        kvp(field::kArchivable, object.isArchivable()));
}

Result<Object> decodeObject(const bsoncxx::document::view& doc) {
    Object object;

    const auto idField = fieldOf(doc, field::kId);
    if (!idField) {
        return decodingError("model document has no _id");
    }
    auto idNumber = readInt(*idField, field::kId);
    if (!idNumber) {
        return idNumber.status();
    }
    object.id = ObjectId{static_cast<ObjectId::value_type>(*idNumber)};

    const auto kindField = fieldOf(doc, field::kKind);
    if (!kindField) {
        return decodingError("model document has no kind");
    }
    auto kindName = readString(*kindField, field::kKind);
    if (!kindName) {
        return kindName.status();
    }
    const auto kind = parseObjectKind(*kindName);
    if (!kind) {
        // Refusing is deliberate. Defaulting an unrecognised kind to Folder
        // would make a model written by a newer version load as a silently
        // different tree.
        return decodingError("unknown object kind '" + *kindName + "'");
    }
    object.kind = *kind;

    const auto pathField = fieldOf(doc, field::kPath);
    if (!pathField) {
        return decodingError("model document has no path");
    }
    auto pathText = readString(*pathField, field::kPath);
    if (!pathText) {
        return pathText.status();
    }
    auto path = ObjectPath::parse(*pathText);
    if (!path) {
        return path.status();
    }
    object.path = *std::move(path);

    if (const auto parent = doc[field::kParent]) {
        auto parentNumber = readInt(parent, field::kParent);
        if (!parentNumber) {
            return parentNumber.status();
        }
        object.parent = ObjectId{static_cast<ObjectId::value_type>(*parentNumber)};
    }

    if (const auto description = doc[field::kDescription];
        description && description.type() == bsoncxx::type::k_string) {
        object.description = std::string{description.get_string().value};
    }

    if (const auto props = doc[field::kProperties];
        props && props.type() == bsoncxx::type::k_document) {
        for (const auto& element : props.get_document().value) {
            if (element.type() != bsoncxx::type::k_document) {
                return decodingError("property '" + std::string{element.key()} +
                                     "' is not a variant envelope");
            }
            auto value = decodeVariant(element.get_document().value);
            if (!value) {
                return value.status().withDetail(
                    "property '" + std::string{element.key()} +
                    "': " + std::string{value.status().detail()});
            }
            object.properties.emplace(std::string{element.key()}, *std::move(value));
        }
    }

    if (const auto state = doc[field::kState];
        state && state.type() == bsoncxx::type::k_string) {
        const std::string_view name = state.get_string().value;
        for (const auto candidate :
             {ObjectState::Disabled, ObjectState::Initialising, ObjectState::Operational,
              ObjectState::Degraded, ObjectState::Faulted}) {
            if (objectStateName(candidate) == name) {
                object.state = candidate;
                break;
            }
        }
    }

    if (const auto detail = doc[field::kStatusDetail];
        detail && detail.type() == bsoncxx::type::k_string) {
        object.statusDetail = std::string{detail.get_string().value};
    }

    if (const auto version = doc[field::kConfigVersion]) {
        auto versionNumber = readInt(version, field::kConfigVersion);
        if (!versionNumber) {
            return versionNumber.status();
        }
        object.configVersion = static_cast<std::uint64_t>(*versionNumber);
    }

    return object;
}

}  // namespace otgate::repository::codec
