#include "otgate/wire/messages.hpp"

#include <nlohmann/json.hpp>

namespace otgate::wire {
namespace {

using nlohmann::json;

// ---------------------------------------------------------------------------
// Reading helpers
// ---------------------------------------------------------------------------
//
// Every read is "if present and of the right type, else the default". That is
// the compatibility rule: an older peer that does not send a key must not make
// a newer peer fail, and a newer peer's extra keys must be ignored rather than
// rejected. Encoded once here so each message's decoder cannot forget it.

template<typename T>
[[nodiscard]] T get(const json& object, std::string_view key, T fallback) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return fallback;
    }
    // A key of the wrong type is a peer bug, not a reason to drop the frame:
    // take the default and carry on, so one malformed field does not cost a
    // whole config push.
    try {
        return it->get<T>();
    } catch (const json::exception&) {
        return fallback;
    }
}

[[nodiscard]] json fromStatus(const Status& status) {
    json out = json::object();
    out["c"] = static_cast<std::uint32_t>(status.code());
    if (!status.detail().empty()) {
        out["d"] = std::string{status.detail()};
    }
    return out;
}

[[nodiscard]] Status toStatus(const json& object) {
    if (!object.is_object()) {
        return Status::ok();
    }
    const auto code = static_cast<StatusCode>(get<std::uint32_t>(object, "c", 0));
    const auto detail = get<std::string>(object, "d", {});
    return detail.empty() ? Status{code} : Status{code, detail};
}

// --- Variant -------------------------------------------------------------
//
// Mirrors the wire codec's scalar tags so a value means the same thing
// whichever body it travels in. Written as {t: <DataType>, a: <isArray>, v:
// <payload>} rather than as a bare JSON value, because a bare JSON number
// cannot say whether it was an Int16 or a Double - and a Variant that loses its
// declared type stops round-tripping through OPC UA.

[[nodiscard]] json fromVariant(const Variant& value) {
    json out = json::object();
    out["t"] = static_cast<std::uint8_t>(value.type());
    if (value.isArray()) {
        out["a"] = true;
    }

    std::visit(
        [&out, &value](const auto& held) {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                // Null: no payload at all.
            } else if constexpr (std::is_same_v<T, Timestamp>) {
                out["v"] = held.nanoseconds();
            } else if constexpr (std::is_same_v<T, ByteString>) {
                // Base-ish: a plain array of bytes. MessagePack packs a small
                // integer array tightly, and a ByteString in a control message
                // is rare enough that the extra bytes do not matter.
                std::vector<std::uint8_t> bytes;
                bytes.reserve(held.size());
                for (const std::byte b : held) {
                    bytes.push_back(static_cast<std::uint8_t>(b));
                }
                out["v"] = bytes;
            } else if constexpr (std::is_same_v<T, std::vector<Timestamp>>) {
                std::vector<std::int64_t> nanos;
                nanos.reserve(held.size());
                for (const auto& stamp : held) {
                    nanos.push_back(stamp.nanoseconds());
                }
                out["v"] = nanos;
            } else if constexpr (std::is_same_v<T, std::vector<bool>>) {
                // std::vector<bool>'s proxy references do not convert directly.
                std::vector<std::uint8_t> flags;
                flags.reserve(held.size());
                for (const bool flag : held) {
                    flags.push_back(flag ? 1U : 0U);
                }
                out["v"] = flags;
            } else {
                out["v"] = held;
            }
            static_cast<void>(value);
        },
        value.storage());

    return out;
}

