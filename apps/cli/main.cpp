// otgate - engineering and administration CLI.
//
// Subcommands land with the features they drive:
//   discover   task 9   sweep a CIDR, probe, classify, propose datasources
//   browse     task 6   walk a datasource's tag tree
//   read/write task 6   read or write tags by path
//   tail       task 5   follow live VQT updates
//   model      task 2   import/export the object model

#include <algorithm>
#include <array>
#include <cstdio>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "otgate/common/log.hpp"
#include "otgate/common/service.hpp"
#include "otgate/common/version.hpp"

namespace {

constexpr std::string_view kSubcommandUsage =
    "Subcommands:\n"
    "  discover [--cidr <range>]  find industrial endpoints on the network\n"
    "  browse   <datasource>      list the tags an endpoint exposes\n"
    "  read     <path>...         read tag values\n"
    "  write    <path> <value>    write a tag value\n"
    "  tail     <path>...         follow live value updates\n"
    "  model    export|import     move the object model in or out\n";

/// Subcommand registry. Each entry gains a handler as its feature lands; until
/// then `task` names the work that will implement it, so the CLI reports what
/// is missing rather than just failing.
struct Subcommand {
    std::string_view name;
    int task;
};

constexpr std::array<Subcommand, 6> kSubcommands{{
    {"discover", 9},
    {"browse", 6},
    {"read", 6},
    {"write", 6},
    {"tail", 5},
    {"model", 2},
}};

const Subcommand* findSubcommand(std::string_view name) {
    const auto* const it = std::ranges::find(kSubcommands, name, &Subcommand::name);
    return it != kSubcommands.end() ? &*it : nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    otgate::ServiceOptions options;
    options.component = "cli";

    std::vector<std::string> remaining;
    const otgate::Status status =
        otgate::bootstrapService(argc, argv, options, remaining, kSubcommandUsage);

    if (status == otgate::StatusCode::GoodShutdownEvent) {
        std::fputs(std::string{status.detail()}.c_str(), stdout);
        return 0;
    }
    if (!status) {
        std::fprintf(stderr, "otgate: %s\n", status.toString().c_str());
        return 1;
    }

    if (remaining.empty()) {
        std::fputs(
            fmt::format("{}\n\n{}", otgate::versionString(), kSubcommandUsage).c_str(),
            stdout);
        return 0;
    }

    const std::string& name = remaining.front();
    if (const Subcommand* subcommand = findSubcommand(name)) {
        std::fprintf(stderr, "otgate: '%s' is not implemented yet (task %d)\n",
                     name.c_str(), subcommand->task);
        return 2;
    }

    std::fprintf(stderr, "otgate: unknown subcommand '%s'\n\n%s", name.c_str(),
                 std::string{kSubcommandUsage}.c_str());
    return 1;
}
