// Translation between the C ABI (abi.h) and the C++ interface (driver.hpp).
//
// This is the only place the two worlds touch. Every conversion is here rather
// than spread through the shim and the registry, because the two directions
// must agree exactly: an asymmetry - a type encoded one way and decoded another
// - would survive every test that only ever goes one way, and then silently
// change a tag's value in production.
//
// Public, not internal, because OTGATE_DRIVER_EXPORT (a public header) expands
// into code that calls these, so a driver module compiles them too.
//
// On the OUT lifetime rule from abi.h - driver-returned data stays valid until
// the next call on the same instance - the `Storage` types here own that
// backing store. A shim keeps one per instance and overwrites it per call.

#ifndef OTGATE_DRIVER_ABI_CONVERT_HPP
#define OTGATE_DRIVER_ABI_CONVERT_HPP

#include <cstddef>
#include <deque>
#include <string>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/driver/abi.h"
#include "otgate/driver/driver.hpp"
#include "otgate/model/variant.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate::driver::abi {

// ---------------------------------------------------------------------------
// Trivial pieces
// ---------------------------------------------------------------------------

/// Borrowed view over a std::string. The string must outlive the view.
[[nodiscard]] inline otgate_str view(std::string_view text) noexcept {
    return otgate_str{text.data(), text.size()};
}

[[nodiscard]] inline std::string_view toStringView(otgate_str s) noexcept {
    return s.data == nullptr ? std::string_view{} : std::string_view{s.data, s.len};
}

[[nodiscard]] inline std::string toString(otgate_str s) {
    return std::string{toStringView(s)};
}

[[nodiscard]] DataType toDataType(otgate_data_type type) noexcept;
[[nodiscard]] otgate_data_type fromDataType(DataType type) noexcept;

[[nodiscard]] ConnectionState toConnectionState(otgate_connection_state state) noexcept;
[[nodiscard]] otgate_connection_state fromConnectionState(ConnectionState state) noexcept;

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

/// The detail string is borrowed, so the caller supplies storage that outlives
/// the ABI call. Passing a temporary here is the mistake this signature is
/// shaped to prevent.
[[nodiscard]] otgate_status fromStatus(const Status& status, std::string& detailStore);

[[nodiscard]] Status toStatus(const otgate_status& status);

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

/// Backing store for one or more converted values.
///
/// An otgate_value's strings and nested array elements point into here. A
/// deque, not a vector, because element addresses must not move as more values
/// are appended - a vector reallocation would dangle every otgate_str already
/// handed out in the same batch.
class ValueStorage {
public:
    void clear() noexcept;

    /// Convert @p variant, parking anything it needs to borrow in this store.
    [[nodiscard]] otgate_value encode(const Variant& variant);

    /// Convert a VQT, including its value.
    [[nodiscard]] otgate_vqt encode(const VQT& vqt);

    /// Convert a batch, returning a contiguous array valid until clear().
    [[nodiscard]] std::span<const otgate_vqt> encodeBatch(std::span<const VQT> values);

    /// Node refs for a subscription callback, likewise.
    [[nodiscard]] std::span<const otgate_node_ref> encodeNodes(
        std::span<const NodeRef> nodes);

private:
    std::deque<std::string> strings_;
    std::deque<std::vector<otgate_value>> arrays_;
    std::vector<otgate_vqt> batch_;
    std::vector<otgate_node_ref> nodes_;
};

/// Decode. Copies, so the result is independent of the ABI buffers.
[[nodiscard]] Variant decode(const otgate_value& value);
[[nodiscard]] VQT decode(const otgate_vqt& vqt);

[[nodiscard]] inline NodeRef decode(const otgate_node_ref& node) {
    return NodeRef{toString(node.address), node.handle};
}

// ---------------------------------------------------------------------------
// Call payloads
// ---------------------------------------------------------------------------

[[nodiscard]] ConnectionConfig decode(const otgate_connection_config& config);

/// Backing store for an encoded ConnectionConfig.
struct ConnectionConfigStorage {
    std::string endpoint;
    std::vector<std::string> keys;
    std::vector<std::string> values;
    std::vector<otgate_kv> settings;

    [[nodiscard]] otgate_connection_config encode(const ConnectionConfig& config);
};

[[nodiscard]] SubscribeOptions decode(const otgate_subscribe_options& options);
[[nodiscard]] otgate_subscribe_options encode(const SubscribeOptions& options);

/// Backing store for an encoded BrowsePage. Satisfies the OUT lifetime rule:
/// the shim holds one per instance and clears it on the next browse or on
/// release_browse_page.
class BrowsePageStorage {
public:
    void clear() noexcept;
    [[nodiscard]] otgate_browse_page encode(const BrowsePage& page);

private:
    std::deque<std::string> strings_;
    std::vector<otgate_browse_entry> entries_;
    std::string cursor_;
};

[[nodiscard]] BrowsePage decode(const otgate_browse_page& page);

/// Backing store for encoded node refs and write requests on the host side.
struct NodeRefStorage {
    std::vector<otgate_node_ref> refs;
    [[nodiscard]] std::span<const otgate_node_ref> encode(std::span<const NodeRef> nodes);
};

struct WriteRequestStorage {
    ValueStorage values;
    std::vector<otgate_write_request> requests;
    [[nodiscard]] std::span<const otgate_write_request> encode(
        std::span<const WriteRequest> source);
};

// ---------------------------------------------------------------------------
// Capabilities
// ---------------------------------------------------------------------------

/// Whether the vtable actually provides every entry point its declared
/// capabilities require. Checked once at load: a module advertising
/// OTGATE_CAP_WRITE with a null write pointer would otherwise crash on the
/// first setpoint from SAP, which is the worst possible moment to find out.
[[nodiscard]] Status validateDescriptor(const otgate_driver_descriptor& descriptor);

}  // namespace otgate::driver::abi

#endif  // OTGATE_DRIVER_ABI_CONVERT_HPP