[[nodiscard]] Variant toVariant(const json& object) {
    if (!object.is_object()) {
        return Variant{};
    }
    const auto type = static_cast<DataType>(get<std::uint8_t>(object, "t", 0));
    const bool isArray = get<bool>(object, "a", false);
    const auto value = object.find("v");
    if (type == DataType::Null || value == object.end()) {
        return Variant{};
    }

    if (isArray) {
        switch (type) {
            case DataType::Boolean: {
                const auto flags = get<std::vector<std::uint8_t>>(object, "v", {});
                std::vector<bool> values;
                values.reserve(flags.size());
                for (const auto flag : flags) {
                    values.push_back(flag != 0U);
                }
                return Variant::fromBoolArray(std::move(values));
            }
            case DataType::SByte:
            case DataType::Int16:
            case DataType::Int32:
            case DataType::Int64:
                return Variant::fromInt64Array(
                    get<std::vector<std::int64_t>>(object, "v", {}), type);
            case DataType::Byte:
            case DataType::UInt16:
            case DataType::UInt32:
            case DataType::UInt64:
                return Variant::fromUInt64Array(
                    get<std::vector<std::uint64_t>>(object, "v", {}), type);
            case DataType::Float:
            case DataType::Double:
                return Variant::fromDoubleArray(get<std::vector<double>>(object, "v", {}),
                                                type);
            case DataType::String:
            case DataType::Table:
                return Variant::fromStringArray(
                    get<std::vector<std::string>>(object, "v", {}));
            case DataType::DateTime: {
                const auto nanos = get<std::vector<std::int64_t>>(object, "v", {});
                std::vector<Timestamp> values;
                values.reserve(nanos.size());
                for (const auto n : nanos) {
                    values.emplace_back(std::chrono::nanoseconds{n});
                }
                return Variant::fromDateTimeArray(std::move(values));
            }
            case DataType::ByteString:
            case DataType::Null: break;
        }
        return Variant{};
    }

    switch (type) {
        case DataType::Boolean: return Variant::fromBool(get<bool>(object, "v", false));
        case DataType::SByte: return Variant::fromSByte(get<std::int8_t>(object, "v", 0));
        case DataType::Byte: return Variant::fromByte(get<std::uint8_t>(object, "v", 0));
        case DataType::Int16:
            return Variant::fromInt16(get<std::int16_t>(object, "v", 0));
        case DataType::UInt16:
            return Variant::fromUInt16(get<std::uint16_t>(object, "v", 0));
        case DataType::Int32:
            return Variant::fromInt32(get<std::int32_t>(object, "v", 0));
        case DataType::UInt32:
            return Variant::fromUInt32(get<std::uint32_t>(object, "v", 0));
        case DataType::Int64:
            return Variant::fromInt64(get<std::int64_t>(object, "v", 0));
        case DataType::UInt64:
            return Variant::fromUInt64(get<std::uint64_t>(object, "v", 0));
        case DataType::Float: return Variant::fromFloat(get<float>(object, "v", 0.0F));
        case DataType::Double: return Variant::fromDouble(get<double>(object, "v", 0.0));
        case DataType::String:
            return Variant::fromString(get<std::string>(object, "v", {}));
        case DataType::Table:
            return Variant::fromTable(get<std::string>(object, "v", {}));
        case DataType::DateTime:
            return Variant::fromDateTime(
                Timestamp{std::chrono::nanoseconds{get<std::int64_t>(object, "v", 0)}});
        case DataType::ByteString: {
            const auto raw = get<std::vector<std::uint8_t>>(object, "v", {});
            ByteString bytes;
            bytes.reserve(raw.size());
            for (const auto b : raw) {
                bytes.push_back(static_cast<std::byte>(b));
            }
            return Variant::fromByteString(std::move(bytes));
        }
        case DataType::Null: break;
    }
    return Variant{};
}

[[nodiscard]] json fromVqt(const VQT& value) {
    json out = json::object();
    out["v"] = fromVariant(value.value);
    out["q"] = static_cast<std::uint32_t>(value.quality);
    out["s"] = value.sourceTime.nanoseconds();
    out["r"] = value.serverTime.nanoseconds();
    return out;
}

[[nodiscard]] VQT toVqt(const json& object) {
    VQT out;
    if (!object.is_object()) {
        return out;
    }
    if (const auto it = object.find("v"); it != object.end()) {
        out.value = toVariant(*it);
    }
    out.quality = static_cast<StatusCode>(get<std::uint32_t>(object, "q", 0));
    out.sourceTime =
        Timestamp{std::chrono::nanoseconds{get<std::int64_t>(object, "s", 0)}};
    out.serverTime =
        Timestamp{std::chrono::nanoseconds{get<std::int64_t>(object, "r", 0)}};
    return out;
}

