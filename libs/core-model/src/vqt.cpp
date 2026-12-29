#include "otgate/model/vqt.hpp"

#include <fmt/format.h>

namespace otgate {

std::string VQT::toString() const {
    return fmt::format("{} [{}] @{}", value.toString(), statusName(quality),
                       sourceTime.toIso8601());
}

}  // namespace otgate
