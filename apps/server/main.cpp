// otgate-server - northbound OPC UA server and Sparkplug publisher
//
// TODO(task 7): service body. The bootstrap, signal handling and
// shutdown path below are final; what runs between them is not yet built.

#include <cstdio>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"
#include "otgate/common/version.hpp"

int main(int argc, char** argv) {
    otgate::ServiceOptions options;
    options.component = "server";

    std::vector<std::string> remaining;
    const otgate::Status status =
        otgate::bootstrapService(argc, argv, options, remaining);

    // --help and --version report GoodShutdownEvent: print and exit 0.
    if (status == otgate::StatusCode::GoodShutdownEvent) {
        std::fputs(std::string{status.detail()}.c_str(), stdout);
        return 0;
    }
    if (!status) {
        std::fprintf(stderr, "otgate-server: %s\n", status.toString().c_str());
        return 1;
    }

    auto log = otgate::log::get("server");
    log->info("{} starting", otgate::versionString());
    log->warn("server service body is not implemented yet (task 7)");

    otgate::waitForShutdown([&log] { log->info("reload requested"); });

    log->info("server shutting down");
    otgate::log::shutdown();
    return 0;
}