// --- Object --------------------------------------------------------------

[[nodiscard]] json fromObject(const Object& object) {
    json out = json::object();
    out["id"] = object.id.value();
    out["k"] = static_cast<std::uint8_t>(object.kind);
    out["p"] = object.path.toString();
    out["pa"] = object.parent.value();

    std::vector<std::uint64_t> children;
    children.reserve(object.children.size());
    for (const auto child : object.children) {
        children.push_back(child.value());
    }
    out["ch"] = children;

    if (!object.description.empty()) {
        out["d"] = object.description;
    }

    json properties = json::object();
    for (const auto& [key, value] : object.properties) {
        properties[key] = fromVariant(value);
    }
    out["pr"] = properties;

    out["st"] = static_cast<std::uint8_t>(object.state);
    if (!object.statusDetail.empty()) {
        out["sd"] = object.statusDetail;
    }
    out["cv"] = object.configVersion;
    return out;
}

[[nodiscard]] Result<Object> toObject(const json& in) {
    if (!in.is_object()) {
        return Status{StatusCode::BadDecodingError, "config object is not a map"};
    }

    Object object;
    object.id = ObjectId{get<std::uint64_t>(in, "id", 0)};
    object.kind = static_cast<ObjectKind>(get<std::uint8_t>(in, "k", 0));

    // The path is parsed, not trusted: it is the model's primary key, and an
    // invalid one would be stored and then fail to resolve forever.
    auto path = ObjectPath::parse(get<std::string>(in, "p", {}));
    if (!path) {
        return path.status();
    }
    object.path = std::move(*path);

    object.parent = ObjectId{get<std::uint64_t>(in, "pa", 0)};
    for (const auto child : get<std::vector<std::uint64_t>>(in, "ch", {})) {
        object.children.emplace_back(child);
    }
    object.description = get<std::string>(in, "d", {});

    if (const auto properties = in.find("pr");
        properties != in.end() && properties->is_object()) {
        for (const auto& [key, value] : properties->items()) {
            object.properties.emplace(key, toVariant(value));
        }
    }

    object.state = static_cast<ObjectState>(get<std::uint8_t>(in, "st", 0));
    object.statusDetail = get<std::string>(in, "sd", {});
    object.configVersion = get<std::uint64_t>(in, "cv", 0);
    return object;
}

// --- framing of the MessagePack body ---------------------------------------

[[nodiscard]] std::vector<std::byte> pack(const json& document) {
    const auto bytes = json::to_msgpack(document);
    std::vector<std::byte> out(bytes.size());
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[i] = static_cast<std::byte>(bytes[i]);
    }
    return out;
}

