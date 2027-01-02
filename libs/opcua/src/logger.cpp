#include "otgate/opcua/logger.hpp"

#include <array>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <string_view>

#include "otgate/common/log.hpp"

namespace otgate::opcua {
namespace {

/// open62541's category name, for the message prefix.
[[nodiscard]] std::string_view categoryName(UA_LogCategory category) noexcept {
    switch (category) {
        case UA_LOGCATEGORY_NETWORK: return "network";
        case UA_LOGCATEGORY_SECURECHANNEL: return "channel";
        case UA_LOGCATEGORY_SESSION: return "session";
        case UA_LOGCATEGORY_SERVER: return "server";
        case UA_LOGCATEGORY_CLIENT: return "client";
        case UA_LOGCATEGORY_USERLAND: return "userland";
        case UA_LOGCATEGORY_SECURITYPOLICY: return "securitypolicy";
        case UA_LOGCATEGORY_EVENTLOOP: return "eventloop";
        case UA_LOGCATEGORY_PUBSUB: return "pubsub";
        case UA_LOGCATEGORY_DISCOVERY: return "discovery";
    }
    return "ua";
}

/// Format one message. `va_list` is consumed, so this is called once.
///
/// Two passes rather than a fixed buffer: `vsnprintf` reports the length it
/// would have needed, so a long message is grown to fit instead of silently
/// truncated. A truncated log line is worse than a slow one - the detail cut off
/// is usually the part that mattered, and open62541's endpoint and certificate
/// messages are long precisely when something is wrong.
// NON-LITERAL FORMAT STRINGS ARE THE ENTIRE JOB HERE.
//
// open62541 hands us its own printf format string and a va_list; forwarding
// them to vsnprintf is the only thing this function can do, and clang's
// -Wformat-nonliteral is right that the compiler cannot check it. Nor can we:
// the string comes from a third-party library and there is no variant of this
// API that takes pre-formatted text.
//
// Scoped to these two calls rather than disabled for the file or the project,
// so a genuinely unchecked format string we wrote anywhere else still fails the
// build.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif

[[nodiscard]] std::string formatMessage(const char* msg, va_list args) {
    if (msg == nullptr) {
        return {};
    }

    // A copy, because measuring consumes the list and the second pass needs it
    // again. Required by the standard, not a precaution: reusing a consumed
    // va_list is undefined.
    va_list measure;
    va_copy(measure, args);
    // The analyzer cannot see the va_start: it happens inside open62541's
    // inline UA_LOG_* macro, in the caller's caller. `measure` is a va_copy of a
    // list the standard guarantees is live for the duration of this callback.
    // NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized)
    const int needed = std::vsnprintf(nullptr, 0, msg, measure);
    va_end(measure);

    if (needed <= 0) {
        return {};
    }

    // A SECOND copy, rather than using `args` directly.
    //
    // Using it would be correct - only `measure` was consumed above - but this
    // function never consumes its caller's list at all, which means it cannot
    // be broken by someone later adding a third pass. It also lets the static
    // analyzer follow the lifetime, which it otherwise cannot: va_start happens
    // inside open62541's inline UA_LOG_* macro, outside anything it can see.
    va_list render;
    va_copy(render, args);
    std::string out(static_cast<std::size_t>(needed), '\0');
    // As above: the va_start is outside anything the analyzer can see.
    // NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized)
    std::vsnprintf(out.data(), static_cast<std::size_t>(needed) + 1, msg, render);
    va_end(render);
    return out;
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

void logCallback(void* context, UA_LogLevel level, UA_LogCategory category,
                 const char* msg, va_list args) {
    const auto* const name = static_cast<const std::string*>(context);
    if (name == nullptr) {
        return;
    }

    auto logger = log::get(*name);
    if (!logger) {
        return;
    }

    // The level mapping is deliberately LOWERED by one step for INFO.
    //
    // open62541 logs every opened secure channel, every created session and
    // every endpoint rejection at INFO. On a Connector with forty datasources
    // reconnecting after a network blip, that is thousands of lines saying
    // nothing an operator needs, and it buries the one line that matters. They
    // are genuinely debug-level events for a gateway, so that is where they go -
    // still available with `--log-level debug` when diagnosing a handshake.
    //
    // WARNING and ERROR are NOT lowered: a rejected certificate or a failed
    // send is exactly what the operator is looking for.
    const std::string text = std::string{"["} + std::string{categoryName(category)} +
                             "] " + formatMessage(msg, args);

    switch (level) {
        case UA_LOGLEVEL_TRACE:
        case UA_LOGLEVEL_DEBUG: logger->trace(text); break;
        case UA_LOGLEVEL_INFO: logger->debug(text); break;
        case UA_LOGLEVEL_WARNING: logger->warn(text); break;
        case UA_LOGLEVEL_ERROR: logger->error(text); break;
        case UA_LOGLEVEL_FATAL: logger->critical(text); break;
    }
}

}  // namespace

UaLogger::UaLogger(std::string name) : name_(std::move(name)) {
    logger_.log = &logCallback;
    // `this`'s member, not a copy: open62541 keeps the pointer, which is why
    // this type is neither copyable nor movable.
    logger_.context = &name_;
    // No clear(): open62541 calls it when tearing down a config, and there is
    // nothing of ours to release - the name is a member and dies with us. A
    // clear() that freed anything here would be a double free, because the
    // config's lifetime and this object's are independent.
    logger_.clear = nullptr;
}

UaLogger::~UaLogger() = default;

}  // namespace otgate::opcua
