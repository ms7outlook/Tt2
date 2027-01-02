// Logging. A thin, deliberate layer over spdlog.
//
// Why wrap it at all: driver plugins are dlopen'd shared objects. If each one
// pulled in spdlog's default registry directly they would each get their own
// static state, so sinks and levels configured by the host would not apply to
// the driver's output. Routing everything through one host-owned factory keeps
// a Connector's log coherent across its plugins, which matters when you are
// diagnosing why one of forty devices stopped reporting.

#ifndef OTGATE_COMMON_LOG_HPP
#define OTGATE_COMMON_LOG_HPP

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <spdlog/spdlog.h>

#include "otgate/common/status.hpp"

namespace otgate::log {

enum class Level { Trace, Debug, Info, Warn, Error, Critical, Off };

[[nodiscard]] std::optional<Level> parseLevel(std::string_view text) noexcept;
[[nodiscard]] std::string_view levelName(Level level) noexcept;

struct Options {
    /// Component name, e.g. "core" or "connector". Appears in every line and
    /// names the rotating file when file logging is on.
    std::string component{"otgate"};
    Level level{Level::Info};
    bool console{true};
    /// stderr rather than stdout: keeps logs out of piped tool output.
    bool consoleToStderr{true};
    /// Empty disables file logging.
    std::filesystem::path logDirectory;
    // Width the multiplication in size_t: computing it in unsigned int and
    // widening afterwards would overflow silently if anyone raised this.
    std::size_t maxFileBytes{std::size_t{32} * 1024 * 1024};
    std::size_t maxFiles{8};
    /// Background queue. Async keeps a 10 kHz ingest path off the I/O syscall,
    /// which is the whole point on the history write side.
    bool async{true};
    std::size_t asyncQueueSize{8192};
};

/// Configure process-wide logging. Call once, early, from a service's main().
/// Calling twice replaces the configuration rather than stacking sinks.
Status initialize(const Options& options);

/// Release sinks and flush. Safe to call without initialize().
void shutdown();

/// True once initialize() has succeeded. Plugins can use this to avoid
/// configuring logging themselves.
[[nodiscard]] bool isInitialized() noexcept;

/// A named logger sharing the process-wide sinks. Loggers are cached, so
/// repeated calls with the same name return the same instance. Use one per
/// subsystem ("driver.modbus", "repo.history") so levels can be tuned per area.
[[nodiscard]] std::shared_ptr<spdlog::logger> get(const std::string& name);

/// Override the level for one logger, or for all when name is empty.
Status setLevel(Level level, const std::string& name = {});

void flush();

}  // namespace otgate::log

// Convenience macros for the default logger. Subsystems should prefer holding
// their own logger from log::get() and calling it directly.
#define OTGATE_TRACE(...) SPDLOG_TRACE(__VA_ARGS__)
#define OTGATE_DEBUG(...) SPDLOG_DEBUG(__VA_ARGS__)
#define OTGATE_INFO(...) SPDLOG_INFO(__VA_ARGS__)
#define OTGATE_WARN(...) SPDLOG_WARN(__VA_ARGS__)
#define OTGATE_ERROR(...) SPDLOG_ERROR(__VA_ARGS__)
#define OTGATE_CRITICAL(...) SPDLOG_CRITICAL(__VA_ARGS__)

#endif  // OTGATE_COMMON_LOG_HPP