[[nodiscard]] Result<json> unpack(std::span<const std::byte> body) {
    // from_msgpack throws on malformed input, and this input comes off a
    // socket. Catching here is the boundary: nothing above this sees an
    // exception from a peer's bad frame.
    try {
        std::vector<std::uint8_t> bytes(body.size());
        for (std::size_t i = 0; i < body.size(); ++i) {
            bytes[i] = static_cast<std::uint8_t>(body[i]);
        }
        auto document = json::from_msgpack(bytes);
        if (!document.is_object()) {
            return Status{StatusCode::BadDecodingError,
                          "control message body is not a map"};
        }
        return document;
    } catch (const json::exception& error) {
        return Status{StatusCode::BadDecodingError,
                      std::string{"malformed control message: "} + error.what()};
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

std::vector<std::byte> encode(const Hello& message) {
    json out = json::object();
    out["cid"] = message.connectorId;
    out["name"] = message.connectorName;
    out["ver"] = message.softwareVersion;
    out["host"] = message.hostname;

    std::vector<std::uint8_t> codecs;
    codecs.reserve(message.codecs.size());
    for (const auto codec : message.codecs) {
        codecs.push_back(static_cast<std::uint8_t>(codec));
    }
    out["codecs"] = codecs;
    out["drivers"] = message.drivers;
    out["cv"] = message.configVersion;
    out["spool"] = message.spooledSamples;
    return pack(out);
}

Result<Hello> decodeHello(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    Hello message;
    message.connectorId = get<std::string>(*document, "cid", {});
    message.connectorName = get<std::string>(*document, "name", {});
    message.softwareVersion = get<std::string>(*document, "ver", {});
    message.hostname = get<std::string>(*document, "host", {});
    for (const auto codec : get<std::vector<std::uint8_t>>(*document, "codecs", {})) {
        message.codecs.push_back(static_cast<BodyCodec>(codec));
    }
    message.drivers = get<std::vector<std::string>>(*document, "drivers", {});
    message.configVersion = get<std::uint64_t>(*document, "cv", 0);
    message.spooledSamples = get<std::uint64_t>(*document, "spool", 0);

    // The one field without a sensible default: a Connector with no stable id
    // cannot have its session resumed, and silently inventing one would make
    // every reconnect look like a new Connector and re-send its whole spool.
    if (message.connectorId.empty()) {
        return Status{StatusCode::BadDecodingError, "Hello carries no connector id"};
    }
    return message;
}

std::vector<std::byte> encode(const Welcome& message) {
    json out = json::object();
    out["sid"] = message.sessionId;
    out["ver"] = message.coreVersion;
    out["codec"] = static_cast<std::uint8_t>(message.codec);
    out["hb"] = message.heartbeatInterval.count();
    out["maxb"] = message.maxBatchSamples;
    out["ok"] = fromStatus(message.accepted);
    return pack(out);
}

Result<Welcome> decodeWelcome(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    Welcome message;
    message.sessionId = get<std::string>(*document, "sid", {});
    message.coreVersion = get<std::string>(*document, "ver", {});
    message.codec = static_cast<BodyCodec>(get<std::uint8_t>(*document, "codec", 0));
    message.heartbeatInterval =
        std::chrono::milliseconds{get<std::int64_t>(*document, "hb", 10000)};
    message.maxBatchSamples = get<std::uint32_t>(*document, "maxb", 10000);
    if (const auto it = document->find("ok"); it != document->end()) {
        message.accepted = toStatus(*it);
    }

    // A zero heartbeat or batch size would disable the heartbeat or stall the
    // data path; an absent key defaults above, but an explicit zero from a
    // buggy peer is corrected here rather than acted on.
    if (message.heartbeatInterval.count() <= 0) {
        message.heartbeatInterval = std::chrono::milliseconds{10000};
    }
    if (message.maxBatchSamples == 0) {
        message.maxBatchSamples = 10000;
    }
    return message;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

std::vector<std::byte> encode(const ApplyConfig& message) {
    json out = json::object();
    out["cv"] = message.configVersion;
    out["auth"] = message.authoritative;
    json objects = json::array();
    for (const auto& object : message.objects) {
        objects.push_back(fromObject(object));
    }
    out["objs"] = std::move(objects);
    return pack(out);
}

Result<ApplyConfig> decodeApplyConfig(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    ApplyConfig message;
    message.configVersion = get<std::uint64_t>(*document, "cv", 0);
    message.authoritative = get<bool>(*document, "auth", true);

    if (const auto objects = document->find("objs");
        objects != document->end() && objects->is_array()) {
        message.objects.reserve(objects->size());
        for (const auto& entry : *objects) {
            auto object = toObject(entry);
            if (!object) {
                // One malformed object fails the whole push. Applying the rest
                // would leave a Connector running a configuration the Core does
                // not believe it has, which is worse than refusing: the
                // configVersion would claim they agree.
                return object.status();
            }
            message.objects.push_back(std::move(*object));
        }
    }
    return message;
}

std::vector<std::byte> encode(const ConfigAck& message) {
    json out = json::object();
    out["cv"] = message.configVersion;
    out["st"] = fromStatus(message.status);
    json rejected = json::array();
    for (const auto& [id, status] : message.rejected) {
        json entry = json::object();
        entry["id"] = id.value();
        entry["st"] = fromStatus(status);
        rejected.push_back(std::move(entry));
    }
    out["rej"] = std::move(rejected);
    return pack(out);
}

Result<ConfigAck> decodeConfigAck(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    ConfigAck message;
    message.configVersion = get<std::uint64_t>(*document, "cv", 0);
    if (const auto it = document->find("st"); it != document->end()) {
        message.status = toStatus(*it);
    }
    if (const auto rejected = document->find("rej");
        rejected != document->end() && rejected->is_array()) {
        for (const auto& entry : *rejected) {
            if (!entry.is_object()) {
                continue;
            }
            const ObjectId id{get<std::uint64_t>(entry, "id", 0)};
            Status status{StatusCode::Bad};
            if (const auto it = entry.find("st"); it != entry.end()) {
                status = toStatus(*it);
            }
            message.rejected.emplace_back(id, status);
        }
    }
    return message;
}

// ---------------------------------------------------------------------------
// Acknowledgement
// ---------------------------------------------------------------------------

std::vector<std::byte> encode(const ValueBatchAck& message) {
    json out = json::object();
    out["seq"] = message.throughSequence;
    out["st"] = fromStatus(message.status);
    return pack(out);
}

Result<ValueBatchAck> decodeValueBatchAck(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    ValueBatchAck message;
    message.throughSequence = get<std::uint64_t>(*document, "seq", 0);
    if (const auto it = document->find("st"); it != document->end()) {
        message.status = toStatus(*it);
    }
    return message;
}

// ---------------------------------------------------------------------------
// Northbound operations
// ---------------------------------------------------------------------------

std::vector<std::byte> encode(const WriteRequestMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    json items = json::array();
    for (const auto& item : message.items) {
        json entry = json::object();
        entry["id"] = item.objectId.value();
        entry["v"] = fromVariant(item.value);
        items.push_back(std::move(entry));
    }
    out["items"] = std::move(items);
    return pack(out);
}

Result<WriteRequestMessage> decodeWriteRequest(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    WriteRequestMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    if (const auto items = document->find("items");
        items != document->end() && items->is_array()) {
        for (const auto& entry : *items) {
            if (!entry.is_object()) {
                continue;
            }
            WriteItem item;
            item.objectId = ObjectId{get<std::uint64_t>(entry, "id", 0)};
            if (const auto it = entry.find("v"); it != entry.end()) {
                item.value = toVariant(*it);
            }
            message.items.push_back(std::move(item));
        }
    }
    return message;
}

std::vector<std::byte> encode(const WriteResponseMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    json statuses = json::array();
    for (const auto& status : message.statuses) {
        statuses.push_back(fromStatus(status));
    }
    out["st"] = std::move(statuses);
    return pack(out);
}

Result<WriteResponseMessage> decodeWriteResponse(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    WriteResponseMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    if (const auto statuses = document->find("st");
        statuses != document->end() && statuses->is_array()) {
        for (const auto& entry : *statuses) {
            message.statuses.push_back(toStatus(entry));
        }
    }
    return message;
}

std::vector<std::byte> encode(const ReadRequestMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    std::vector<std::uint64_t> ids;
    ids.reserve(message.objectIds.size());
    for (const auto id : message.objectIds) {
        ids.push_back(id.value());
    }
    out["ids"] = ids;
    return pack(out);
}

Result<ReadRequestMessage> decodeReadRequest(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    ReadRequestMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    for (const auto id : get<std::vector<std::uint64_t>>(*document, "ids", {})) {
        message.objectIds.emplace_back(id);
    }
    return message;
}

std::vector<std::byte> encode(const ReadResponseMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    out["st"] = fromStatus(message.status);
    json values = json::array();
    for (const auto& value : message.values) {
        values.push_back(fromVqt(value));
    }
    out["vals"] = std::move(values);
    return pack(out);
}

Result<ReadResponseMessage> decodeReadResponse(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    ReadResponseMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    if (const auto it = document->find("st"); it != document->end()) {
        message.status = toStatus(*it);
    }
    if (const auto values = document->find("vals");
        values != document->end() && values->is_array()) {
        for (const auto& entry : *values) {
            message.values.push_back(toVqt(entry));
        }
    }
    return message;
}

std::vector<std::byte> encode(const BrowseRequestMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    out["ds"] = message.datasourceId.value();
    out["parent"] = message.parentAddress;
    out["cur"] = message.cursor;
    return pack(out);
}

Result<BrowseRequestMessage> decodeBrowseRequest(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    BrowseRequestMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    message.datasourceId = ObjectId{get<std::uint64_t>(*document, "ds", 0)};
    message.parentAddress = get<std::string>(*document, "parent", {});
    message.cursor = get<std::string>(*document, "cur", {});
    return message;
}

std::vector<std::byte> encode(const BrowseResponseMessage& message) {
    json out = json::object();
    out["rid"] = message.requestId;
    out["st"] = fromStatus(message.status);
    out["cur"] = message.nextCursor;
    json nodes = json::array();
    for (const auto& node : message.nodes) {
        json entry = json::object();
        entry["a"] = node.address;
        entry["n"] = node.name;
        entry["t"] = static_cast<std::uint8_t>(node.type);
        entry["c"] = node.hasChildren;
        entry["v"] = node.isValue;
        entry["w"] = node.writable;
        nodes.push_back(std::move(entry));
    }
    out["nodes"] = std::move(nodes);
    return pack(out);
}

Result<BrowseResponseMessage> decodeBrowseResponse(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    BrowseResponseMessage message;
    message.requestId = get<std::uint64_t>(*document, "rid", 0);
    message.nextCursor = get<std::string>(*document, "cur", {});
    if (const auto it = document->find("st"); it != document->end()) {
        message.status = toStatus(*it);
    }
    if (const auto nodes = document->find("nodes");
        nodes != document->end() && nodes->is_array()) {
        for (const auto& entry : *nodes) {
            if (!entry.is_object()) {
                continue;
            }
            BrowsedNode node;
            node.address = get<std::string>(entry, "a", {});
            node.name = get<std::string>(entry, "n", {});
            node.type = static_cast<DataType>(get<std::uint8_t>(entry, "t", 0));
            node.hasChildren = get<bool>(entry, "c", false);
            node.isValue = get<bool>(entry, "v", false);
            node.writable = get<bool>(entry, "w", false);
            message.nodes.push_back(std::move(node));
        }
    }
    return message;
}

// ---------------------------------------------------------------------------
// Liveness
// ---------------------------------------------------------------------------

std::vector<std::byte> encode(const Ping& message) {
    json out = json::object();
    out["tok"] = message.token;
    out["t"] = message.sentAt.nanoseconds();
    return pack(out);
}

Result<Ping> decodePing(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    Ping message;
    message.token = get<std::uint64_t>(*document, "tok", 0);
    message.sentAt =
        Timestamp{std::chrono::nanoseconds{get<std::int64_t>(*document, "t", 0)}};
    return message;
}

std::vector<std::byte> encode(const Pong& message) {
    json out = json::object();
    out["tok"] = message.token;
    out["t"] = message.sentAt.nanoseconds();
    out["r"] = message.repliedAt.nanoseconds();
    return pack(out);
}

Result<Pong> decodePong(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    Pong message;
    message.token = get<std::uint64_t>(*document, "tok", 0);
    message.sentAt =
        Timestamp{std::chrono::nanoseconds{get<std::int64_t>(*document, "t", 0)}};
    message.repliedAt =
        Timestamp{std::chrono::nanoseconds{get<std::int64_t>(*document, "r", 0)}};
    return message;
}

std::vector<std::byte> encode(const Bye& message) {
    json out = json::object();
    out["st"] = fromStatus(message.reason);
    out["rc"] = message.reconnecting;
    return pack(out);
}

Result<Bye> decodeBye(std::span<const std::byte> body) {
    const auto document = unpack(body);
    if (!document) {
        return document.status();
    }
    Bye message;
    if (const auto it = document->find("st"); it != document->end()) {
        message.reason = toStatus(*it);
    }
    message.reconnecting = get<bool>(*document, "rc", false);
    return message;
}

}  // namespace otgate::wire
