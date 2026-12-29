#include "otgate/common/version.hpp"

#include <string>

#include <fmt/format.h>

namespace otgate {

std::string_view versionString() noexcept {
    // Built once; returned as a view into storage with static lifetime.
    static const std::string kCached =
        fmt::format("otgate {} ({})", kVersion, kGitRevision);
    return kCached;
}

}  // namespace otgate
