#include "otgate/driver/driver.hpp"

#include <algorithm>
#include <charconv>

namespace otgate::driver {

// ---------------------------------------------------------------------------
// Capabilities
// ---------------------------------------------------------------------------

std::uint32_t DriverCapabilities::toBits() const noexcept {
    std::uint32_t bits = 0;
    if (browse) {
        bits |= OTGATE_CAP_BROWSE;
    }
    if (subscribe) {
        bits |= OTGATE_CAP_SUBSCRIBE;
    }
    if (poll) {
        bits |= OTGATE_CAP_POLL;
    }
    if (write) {
        bits |= OTGATE_CAP_WRITE;
    }
    if (historyRead) {
        bits |= OTGATE_CAP_HISTORY_READ;
    }
    if (discovery) {
        bits |= OTGATE_CAP_DISCOVERY;
    }
    if (structuredTypes) {
        bits |= OTGATE_CAP_STRUCTURED_TYPES;
    }
    return bits;
}

DriverCapabilities DriverCapabilities::fromBits(std::uint32_t bits) noexcept {
    DriverCapabilities caps;
    caps.browse = (bits & OTGATE_CAP_BROWSE) != 0U;
    caps.subscribe = (bits & OTGATE_CAP_SUBSCRIBE) != 0U;
    caps.poll = (bits & OTGATE_CAP_POLL) != 0U;
    caps.write = (bits & OTGATE_CAP_WRITE) != 0U;
    caps.historyRead = (bits & OTGATE_CAP_HISTORY_READ) != 0U;
    caps.discovery = (bits & OTGATE_CAP_DISCOVERY) != 0U;
    caps.structuredTypes = (bits & OTGATE_CAP_STRUCTURED_TYPES) != 0U;
    return caps;
}

std::string_view connectionStateName(ConnectionState state) noexcept {
    switch (state) {
        case ConnectionState::Disconnected: return "Disconnected";
        case ConnectionState::Connecting: return "Connecting";
        case ConnectionState::Connected: return "Connected";
        case ConnectionState::Reconnecting: return "Reconnecting";
        case ConnectionState::Faulted: return "Faulted";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
// ConnectionConfig
// ---------------------------------------------------------------------------

std::optional<std::string_view> ConnectionConfig::setting(std::string_view key) const {
    const auto it =
        std::ranges::find(settings, key, &decltype(settings)::value_type::first);
    if (it == settings.end()) {
        return std::nullopt;
    }
    return std::string_view{it->second};
}

std::string ConnectionConfig::settingOr(std::string_view key,
                                        std::string_view fallback) const {
    const auto found = setting(key);
    return std::string{found.value_or(fallback)};
}

Result<std::int64_t> ConnectionConfig::intSetting(std::string_view key,
                                                  std::int64_t fallback) const {
    const auto found = setting(key);
    if (!found) {
        return fallback;
    }
    // A present-but-unparseable setting is an error rather than a silent
    // fallback: a mistyped port number that quietly becomes 502 sends a
    // Connector to the wrong device and looks like a network fault.
    std::int64_t parsed = 0;
    const char* begin = found->data();
    const char* end = begin + found->size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end) {
        return Status{StatusCode::BadConfigurationError, "setting '" + std::string{key} +
                                                             "' is not an integer: '" +
                                                             std::string{*found} + "'"};
    }
    return parsed;
}

Result<bool> ConnectionConfig::boolSetting(std::string_view key, bool fallback) const {
    const auto found = setting(key);
    if (!found) {
        return fallback;
    }
    std::string lowered{*found};
    std::ranges::transform(lowered, lowered.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (lowered == "true" || lowered == "1" || lowered == "yes" || lowered == "on") {
        return true;
    }
    if (lowered == "false" || lowered == "0" || lowered == "no" || lowered == "off") {
        return false;
    }
    return Status{StatusCode::BadConfigurationError, "setting '" + std::string{key} +
                                                         "' is not a boolean: '" +
                                                         std::string{*found} + "'"};
}

// ---------------------------------------------------------------------------
// Capability-gated defaults
// ---------------------------------------------------------------------------
//
// A driver implements only what it declares. These return BadNotSupported so
// that a mismatch between a declared capability and a missing override is a
// clean refusal rather than a pure-virtual call, and so the contract suite can
// detect the mismatch by calling the method and seeing this exact code.

Result<BrowsePage> IDriver::browse(const NodeRef& /*parent*/,
                                   const BrowseCursor& /*cursor*/) {
    return Status{StatusCode::BadNotSupported, "driver does not support browsing"};
}

Result<std::vector<VQT>> IDriver::read(std::span<const NodeRef> /*nodes*/) {
    return Status{StatusCode::BadNotSupported, "driver does not support polling"};
}

Result<std::vector<Status>> IDriver::write(std::span<const WriteRequest> /*requests*/) {
    return Status{StatusCode::BadNotSupported, "driver does not support writing"};
}

Status IDriver::subscribe(std::span<const NodeRef> /*nodes*/,
                          const SubscribeOptions& /*options*/,
                          // NOLINTNEXTLINE(performance-unnecessary-value-param)
                          DataCallback /*callback*/) {
    // By value because the INTERFACE takes it by value: a driver that
    // subscribes moves the callback into its own state. That these default
    // implementations ignore it does not make a const reference right here -
    // the signature is the interface's.
    return Status{StatusCode::BadNotSupported, "driver does not support subscriptions"};
}

Status IDriver::unsubscribeAll() {
    // Not an error: a polled driver has nothing to unsubscribe, and the
    // Connector calls this unconditionally on teardown.
    return Status::ok();
}

// NOLINTNEXTLINE(performance-unnecessary-value-param) - see subscribe above.
Status IDriver::setStateCallback(StateCallback /*callback*/) {
    return Status{StatusCode::BadNotSupported,
                  "driver does not report state changes; poll state() instead"};
}

Status IDriver::service(std::chrono::milliseconds /*budget*/) {
    // Good, not BadNotSupported: the host calls this unconditionally on every
    // worker iteration, and a purely synchronous driver having nothing to pump
    // is the normal case, not a failure. Returning Bad here would fill a log
    // with one line per poll for every Modbus datasource in the plant.
    return Status::ok();
}

}  // namespace otgate::driver
