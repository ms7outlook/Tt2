#include "otgate/common/service.hpp"

#include <atomic>
#include <csignal>
#include <thread>

// sigaction() is POSIX; <csignal> alone is not required to declare it.
#include <signal.h>  // NOLINT(modernize-deprecated-headers)

#include <fmt/format.h>

#include "otgate/common/version.hpp"

namespace otgate {
namespace {

// Process-global by necessity: the C signal API gives a handler no context
// parameter, so the flags it sets have to be reachable from file scope. There
// is exactly one signal disposition per process, so there is exactly one of
// each of these.
//
// sig_atomic_t, not bool: these are written from a signal handler, and only
// volatile sig_atomic_t is guaranteed safe there.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
volatile std::sig_atomic_t g_stop = 0;
volatile std::sig_atomic_t g_reload = 0;
std::atomic_bool g_handlersInstalled{false};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

extern "C" void handleStopSignal(int /*signum*/) {
    g_stop = 1;
}
extern "C" void handleReloadSignal(int /*signum*/) {
    g_reload = 1;
}

std::string usageText(std::string_view component, std::string_view extraUsage) {
    std::string text = fmt::format(
        "Usage: otgate-{0} [options]\n"
        "\n"
        "  -c, --config <path>      configuration file\n"
        "  -l, --log-level <level>  trace|debug|info|warn|error|critical|off\n"
        "      --log-dir <path>     also write a rotating log file here\n"
        "  -v, --version            print version and exit\n"
        "  -h, --help               print this help and exit\n",
        component);
    if (!extraUsage.empty()) {
        text += "\n";
        text += extraUsage;
        if (text.back() != '\n') {
            text += '\n';
        }
    }
    return text;
}

/// Read the value that follows a flag, reporting a usable error when absent.
bool takeValue(int argc, char** argv, int& i, std::string_view flag, std::string& out,
               std::string& error) {
    if (i + 1 >= argc) {
        error = fmt::format("{} requires a value", flag);
        return false;
    }
    out = argv[++i];
    return true;
}

}  // namespace

ParseResult parseServiceOptions(int argc, char** argv, ServiceOptions& options,
                                std::vector<std::string>& remaining,
                                std::string_view extraUsage) {
    remaining.clear();

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        std::string value;
        std::string error;

        if (arg == "-h" || arg == "--help") {
            return {ParseOutcome::Exit, usageText(options.component, extraUsage)};
        }
        if (arg == "-v" || arg == "--version") {
            return {ParseOutcome::Exit, std::string{versionString()} + "\n"};
        }
        if (arg == "-c" || arg == "--config") {
            if (!takeValue(argc, argv, i, arg, value, error)) {
                return {ParseOutcome::Error, error};
            }
            options.configFile = value;
            continue;
        }
        if (arg == "-l" || arg == "--log-level") {
            if (!takeValue(argc, argv, i, arg, value, error)) {
                return {ParseOutcome::Error, error};
            }
            const auto level = log::parseLevel(value);
            if (!level) {
                return {ParseOutcome::Error,
                        fmt::format("unknown log level '{}'", value)};
            }
            options.logLevel = *level;
            continue;
        }
        if (arg == "--log-dir") {
            if (!takeValue(argc, argv, i, arg, value, error)) {
                return {ParseOutcome::Error, error};
            }
            options.logDirectory = value;
            continue;
        }

        remaining.emplace_back(arg);
    }

    return {ParseOutcome::Run, {}};
}

Status installSignalHandlers() {
    bool expected = false;
    if (!g_handlersInstalled.compare_exchange_strong(expected, true)) {
        return Status::ok();  // already installed
    }

    const auto install = [](int signum, void (*handler)(int)) {
        struct sigaction action {};
        action.sa_handler = handler;
        sigemptyset(&action.sa_mask);
        // No SA_RESTART: we want blocking calls to return EINTR so loops notice
        // the stop flag promptly instead of waiting out a long timeout.
        action.sa_flags = 0;
        return ::sigaction(signum, &action, nullptr) == 0;
    };

    if (!install(SIGINT, handleStopSignal) || !install(SIGTERM, handleStopSignal) ||
        !install(SIGHUP, handleReloadSignal)) {
        g_handlersInstalled.store(false);
        return Status{StatusCode::BadInternalError, "failed to install signal handlers"};
    }

    // A client disconnecting mid-write must not kill the process; the socket
    // write returns EPIPE and the session layer handles it.
    std::signal(SIGPIPE, SIG_IGN);

    return Status::ok();
}

bool stopRequested() noexcept {
    return g_stop != 0;
}

bool reloadRequested() noexcept {
    if (g_reload == 0) {
        return false;
    }
    g_reload = 0;
    return true;
}

void requestStop() noexcept {
    g_stop = 1;
}

void resetSignalState() noexcept {
    g_stop = 0;
    g_reload = 0;
}

void waitForShutdown(const std::function<void()>& onReload,
                     std::chrono::milliseconds pollInterval) {
    while (!stopRequested()) {
        if (reloadRequested() && onReload) {
            onReload();
        }
        std::this_thread::sleep_for(pollInterval);
    }
}

Status bootstrapService(int argc, char** argv, ServiceOptions& options,
                        std::vector<std::string>& remaining,
                        std::string_view extraUsage) {
    const ParseResult parsed =
        parseServiceOptions(argc, argv, options, remaining, extraUsage);

    switch (parsed.outcome) {
        case ParseOutcome::Exit:
            // Not a failure - main() prints the text and exits 0.
            return Status{StatusCode::GoodShutdownEvent, parsed.message};
        case ParseOutcome::Error:
            return Status{StatusCode::BadInvalidArgument, parsed.message};
        case ParseOutcome::Run: break;
    }

    log::Options logOptions;
    logOptions.component = options.component;
    logOptions.level = options.logLevel;
    logOptions.logDirectory = options.logDirectory;

    if (Status st = log::initialize(logOptions); !st) {
        return st;
    }

    return installSignalHandlers();
}

}  // namespace otgate
