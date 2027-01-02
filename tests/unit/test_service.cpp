#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <string>
#include <vector>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"

using otgate::ParseOutcome;
using otgate::parseServiceOptions;
using otgate::ServiceOptions;
using otgate::StatusCode;

namespace {

/// parseServiceOptions takes argv as char**, so build a mutable argv here.
struct Argv {
    explicit Argv(std::vector<std::string> args) : storage_(std::move(args)) {
        pointers_.reserve(storage_.size());
        for (auto& arg : storage_) {
            pointers_.push_back(arg.data());
        }
    }

    [[nodiscard]] int argc() const { return static_cast<int>(pointers_.size()); }
    [[nodiscard]] char** argv() { return pointers_.data(); }

private:
    std::vector<std::string> storage_;
    std::vector<char*> pointers_;
};

}  // namespace

TEST_CASE("no arguments parses to Run", "[service]") {
    Argv args{{"otgate-core"}};
    ServiceOptions options;
    std::vector<std::string> remaining;

    const auto result = parseServiceOptions(args.argc(), args.argv(), options, remaining);

    REQUIRE(result.outcome == ParseOutcome::Run);
    REQUIRE(remaining.empty());
}

TEST_CASE("--help and --version exit rather than run", "[service]") {
    for (const char* flag : {"--help", "-h", "--version", "-v"}) {
        Argv args{{"otgate-core", flag}};
        ServiceOptions options;
        options.component = "core";
        std::vector<std::string> remaining;

        const auto result =
            parseServiceOptions(args.argc(), args.argv(), options, remaining);

        INFO("flag " << flag);
        REQUIRE(result.outcome == ParseOutcome::Exit);
        REQUIRE_FALSE(result.message.empty());
    }
}

TEST_CASE("log level is parsed and validated", "[service]") {
    SECTION("accepted") {
        Argv args{{"otgate-core", "--log-level", "debug"}};
        ServiceOptions options;
        std::vector<std::string> remaining;

        const auto result =
            parseServiceOptions(args.argc(), args.argv(), options, remaining);

        REQUIRE(result.outcome == ParseOutcome::Run);
        REQUIRE(options.logLevel == otgate::log::Level::Debug);
    }

    SECTION("rejected") {
        // A typo here must not silently fall back to info - an operator who
        // asked for trace and got info will chase the wrong problem.
        Argv args{{"otgate-core", "--log-level", "verbose"}};
        ServiceOptions options;
        std::vector<std::string> remaining;

        const auto result =
            parseServiceOptions(args.argc(), args.argv(), options, remaining);

        REQUIRE(result.outcome == ParseOutcome::Error);
        REQUIRE(result.message.find("verbose") != std::string::npos);
    }
}

TEST_CASE("a flag missing its value is an error, not a crash", "[service]") {
    for (const char* flag : {"--config", "--log-level", "--log-dir"}) {
        Argv args{{"otgate-core", flag}};
        ServiceOptions options;
        std::vector<std::string> remaining;

        const auto result =
            parseServiceOptions(args.argc(), args.argv(), options, remaining);

        INFO("flag " << flag);
        REQUIRE(result.outcome == ParseOutcome::Error);
        REQUIRE(result.message.find("requires a value") != std::string::npos);
    }
}

TEST_CASE("unrecognised arguments are passed through", "[service]") {
    // The CLI relies on this to receive its subcommand.
    Argv args{{"otgate", "--log-level", "warn", "discover", "--cidr", "10.0.0.0/24"}};
    ServiceOptions options;
    std::vector<std::string> remaining;

    const auto result = parseServiceOptions(args.argc(), args.argv(), options, remaining);

    REQUIRE(result.outcome == ParseOutcome::Run);
    REQUIRE(options.logLevel == otgate::log::Level::Warn);
    REQUIRE(remaining == std::vector<std::string>{"discover", "--cidr", "10.0.0.0/24"});
}

TEST_CASE("config and log-dir paths are captured", "[service]") {
    Argv args{
        {"otgate-core", "-c", "/etc/otgate/core.yaml", "--log-dir", "/var/log/otgate"}};
    ServiceOptions options;
    std::vector<std::string> remaining;

    const auto result = parseServiceOptions(args.argc(), args.argv(), options, remaining);

    REQUIRE(result.outcome == ParseOutcome::Run);
    REQUIRE(options.configFile == "/etc/otgate/core.yaml");
    REQUIRE(options.logDirectory == "/var/log/otgate");
}

// ---------------------------------------------------------------------------
// Signal state
// ---------------------------------------------------------------------------

TEST_CASE("stop can be requested and reset", "[service][signal]") {
    otgate::resetSignalState();
    REQUIRE_FALSE(otgate::stopRequested());

    otgate::requestStop();
    REQUIRE(otgate::stopRequested());

    otgate::resetSignalState();
    REQUIRE_FALSE(otgate::stopRequested());
}

TEST_CASE("reloadRequested latches once and then clears", "[service][signal]") {
    // Handlers MUST be installed before raising SIGHUP: its default action is
    // to terminate the process, which would take the test runner with it.
    REQUIRE(otgate::installSignalHandlers().isGood());
    otgate::resetSignalState();
    REQUIRE_FALSE(otgate::reloadRequested());

    std::raise(SIGHUP);

    // SIGHUP must trigger exactly one reload, not one per poll iteration -
    // otherwise waitForShutdown would reload the configuration continuously.
    REQUIRE(otgate::reloadRequested());
    REQUIRE_FALSE(otgate::reloadRequested());

    otgate::resetSignalState();
}

TEST_CASE("SIGTERM requests a graceful stop", "[service][signal]") {
    REQUIRE(otgate::installSignalHandlers().isGood());
    otgate::resetSignalState();
    REQUIRE_FALSE(otgate::stopRequested());

    std::raise(SIGTERM);
    REQUIRE(otgate::stopRequested());

    otgate::resetSignalState();
}

TEST_CASE("installSignalHandlers is idempotent", "[service][signal]") {
    REQUIRE(otgate::installSignalHandlers().isGood());
    REQUIRE(otgate::installSignalHandlers().isGood());
}

// ---------------------------------------------------------------------------
// Log level parsing
// ---------------------------------------------------------------------------

TEST_CASE("log level names round-trip", "[log]") {
    using otgate::log::Level;
    for (const auto level : {Level::Trace, Level::Debug, Level::Info, Level::Warn,
                             Level::Error, Level::Critical, Level::Off}) {
        const auto name = otgate::log::levelName(level);
        const auto parsed = otgate::log::parseLevel(name);
        INFO("level " << name);
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == level);
    }
}

TEST_CASE("log level parsing accepts aliases and is case-insensitive", "[log]") {
    using otgate::log::Level;
    using otgate::log::parseLevel;

    REQUIRE(parseLevel("WARN") == Level::Warn);
    REQUIRE(parseLevel("Warning") == Level::Warn);
    REQUIRE(parseLevel("err") == Level::Error);
    REQUIRE(parseLevel("fatal") == Level::Critical);
    REQUIRE(parseLevel("none") == Level::Off);
    REQUIRE_FALSE(parseLevel("loud").has_value());
    REQUIRE_FALSE(parseLevel("").has_value());
}
