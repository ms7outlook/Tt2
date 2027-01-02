// Service bootstrap shared by the Core, Connector, Relay, Server and Web API.
//
// All five have the same skeleton: parse a few common flags, set up logging,
// install signal handlers, run until told to stop, shut down cleanly. Writing
// that five times guarantees five subtly different shutdown behaviours, and
// shutdown is exactly where a gateway loses buffered data.

#ifndef OTGATE_COMMON_SERVICE_HPP
#define OTGATE_COMMON_SERVICE_HPP

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "otgate/common/log.hpp"
#include "otgate/common/status.hpp"

namespace otgate {

/// Flags understood by every service. Each service adds its own on top.
struct ServiceOptions {
    std::string component;
    std::filesystem::path configFile;
    log::Level logLevel{log::Level::Info};
    std::filesystem::path logDirectory;
    bool foreground{true};
};

/// Outcome of parsing argv.
enum class ParseOutcome {
    Run,    ///< proceed to run the service
    Exit,   ///< --help or --version: print and exit successfully
    Error,  ///< bad usage: print the error and exit non-zero
};

struct ParseResult {
    ParseOutcome outcome{ParseOutcome::Run};
    std::string message;  ///< help/version text, or the parse error
};

/// Parse the common flags, leaving anything unrecognised in @p remaining for
/// the service to handle. Recognised:
///
///   -c, --config <path>     service configuration file
///   -l, --log-level <lvl>   trace|debug|info|warn|error|critical|off
///       --log-dir <path>    also log to a rotating file in this directory
///   -v, --version           print version and exit
///   -h, --help              print usage and exit
[[nodiscard]] ParseResult parseServiceOptions(int argc, char** argv,
                                              ServiceOptions& options,
                                              std::vector<std::string>& remaining,
                                              std::string_view extraUsage = {});

/// Install SIGINT/SIGTERM handlers that request a graceful stop, and SIGHUP for
/// configuration reload. Idempotent.
///
/// The handler only sets a flag; all real work happens on the main thread.
/// Doing anything else in a signal handler is how a shutdown deadlocks while
/// holding the buffer it was supposed to flush.
Status installSignalHandlers();

/// True once SIGINT or SIGTERM has arrived.
[[nodiscard]] bool stopRequested() noexcept;

/// True if SIGHUP arrived since the last call; clears the flag.
[[nodiscard]] bool reloadRequested() noexcept;

/// Ask the service to stop, as if SIGTERM had arrived. For tests and for
/// self-initiated shutdown on an unrecoverable error.
void requestStop() noexcept;

/// Reset all signal flags. Tests only.
void resetSignalState() noexcept;

/// Block until stopRequested(), invoking @p onReload whenever SIGHUP arrives.
/// Polls at @p pollInterval, which bounds shutdown latency.
void waitForShutdown(const std::function<void()>& onReload = {},
                     std::chrono::milliseconds pollInterval = std::chrono::milliseconds{
                         200});

/// Standard startup sequence: parse flags, start logging, install handlers.
///
/// Returns Good to proceed. On ParseOutcome::Exit it returns
/// StatusCode::GoodShutdownEvent with the text to print, which main() should
/// treat as a successful exit - distinguishing "nothing to do" from "failed"
/// keeps `--version` out of the error path.
[[nodiscard]] Status bootstrapService(int argc, char** argv, ServiceOptions& options,
                                      std::vector<std::string>& remaining,
                                      std::string_view extraUsage = {});

}  // namespace otgate

#endif  // OTGATE_COMMON_SERVICE_HPP
