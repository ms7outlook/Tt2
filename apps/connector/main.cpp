// otgate-connector - driver host: plugins, store-and-forward, Core session.
//
// The process is deliberately thin. Everything it does lives in
// otgate_connector_lib, so the same code the integration suite exercises is the
// code that runs in production - rather than a test harness that reimplements
// the service body and diverges from it.

#include <cstdio>
#include <thread>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"
#include "otgate/common/version.hpp"
#include "otgate/connector/connector.hpp"

namespace {

constexpr std::string_view kExtraUsage =
    "  --id <id>               stable connector id (required)\n"
    "  --name <name>           display name\n"
    "  --listen <host:port>    where the core dials in (default 0.0.0.0:6510)\n"
    "  --drivers <dir>         directory of driver modules\n"
    "  --spool <dir>           store-and-forward directory\n"
    "  --credentials <file>    0600 file of name=secret lines that\n"
    "                          driver.credentialRef resolves against\n";

/// Fill a config from the flags main() was left after the common ones.
[[nodiscard]] otgate::Status parseConnectorFlags(
    const std::vector<std::string>& args, otgate::connector::ConnectorConfig& config) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        const bool hasValue = i + 1 < args.size();

        const auto take = [&](std::string& target) -> otgate::Status {
            if (!hasValue) {
                return otgate::Status{otgate::StatusCode::BadInvalidArgument,
                                      flag + " needs a value"};
            }
            target = args[++i];
            return otgate::Status::ok();
        };

        if (flag == "--id") {
            if (const auto status = take(config.connectorId); !status) {
                return status;
            }
        } else if (flag == "--name") {
            if (const auto status = take(config.connectorName); !status) {
                return status;
            }
        } else if (flag == "--drivers") {
            std::string value;
            if (const auto status = take(value); !status) {
                return status;
            }
            config.driverDirectory = value;
        } else if (flag == "--credentials") {
            std::string value;
            if (const auto status = take(value); !status) {
                return status;
            }
            config.credentialsFile = value;
        } else if (flag == "--spool") {
            std::string value;
            if (const auto status = take(value); !status) {
                return status;
            }
            config.spool.directory = value;
        } else if (flag == "--listen") {
            std::string value;
            if (const auto status = take(value); !status) {
                return status;
            }
            const auto colon = value.rfind(':');
            if (colon == std::string::npos) {
                return otgate::Status{otgate::StatusCode::BadInvalidArgument,
                                      "--listen wants host:port, got '" + value + "'"};
            }
            config.listenHost = value.substr(0, colon);
            const std::string port = value.substr(colon + 1);
            try {
                const int parsed = std::stoi(port);
                if (parsed < 0 || parsed > 65535) {
                    return otgate::Status{otgate::StatusCode::BadInvalidArgument,
                                          "port " + port + " is out of range"};
                }
                config.listenPort = static_cast<std::uint16_t>(parsed);
            } catch (const std::exception&) {
                return otgate::Status{otgate::StatusCode::BadInvalidArgument,
                                      "'" + port + "' is not a port number"};
            }
        } else {
            // Refused rather than ignored: a mistyped flag that is silently
            // dropped leaves an operator debugging why their setting had no
            // effect.
            return otgate::Status{otgate::StatusCode::BadInvalidArgument,
                                  "unknown option '" + flag + "'"};
        }
    }

    if (config.connectorId.empty()) {
        return otgate::Status{otgate::StatusCode::BadConfigurationError,
                              "--id is required: a connector without a stable id is "
                              "treated as a new one on every restart, and re-sends "
                              "its entire store-and-forward buffer"};
    }
    if (config.connectorName.empty()) {
        config.connectorName = config.connectorId;
    }
    return otgate::Status::ok();
}

}  // namespace

int main(int argc, char** argv) {
    otgate::ServiceOptions options;
    options.component = "connector";

    std::vector<std::string> remaining;
    const otgate::Status status =
        otgate::bootstrapService(argc, argv, options, remaining, kExtraUsage);

    // --help and --version report GoodShutdownEvent: print and exit 0.
    if (status == otgate::StatusCode::GoodShutdownEvent) {
        std::fputs(std::string{status.detail()}.c_str(), stdout);
        return 0;
    }
    if (!status) {
        std::fprintf(stderr, "otgate-connector: %s\n", status.toString().c_str());
        return 1;
    }

    otgate::connector::ConnectorConfig config;
    config.hostname = [] {
        std::array<char, 256> buffer{};
        if (::gethostname(buffer.data(), buffer.size() - 1) == 0) {
            return std::string{buffer.data()};
        }
        return std::string{"unknown"};
    }();

    if (const auto parsed = parseConnectorFlags(remaining, config); !parsed) {
        std::fprintf(stderr, "otgate-connector: %s\n", parsed.toString().c_str());
        return 1;
    }

    auto log = otgate::log::get("connector");
    log->info("{} starting", otgate::versionString());

    otgate::wire::IoContext io;
    otgate::connector::ConnectorService service{io, config};
    if (const auto started = service.start(); !started) {
        log->critical("cannot start: {}", started.toString());
        otgate::log::shutdown();
        return 1;
    }

    // The io_context runs on its own thread and the service is pumped from
    // this one. Deliberate: a driver's values cross into the network on one
    // known thread rather than on whichever thread a driver callback happened
    // to run, which is what keeps the session's single-writer invariant true.
    std::thread ioThread{[&io] { io.run(); }};

    while (!otgate::stopRequested()) {
        if (otgate::reloadRequested()) {
            // Configuration comes from the Core, not from a file, so there is
            // nothing local to reload. Logged rather than ignored so an
            // operator who sent SIGHUP learns that.
            log->info("reload requested; connector configuration comes from the core");
        }
        service.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }

    log->info("connector shutting down");

    // This order is load-bearing: stop() says goodbye while the io_context is
    // still running, then the io thread is stopped and joined, and only then -
    // when `service` goes out of scope - is the session destroyed. Destroying
    // it while the io thread runs races its socket.
    service.stop();
    io.stop();
    if (ioThread.joinable()) {
        ioThread.join();
    }

    const auto spool = service.spoolStats();
    if (spool.refusedAppends > 0) {
        // Said plainly on the way out, because it means values were lost and
        // the archive has a hole an operator needs to know about.
        log->error("{} appends ({} samples) were refused for want of spool room",
                   spool.refusedAppends, spool.refusedSamples);
    }
    if (spool.diskBatches > 0 || spool.memoryBatches > 0) {
        log->info("{} batches remain spooled, acknowledged through sequence {}",
                  spool.diskBatches + spool.memoryBatches, spool.ackedSequence);
    }

    otgate::log::shutdown();
    return 0;
}
