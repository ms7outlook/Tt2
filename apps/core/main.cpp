// otgate-core - central authority: object model, engine, history writer
//
// TODO(task 5): service body. The bootstrap, signal handling and
// shutdown path below are final; what runs between them is not yet built.

#include <cstdio>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"
#include "otgate/common/version.hpp"

int main(int argc, char** argv) {
    otgate::ServiceOptions options;
    options.component = "core";

    std::vector<std::string> remaining;
    const otgate::Status status =
        otgate::bootstrapService(argc, argv, options, remaining);

    // --help and --version report GoodShutdownEvent: print and exit 0.
    if (status == otgate::StatusCode::GoodShutdownEvent) {
        std::fputs(std::string{status.detail()}.c_str(), stdout);
        return 0;
    }
    if (!status) {
        std::fprintf(stderr, "otgate-core: %s\n", status.toString().c_str());
        return 1;
    }

    auto log = otgate::log::get("core");
    log->info("{} starting", otgate::versionString());
    log->warn("core service body is not implemented yet (task 5)");

    otgate::waitForShutdown([&log] { log->info("reload requested"); });

    log->info("core shutting down");
    otgate::log::shutdown();
    return 0;
}
