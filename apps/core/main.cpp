// otgate-core - central authority: object model, engine, history writer.
//
// Thin by design. Everything the Core actually does lives in libs/core-engine,
// so the integration suite drives the real service in-process rather than a
// reimplementation of it. What is left here is argument parsing, wiring the
// stores, and shutdown.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"
#include "otgate/common/version.hpp"
#include "otgate/core/core_service.hpp"
#include "otgate/repository/memory_store.hpp"

#ifdef OTGATE_WITH_MONGODB
#include "otgate/repository/mongo_store.hpp"
#endif

namespace {

constexpr std::string_view kUsage =
    R"(  --name <name>          This Core's name, and its root object's path segment.
                         Default: Core1
  --mongo <uri>          MongoDB connection string. Without it the Core runs
                         with in-memory stores, which is useful for a smoke test
                         and useless for anything else: nothing survives a
                         restart.
  --database <name>      Database name. Default: otgate
  --no-history           Run without an archive at all. A live-only gateway is a
                         legitimate deployment; values are served northbound and
                         nothing is stored.
  --io-threads <n>       io threads. Default: 1

The Core starts with whatever is in the model and nothing else. There is no
configuration file and no command that creates objects: the model is authored by
discovery. A Core with nothing configured is idle and healthy, not broken.)";

struct Options {
    std::string name{"Core1"};
    std::string mongoUri;
    std::string database{"otgate"};
    bool history{true};
    int ioThreads{1};
};

[[nodiscard]] otgate::Status parse(const std::vector<std::string>& args,
                                   Options& options) {
    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];

        const auto next = [&](std::string_view flag) -> otgate::Result<std::string> {
            if (index + 1 >= args.size()) {
                return otgate::Status{otgate::StatusCode::BadConfigurationError,
                                      std::string{flag} + " needs a value"};
            }
            return args[++index];
        };

        if (arg == "--name") {
            auto value = next("--name");
            if (!value) {
                return value.status();
            }
            options.name = *value;
        } else if (arg == "--mongo") {
            auto value = next("--mongo");
            if (!value) {
                return value.status();
            }
            options.mongoUri = *value;
        } else if (arg == "--database") {
            auto value = next("--database");
            if (!value) {
                return value.status();
            }
            options.database = *value;
        } else if (arg == "--no-history") {
            options.history = false;
        } else if (arg == "--io-threads") {
            auto value = next("--io-threads");
            if (!value) {
                return value.status();
            }
            try {
                options.ioThreads = std::stoi(*value);
            } catch (const std::exception&) {
                return otgate::Status{otgate::StatusCode::BadConfigurationError,
                                      "--io-threads must be a number"};
            }
            if (options.ioThreads < 1) {
                return otgate::Status{otgate::StatusCode::BadConfigurationError,
                                      "--io-threads must be at least 1"};
            }
        } else {
            return otgate::Status{otgate::StatusCode::BadConfigurationError,
                                  "unknown option: " + arg};
        }
    }
    return otgate::Status::ok();
}

}  // namespace

int main(int argc, char** argv) {
    otgate::ServiceOptions serviceOptions;
    serviceOptions.component = "core";

    std::vector<std::string> remaining;
    const otgate::Status bootstrap =
        otgate::bootstrapService(argc, argv, serviceOptions, remaining, kUsage);

    if (bootstrap == otgate::StatusCode::GoodShutdownEvent) {
        std::fputs(std::string{bootstrap.detail()}.c_str(), stdout);
        return 0;
    }
    if (!bootstrap) {
        std::fprintf(stderr, "otgate-core: %s\n", bootstrap.toString().c_str());
        return 1;
    }

    Options options;
    if (const auto status = parse(remaining, options); !status) {
        std::fprintf(stderr, "otgate-core: %s\n", status.toString().c_str());
        return 1;
    }

    auto log = otgate::log::get("core");
    log->info("{} starting", otgate::versionString());

    // Either the repository owns the two stores, or the in-memory pair does.
    // Both are held for the life of the process because the stores they vend
    // are valid only as long as their owner is.
    std::unique_ptr<otgate::repository::ModelStore> memoryModel;
    std::unique_ptr<otgate::repository::HistoryStore> memoryHistory;
#ifdef OTGATE_WITH_MONGODB
    std::unique_ptr<otgate::repository::MongoRepository> repository;
#endif
    otgate::repository::ModelStore* model = nullptr;
    otgate::repository::HistoryStore* history = nullptr;

    if (!options.mongoUri.empty()) {
#ifdef OTGATE_WITH_MONGODB
        otgate::repository::MongoConfig mongoConfig;
        mongoConfig.uri = options.mongoUri;
        mongoConfig.database = options.database;

        auto opened = otgate::repository::MongoRepository::open(mongoConfig);
        if (!opened) {
            log->error("could not connect to MongoDB: {}", opened.status().toString());
            return 1;
        }
        repository = std::move(*opened);
        model = &repository->model();
        history = &repository->history();

        log->info("using MongoDB at {} (database {})", options.mongoUri,
                  options.database);
        if (!repository->supportsChangeStreams()) {
            // Worth saying out loud. Without change streams a configuration
            // edit reaches the plant on the pump interval rather than at once,
            // which looks like the UI not working.
            log->warn(
                "this MongoDB deployment is not a replica set, so model changes "
                "cannot be streamed; configuration edits will reach connectors on "
                "the pump interval instead of immediately");
        }
#else
        log->error("--mongo was given but this build has no MongoDB support");
        return 1;
#endif
    } else {
        // Said plainly rather than logged at debug. A Core that looks like it is
        // running normally but forgets everything on restart is worse than one
        // that refuses to start.
        log->warn(
            "no --mongo given: running with IN-MEMORY stores. Nothing is persisted "
            "and everything is lost on restart.");
        memoryModel = std::make_unique<otgate::repository::MemoryModelStore>();
        memoryHistory = std::make_unique<otgate::repository::MemoryHistoryStore>();
        model = memoryModel.get();
        history = memoryHistory.get();
    }

    otgate::core::CoreConfig config;
    config.name = options.name;
    config.ioThreads = options.ioThreads;

    otgate::core::CoreService core{*model, options.history ? history : nullptr, config};

    if (const auto status = core.start(); !status) {
        log->error("could not start: {}", status.toString());
        return 1;
    }

    std::atomic<bool> stopping{false};
    std::thread pump{[&core, &stopping, interval = config.pumpInterval] {
        while (!stopping.load()) {
            core.pump();
            std::this_thread::sleep_for(interval);
        }
    }};

    otgate::waitForShutdown([&log] { log->info("reload requested"); });

    stopping.store(true);
    pump.join();
    core.stop();

    log->info("core shutting down");
    otgate::log::shutdown();
    return 0;
}
