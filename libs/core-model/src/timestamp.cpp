#include "otgate/model/timestamp.hpp"

#include <fmt/format.h>

namespace otgate {
namespace {

// (369 years * 365 days) + 89 leap days, in 100 ns ticks. Checked here rather
// than trusted: the constant is load-bearing for every UA timestamp conversion.
static_assert(Timestamp::kUnixEpochInUaTicks ==
                  ((369LL * 365LL) + 89LL) * 86'400LL * 10'000'000LL,
              "UA epoch offset does not match its own derivation");

}  // namespace

Timestamp Timestamp::now() noexcept {
    const auto tp = std::chrono::system_clock::now();
    return Timestamp{
        Duration{std::chrono::duration_cast<Duration>(tp.time_since_epoch()).count()}};
}

std::string Timestamp::toIso8601() const {
    if (isNone()) {
        return "none";
    }

    const rep wholeSeconds = seconds();
    const rep fractionNanos = nanos_ - (wholeSeconds * 1'000'000'000);

    const std::chrono::sys_seconds secondsPoint{std::chrono::seconds{wholeSeconds}};
    const auto days = std::chrono::floor<std::chrono::days>(secondsPoint);
    const std::chrono::year_month_day date{days};
    const std::chrono::hh_mm_ss timeOfDay{secondsPoint - days};

    return fmt::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:09}Z",
                       static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                       static_cast<unsigned>(date.day()), timeOfDay.hours().count(),
                       timeOfDay.minutes().count(), timeOfDay.seconds().count(),
                       fractionNanos);
}

}  // namespace otgate
