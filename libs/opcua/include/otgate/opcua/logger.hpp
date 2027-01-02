// open62541's log output, routed into otgate's logger.
//
// THIS EXISTS BECAUSE open62541's OWN STDOUT LOGGER IS NOT THREAD-SAFE.
//
// `UA_Log_Stdout_log` calls `UA_DateTime_localTimeUtcOffset`, which calls
// `localtime()`, which mutates libc's global timezone state. Two threads logging
// at once race inside `tzset_internal` - TSan reports it as a write/write race
// on a pointer freed by one thread and allocated by another, which is exactly
// what it is.
//
// That is not a test curiosity. The Connector runs ONE THREAD PER DATASOURCE,
// so a Connector hosting four UA servers has four open62541 clients logging
// concurrently through that same function. The race is in the product, on the
// path taken every time anything is logged.
//
// Routing through spdlog fixes it - spdlog's sinks are synchronised - and is
// better anyway: UA diagnostics land in the same stream, at the same level, with
// the same formatting as everything else, instead of going to stdout where a
// service manager cannot filter them.
//
// The level mapping is deliberately not one-to-one; see the .cpp.

#ifndef OTGATE_OPCUA_LOGGER_HPP
#define OTGATE_OPCUA_LOGGER_HPP

#include <open62541/plugin/log.h>

#include <memory>
#include <string>

namespace otgate::opcua {

/// A `UA_Logger` that writes through otgate's logging.
///
/// Owning, because open62541 stores the pointer rather than a copy: a
/// `UA_ServerConfig::logging` or `UA_ClientConfig::logging` outlives the call
/// that set it, so the logger must outlive the server or client. Hold this next
/// to whichever it was given to.
class UaLogger {
public:
    /// @param name the logger name, e.g. "opcua.client" or "opcua.server".
    ///             open62541's own category is appended per message.
    explicit UaLogger(std::string name);
    ~UaLogger();

    UaLogger(const UaLogger&) = delete;
    UaLogger& operator=(const UaLogger&) = delete;
    // Not movable: open62541 holds a pointer INTO this object (its `context` is
    // `this`), so moving it would leave that pointer dangling while everything
    // still compiled. Hold it in a unique_ptr if it has to be relocated.
    UaLogger(UaLogger&&) = delete;
    UaLogger& operator=(UaLogger&&) = delete;

    /// The plugin to hand to open62541. Valid while this object lives.
    [[nodiscard]] UA_Logger* get() noexcept { return &logger_; }

private:
    std::string name_;
    UA_Logger logger_{};
};

}  // namespace otgate::opcua

#endif  // OTGATE_OPCUA_LOGGER_HPP
