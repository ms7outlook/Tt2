#include "otgate/driver/abi_convert.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <utility>

namespace otgate::driver::abi {
namespace {

/// Nanoseconds since the epoch, with zero meaning "no timestamp" on both sides.
[[nodiscard]] std::int64_t timestampToNanos(const Timestamp& stamp) noexcept {
    return stamp.hasValue() ? stamp.nanoseconds() : 0;
}

[[nodiscard]] Timestamp nanosToTimestamp(std::int64_t nanos) noexcept {
    return nanos == 0 ? Timestamp::none() : Timestamp{std::chrono::nanoseconds{nanos}};
}

}  // namespace

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

DataType toDataType(otgate_data_type type) noexcept {
    switch (type) {
        case OTGATE_DT_BOOLEAN: return DataType::Boolean;
        case OTGATE_DT_SBYTE: return DataType::SByte;
        case OTGATE_DT_BYTE: return DataType::Byte;
        case OTGATE_DT_INT16: return DataType::Int16;
        case OTGATE_DT_UINT16: return DataType::UInt16;
        case OTGATE_DT_INT32: return DataType::Int32;
        case OTGATE_DT_UINT32: return DataType::UInt32;
        case OTGATE_DT_INT64: return DataType::Int64;
        case OTGATE_DT_UINT64: return DataType::UInt64;
        case OTGATE_DT_FLOAT: return DataType::Float;
        case OTGATE_DT_DOUBLE: return DataType::Double;
        case OTGATE_DT_STRING: return DataType::String;
        case OTGATE_DT_DATETIME: return DataType::DateTime;
        case OTGATE_DT_BYTESTRING: return DataType::ByteString;
        case OTGATE_DT_TABLE: return DataType::Table;
        case OTGATE_DT_NULL: break;
    }
    // An unknown number from a newer module decodes as Null rather than as a
    // plausible wrong type: a value nobody can interpret is better than one
    // silently reinterpreted.
    return DataType::Null;
}

otgate_data_type fromDataType(DataType type) noexcept {
    switch (type) {
        case DataType::Boolean: return OTGATE_DT_BOOLEAN;
        case DataType::SByte: return OTGATE_DT_SBYTE;
        case DataType::Byte: return OTGATE_DT_BYTE;
        case DataType::Int16: return OTGATE_DT_INT16;
        case DataType::UInt16: return OTGATE_DT_UINT16;
        case DataType::Int32: return OTGATE_DT_INT32;
        case DataType::UInt32: return OTGATE_DT_UINT32;
        case DataType::Int64: return OTGATE_DT_INT64;
        case DataType::UInt64: return OTGATE_DT_UINT64;
        case DataType::Float: return OTGATE_DT_FLOAT;
        case DataType::Double: return OTGATE_DT_DOUBLE;
        case DataType::String: return OTGATE_DT_STRING;
        case DataType::DateTime: return OTGATE_DT_DATETIME;
        case DataType::ByteString: return OTGATE_DT_BYTESTRING;
        case DataType::Table: return OTGATE_DT_TABLE;
        case DataType::Null: break;
    }
    return OTGATE_DT_NULL;
}

ConnectionState toConnectionState(otgate_connection_state state) noexcept {
    switch (state) {
        case OTGATE_CONN_CONNECTING: return ConnectionState::Connecting;
        case OTGATE_CONN_CONNECTED: return ConnectionState::Connected;
        case OTGATE_CONN_RECONNECTING: return ConnectionState::Reconnecting;
        case OTGATE_CONN_FAULTED: return ConnectionState::Faulted;
        case OTGATE_CONN_DISCONNECTED: break;
    }
    return ConnectionState::Disconnected;
}

otgate_connection_state fromConnectionState(ConnectionState state) noexcept {
    return static_cast<otgate_connection_state>(state);
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

otgate_status fromStatus(const Status& status, std::string& detailStore) {
    detailStore.assign(status.detail());
    otgate_status out{};
    out.code = static_cast<std::uint32_t>(status.code());
    out.detail = detailStore.empty() ? otgate_str{nullptr, 0} : view(detailStore);
    return out;
}

Status toStatus(const otgate_status& status) {
    const auto code = static_cast<StatusCode>(status.code);
    const auto detail = toStringView(status.detail);
    return detail.empty() ? Status{code} : Status{code, std::string{detail}};
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

void ValueStorage::clear() noexcept {
    strings_.clear();
    arrays_.clear();
    batch_.clear();
    nodes_.clear();
}

otgate_value ValueStorage::encode(const Variant& variant) {
    otgate_value out{};
    out.type = fromDataType(variant.type());
    out.is_array = variant.isArray() ? 1U : 0U;

    // Scalars of the same declared type as the array elements, so an array is
    // encoded exactly as a sequence of what a scalar would be. One encoding
    // rule, not two.
    const auto scalarOf = [this, &variant](auto&& held) -> otgate_value {
        otgate_value element{};
        element.type = fromDataType(variant.type());
        using T = std::decay_t<decltype(held)>;
        if constexpr (std::is_same_v<T, bool>) {
            element.scalar.i = held ? 1 : 0;
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
            element.scalar.i = held;
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            element.scalar.u = held;
        } else if constexpr (std::is_same_v<T, double>) {
            element.scalar.d = held;
        } else if constexpr (std::is_same_v<T, std::string>) {
            element.scalar.s = view(strings_.emplace_back(held));
        } else if constexpr (std::is_same_v<T, Timestamp>) {
            element.scalar.i = timestampToNanos(held);
        } else if constexpr (std::is_same_v<T, ByteString>) {
            // Bytes travel as a length-counted string: otgate_str is not
            // null-terminated precisely so this works for embedded zeros.
            auto& store = strings_.emplace_back();
            store.resize(held.size());
            std::ranges::transform(held, store.begin(),
                                   [](std::byte b) { return static_cast<char>(b); });
            element.scalar.s = view(store);
        }
        return element;
    };

    std::visit(
        [&](const auto& held) {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                // Null: type is already OTGATE_DT_NULL and the union stays zero.
            } else if constexpr (std::is_same_v<T, std::vector<bool>> ||
                                 std::is_same_v<T, std::vector<std::int64_t>> ||
                                 std::is_same_v<T, std::vector<std::uint64_t>> ||
                                 std::is_same_v<T, std::vector<double>> ||
                                 std::is_same_v<T, std::vector<std::string>> ||
                                 std::is_same_v<T, std::vector<Timestamp>>) {
                auto& elements = arrays_.emplace_back();
                elements.reserve(held.size());
                for (const auto& element : held) {
                    // vector<bool>'s proxy reference needs the decay.
                    elements.push_back(
                        scalarOf(static_cast<typename T::value_type>(element)));
                }
                out.items = elements.data();
                out.item_count = elements.size();
            } else {
                out = scalarOf(held);
                out.is_array = 0U;
            }
        },
        variant.storage());

    return out;
}

otgate_vqt ValueStorage::encode(const VQT& vqt) {
    otgate_vqt out{};
    out.value = encode(vqt.value);
    out.quality = static_cast<std::uint32_t>(vqt.quality);
    out.source_time_ns = timestampToNanos(vqt.sourceTime);
    out.server_time_ns = timestampToNanos(vqt.serverTime);
    return out;
}

std::span<const otgate_vqt> ValueStorage::encodeBatch(std::span<const VQT> values) {
    batch_.clear();
    batch_.reserve(values.size());
    for (const auto& value : values) {
        batch_.push_back(encode(value));
    }
    return batch_;
}

std::span<const otgate_node_ref> ValueStorage::encodeNodes(
    std::span<const NodeRef> nodes) {
    nodes_.clear();
    nodes_.reserve(nodes.size());
    for (const auto& node : nodes) {
        nodes_.push_back(
            otgate_node_ref{view(strings_.emplace_back(node.address)), node.handle});
    }
    return nodes_;
}

namespace {

/// One array element back to the native type the Variant factories expect.
template<typename T>
[[nodiscard]] std::vector<T> decodeElements(const otgate_value& value) {
    std::vector<T> out;
    out.reserve(value.item_count);
    for (std::size_t i = 0; i < value.item_count; ++i) {
        const otgate_value& element = value.items[i];
        if constexpr (std::is_same_v<T, bool>) {
            out.push_back(element.scalar.i != 0);
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
            out.push_back(element.scalar.i);
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            out.push_back(element.scalar.u);
        } else if constexpr (std::is_same_v<T, double>) {
            out.push_back(element.scalar.d);
        } else if constexpr (std::is_same_v<T, std::string>) {
            out.emplace_back(toString(element.scalar.s));
        } else if constexpr (std::is_same_v<T, Timestamp>) {
            out.push_back(nanosToTimestamp(element.scalar.i));
        }
    }
    return out;
}

}  // namespace

Variant decode(const otgate_value& value) {
    const DataType type = toDataType(value.type);
    if (type == DataType::Null) {
        return Variant{};
    }

    if (value.is_array != 0U) {
        // A declared array with a null items pointer is a malformed message, not
        // an empty array; decoding it as empty would hide the bug.
        if (value.items == nullptr && value.item_count > 0) {
            return Variant{};
        }
        switch (type) {
            case DataType::Boolean:
                return Variant::fromBoolArray(decodeElements<bool>(value));
            case DataType::SByte:
            case DataType::Int16:
            case DataType::Int32:
            case DataType::Int64:
                return Variant::fromInt64Array(decodeElements<std::int64_t>(value), type);
            case DataType::Byte:
            case DataType::UInt16:
            case DataType::UInt32:
            case DataType::UInt64:
                return Variant::fromUInt64Array(decodeElements<std::uint64_t>(value),
                                                type);
            case DataType::Float:
            case DataType::Double:
                return Variant::fromDoubleArray(decodeElements<double>(value), type);
            case DataType::String:
            case DataType::Table:
                return Variant::fromStringArray(decodeElements<std::string>(value));
            case DataType::DateTime:
                return Variant::fromDateTimeArray(decodeElements<Timestamp>(value));
            case DataType::ByteString:
            case DataType::Null: break;
        }
        return Variant{};
    }

    switch (type) {
        case DataType::Boolean: return Variant::fromBool(value.scalar.i != 0);
        case DataType::SByte:
            return Variant::fromSByte(static_cast<std::int8_t>(value.scalar.i));
        case DataType::Byte:
            return Variant::fromByte(static_cast<std::uint8_t>(value.scalar.u));
        case DataType::Int16:
            return Variant::fromInt16(static_cast<std::int16_t>(value.scalar.i));
        case DataType::UInt16:
            return Variant::fromUInt16(static_cast<std::uint16_t>(value.scalar.u));
        case DataType::Int32:
            return Variant::fromInt32(static_cast<std::int32_t>(value.scalar.i));
        case DataType::UInt32:
            return Variant::fromUInt32(static_cast<std::uint32_t>(value.scalar.u));
        case DataType::Int64: return Variant::fromInt64(value.scalar.i);
        case DataType::UInt64: return Variant::fromUInt64(value.scalar.u);
        case DataType::Float:
            return Variant::fromFloat(static_cast<float>(value.scalar.d));
        case DataType::Double: return Variant::fromDouble(value.scalar.d);
        case DataType::String: return Variant::fromString(toString(value.scalar.s));
        case DataType::Table: return Variant::fromTable(toString(value.scalar.s));
        case DataType::DateTime:
            return Variant::fromDateTime(nanosToTimestamp(value.scalar.i));
        case DataType::ByteString: {
            const auto text = toStringView(value.scalar.s);
            ByteString bytes;
            bytes.reserve(text.size());
            for (const char c : text) {
                bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
            }
            return Variant::fromByteString(std::move(bytes));
        }
        case DataType::Null: break;
    }
    return Variant{};
}

VQT decode(const otgate_vqt& vqt) {
    VQT out;
    out.value = decode(vqt.value);
    out.quality = static_cast<StatusCode>(vqt.quality);
    out.sourceTime = nanosToTimestamp(vqt.source_time_ns);
    out.serverTime = nanosToTimestamp(vqt.server_time_ns);
    return out;
}

// ---------------------------------------------------------------------------
// Call payloads
// ---------------------------------------------------------------------------

ConnectionConfig decode(const otgate_connection_config& config) {
    ConnectionConfig out;
    out.endpoint = toString(config.endpoint);
    out.timeout = std::chrono::milliseconds{config.timeout_ms};
    out.settings.reserve(config.setting_count);
    for (std::size_t i = 0; i < config.setting_count; ++i) {
        out.settings.emplace_back(toString(config.settings[i].key),
                                  toString(config.settings[i].value));
    }
    return out;
}

otgate_connection_config ConnectionConfigStorage::encode(const ConnectionConfig& config) {
    endpoint = config.endpoint;
    keys.clear();
    values.clear();
    settings.clear();
    keys.reserve(config.settings.size());
    values.reserve(config.settings.size());
    settings.reserve(config.settings.size());
    for (const auto& [key, value] : config.settings) {
        keys.push_back(key);
        values.push_back(value);
    }
    // Built in a second pass: push_back above may reallocate, and a view taken
    // during the first pass would point at freed storage.
    for (std::size_t i = 0; i < keys.size(); ++i) {
        settings.push_back(otgate_kv{view(keys[i]), view(values[i])});
    }

    otgate_connection_config out{};
    out.endpoint = view(endpoint);
    out.settings = settings.data();
    out.setting_count = settings.size();
    out.timeout_ms = static_cast<std::uint32_t>(config.timeout.count());
    return out;
}

SubscribeOptions decode(const otgate_subscribe_options& options) {
    SubscribeOptions out;
    out.publishingInterval = std::chrono::milliseconds{options.publishing_interval_ms};
    out.queueSize = options.queue_size;
    out.deadbandAbsolute = options.deadband_absolute;
    out.reportInitialValue = options.report_initial_value != 0U;
    return out;
}

otgate_subscribe_options encode(const SubscribeOptions& options) {
    otgate_subscribe_options out{};
    out.publishing_interval_ms =
        static_cast<std::uint32_t>(options.publishingInterval.count());
    out.queue_size = options.queueSize;
    out.deadband_absolute = options.deadbandAbsolute;
    out.report_initial_value = options.reportInitialValue ? 1U : 0U;
    return out;
}

void BrowsePageStorage::clear() noexcept {
    strings_.clear();
    entries_.clear();
    cursor_.clear();
}

otgate_browse_page BrowsePageStorage::encode(const BrowsePage& page) {
    clear();
    cursor_ = page.nextCursor;
    entries_.reserve(page.entries.size());
    for (const auto& entry : page.entries) {
        otgate_browse_entry out{};
        out.node = otgate_node_ref{view(strings_.emplace_back(entry.node.address)),
                                   entry.node.handle};
        out.name = view(strings_.emplace_back(entry.name));
        out.type = fromDataType(entry.type);
        out.has_children = entry.hasChildren ? 1U : 0U;
        out.is_value = entry.isValue ? 1U : 0U;
        out.writable = entry.writable ? 1U : 0U;
        entries_.push_back(out);
    }

    otgate_browse_page result{};
    result.entries = entries_.data();
    result.entry_count = entries_.size();
    result.cursor = cursor_.empty() ? otgate_str{nullptr, 0} : view(cursor_);
    return result;
}

BrowsePage decode(const otgate_browse_page& page) {
    BrowsePage out;
    out.nextCursor = toString(page.cursor);
    out.entries.reserve(page.entry_count);
    for (std::size_t i = 0; i < page.entry_count; ++i) {
        const otgate_browse_entry& entry = page.entries[i];
        out.entries.push_back(BrowseEntry{
            decode(entry.node), toString(entry.name), toDataType(entry.type),
            entry.has_children != 0U, entry.is_value != 0U, entry.writable != 0U});
    }
    return out;
}

std::span<const otgate_node_ref> NodeRefStorage::encode(std::span<const NodeRef> nodes) {
    refs.clear();
    refs.reserve(nodes.size());
    for (const auto& node : nodes) {
        // The address view borrows the caller's NodeRef, which outlives the
        // call - the host owns it for the duration.
        refs.push_back(otgate_node_ref{view(node.address), node.handle});
    }
    return refs;
}

std::span<const otgate_write_request> WriteRequestStorage::encode(
    std::span<const WriteRequest> source) {
    values.clear();
    requests.clear();
    requests.reserve(source.size());
    for (const auto& request : source) {
        requests.push_back(otgate_write_request{
            otgate_node_ref{view(request.node.address), request.node.handle},
            values.encode(request.value)});
    }
    return requests;
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

Status validateDescriptor(const otgate_driver_descriptor& descriptor) {
    if (descriptor.abi_version != OTGATE_DRIVER_ABI_VERSION) {
        return Status{StatusCode::BadNotSupported,
                      "driver ABI version " + std::to_string(descriptor.abi_version) +
                          " does not match host version " +
                          std::to_string(OTGATE_DRIVER_ABI_VERSION)};
    }
    if (descriptor.id == nullptr || *descriptor.id == '\0') {
        return Status{StatusCode::BadConfigurationError, "driver reports no id"};
    }
    if (descriptor.vtable == nullptr) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{descriptor.id} + ": no vtable"};
    }

    const otgate_driver_vtable& vt = *descriptor.vtable;
    const std::string who{descriptor.id};

    // The table must cover every entry this host calls UNCONDITIONALLY, and no
    // more.
    //
    // Requiring sizeof(otgate_driver_vtable) would reject a module built
    // against an older abi.h the moment the table grows - which is precisely
    // what vtable_size exists to prevent, and would turn every later addition
    // into a breaking change for every third-party driver already shipped. So
    // the floor is the last mandatory field, and each entry added after it is
    // checked individually at its call site, against vtable_size, before being
    // read. Reading a pointer past a short table reads whatever follows the
    // module's allocation.
    constexpr std::size_t kRequiredVtableBytes =
        offsetof(otgate_driver_vtable, release_browse_page) + sizeof(void*);
    static_assert(kRequiredVtableBytes <= sizeof(otgate_driver_vtable),
                  "the required prefix cannot be larger than the table itself");

    if (vt.vtable_size < kRequiredVtableBytes) {
        return Status{StatusCode::BadNotSupported,
                      who + ": vtable is " + std::to_string(vt.vtable_size) +
                          " bytes, host needs at least " +
                          std::to_string(kRequiredVtableBytes) +
                          " to reach every entry it calls unconditionally"};
    }

    if (vt.create == nullptr || vt.destroy == nullptr || vt.connect == nullptr ||
        vt.disconnect == nullptr || vt.state == nullptr) {
        return Status{StatusCode::BadConfigurationError,
                      who + ": missing a mandatory entry point"};
    }

    // Capability claims must be backed by code. Checked here, once, rather than
    // discovered when the first setpoint arrives from SAP.
    const auto require = [&](std::uint32_t bit, const void* fn,
                             std::string_view what) -> Status {
        if ((descriptor.capabilities & bit) != 0U && fn == nullptr) {
            return Status{StatusCode::BadConfigurationError,
                          who + ": declares " + std::string{what} +
                              " but provides no implementation"};
        }
        return Status::ok();
    };

    if (const auto s = require(OTGATE_CAP_BROWSE,
                               reinterpret_cast<const void*>(vt.browse), "browse");
        !s) {
        return s;
    }
    if (const auto s =
            require(OTGATE_CAP_POLL, reinterpret_cast<const void*>(vt.read), "poll");
        !s) {
        return s;
    }
    if (const auto s =
            require(OTGATE_CAP_WRITE, reinterpret_cast<const void*>(vt.write), "write");
        !s) {
        return s;
    }
    if (const auto s = require(OTGATE_CAP_SUBSCRIBE,
                               reinterpret_cast<const void*>(vt.subscribe), "subscribe");
        !s) {
        return s;
    }
    if ((descriptor.capabilities & OTGATE_CAP_SUBSCRIBE) != 0U &&
        vt.unsubscribe_all == nullptr) {
        return Status{StatusCode::BadConfigurationError,
                      who + ": declares subscribe but provides no unsubscribe_all"};
    }

    // A driver that can neither be polled nor subscribed to cannot produce data
    // at all, which is almost certainly a build mistake rather than an
    // intention.
    if ((descriptor.capabilities & (OTGATE_CAP_POLL | OTGATE_CAP_SUBSCRIBE)) == 0U) {
        return Status{StatusCode::BadConfigurationError,
                      who +
                          ": declares neither poll nor subscribe, so it can never "
                          "produce a value"};
    }

    return Status::ok();
}

}  // namespace otgate::driver::abi
