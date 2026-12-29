#include "otgate/common/log.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <ranges>
#include <string_view>
#include <vector>

#include <spdlog/async.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

namespace otgate::log {
namespace {

// Process-global by design: logging is a process-wide resource, and the whole
// reason this wrapper exists is that dlopen'd driver plugins must share the
// host's sinks rather than each spinning up their own registry.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex g_mutex;
bool g_initialized = false;
std::vector<spdlog::sink_ptr> g_sinks;
Level g_level = Level::Info;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

constexpr spdlog::level::level_enum toSpdlog(Level level) noexcept {
    switch (level) {
        case Level::Trace: return spdlog::level::trace;
        case Level::Debug: return spdlog::level::debug;
        case Level::Info: return spdlog::level::info;
        case Level::Warn: return spdlog::level::warn;
        case Level::Error: return spdlog::level::err;
        case Level::Critical: return spdlog::level::critical;
        case Level::Off: return spdlog::level::off;
    }
    return spdlog::level::info;
}

/// One table drives both parseLevel() and levelName(), so the two cannot drift
/// apart - a round-trip test exists precisely because they used to be two
/// independent switch statements.
struct LevelName {
    Level level;
    std::string_view canonical;
    std::array<std::string_view, 2> aliases;
};

constexpr std::array<LevelName, 7> kLevelNames{{
    {Level::Trace, "trace", {}},
    {Level::Debug, "debug", {}},
    {Level::Info, "info", {}},
    {Level::Warn, "warn", {"warning", ""}},
    {Level::Error, "error", {"err", ""}},
    {Level::Critical, "critical", {"fatal", ""}},
    {Level::Off, "off", {"none", ""}},
}};

std::string lowercased(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

/// Attach the shared sinks to a logger and register it.
std::shared_ptr<spdlog::logger> makeLogger(const std::string& name) {
    auto logger = std::make_shared<spdlog::logger>(name, g_sinks.begin(), g_sinks.end());
    logger->set_level(toSpdlog(g_level));
    // Errors must reach the operator immediately; buffering them behind an
    // async queue during a crash is how diagnostics get lost.
    logger->flush_on(spdlog::level::err);
    spdlog::register_logger(logger);
    return logger;
}

}  // namespace

std::optional<Level> parseLevel(std::string_view text) noexcept {
    const std::string value = lowercased(text);
    for (const auto& entry : kLevelNames) {
        if (value == entry.canonical) {
            return entry.level;
        }
        for (const auto& alias : entry.aliases) {
            if (!alias.empty() && value == alias) {
                return entry.level;
            }
        }
    }
    return std::nullopt;
}

std::string_view levelName(Level level) noexcept {
    const auto* const it = std::ranges::find(kLevelNames, level, &LevelName::level);
    // Unreachable for a valid enumerator. Falling back to "info" rather than
    // asserting keeps a corrupted level from taking a running service down.
    return it != kLevelNames.end() ? it->canonical : std::string_view{"info"};
}

Status initialize(const Options& options) {
    const std::lock_guard lock(g_mutex);

    // Replace rather than stack: calling initialize() twice should not double
    // every log line.
    spdlog::drop_all();
    g_sinks.clear();

    try {
        if (options.console) {
            spdlog::sink_ptr sink;
            if (options.consoleToStderr) {
                sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
            } else {
                sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
            }
            g_sinks.push_back(std::move(sink));
        }

        if (!options.logDirectory.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(options.logDirectory, ec);
            if (ec) {
                return Status{StatusCode::BadConfigurationError,
                              "cannot create log directory " +
                                  options.logDirectory.string() + ": " + ec.message()};
            }
            const auto file = options.logDirectory / (options.component + ".log");
            g_sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                file.string(), options.maxFileBytes, options.maxFiles));
        }

        if (g_sinks.empty()) {
            // A service with no sinks logs into the void. That is almost always
            // a misconfiguration, so say so rather than start silently.
            return Status{StatusCode::BadConfigurationError,
                          "logging has no sinks: enable console or set a log "
                          "directory"};
        }

        g_level = options.level;

        if (options.async) {
            spdlog::init_thread_pool(options.asyncQueueSize, 1);
        }

        auto logger = std::make_shared<spdlog::logger>(options.component, g_sinks.begin(),
                                                       g_sinks.end());
        logger->set_level(toSpdlog(options.level));
        logger->flush_on(spdlog::level::err);

        spdlog::set_default_logger(logger);
        spdlog::set_level(toSpdlog(options.level));
        // time | level | component | file:line | message
        spdlog::set_pattern("%Y-%m-%dT%H:%M:%S.%e%z [%^%l%$] [%n] %v");
        spdlog::flush_every(std::chrono::seconds{2});

        g_initialized = true;
        return Status::ok();
    } catch (const spdlog::spdlog_ex& ex) {
        g_sinks.clear();
        g_initialized = false;
        return Status{StatusCode::BadConfigurationError,
                      std::string{"logging setup failed: "} + ex.what()};
    }
}

void shutdown() {
    const std::lock_guard lock(g_mutex);
    spdlog::shutdown();
    g_sinks.clear();
    g_initialized = false;
}

bool isInitialized() noexcept {
    const std::lock_guard lock(g_mutex);
    return g_initialized;
}

std::shared_ptr<spdlog::logger> get(const std::string& name) {
    if (auto existing = spdlog::get(name)) {
        return existing;
    }

    const std::lock_guard lock(g_mutex);
    // Re-check: another thread may have registered it between the lookup above
    // and acquiring the lock.
    if (auto existing = spdlog::get(name)) {
        return existing;
    }
    if (!g_initialized) {
        // Before initialize(), hand back the default logger rather than
        // creating a sink-less one. A plugin loaded early still logs somewhere.
        return spdlog::default_logger();
    }
    return makeLogger(name);
}

Status setLevel(Level level, const std::string& name) {
    if (name.empty()) {
        const std::lock_guard lock(g_mutex);
        g_level = level;
        spdlog::set_level(toSpdlog(level));
        return Status::ok();
    }

    auto logger = spdlog::get(name);
    if (!logger) {
        return Status{StatusCode::BadNotFound, "no such logger: " + name};
    }
    logger->set_level(toSpdlog(level));
    return Status::ok();
}

void flush() {
    spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& l) { l->flush(); });
}

}  // namespace otgate::log
