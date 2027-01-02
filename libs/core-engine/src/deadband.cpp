#include "otgate/core/deadband.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "otgate/model/properties.hpp"

namespace otgate::core {

namespace {

/// The elapsed time between two source timestamps, or nullopt when either is
/// absent or time has gone backwards.
///
/// Backwards matters: a device whose clock steps back, or a store-and-forward
/// backfill interleaved with live data, produces a sample older than the last
/// stored one. Treating that as "a long time has passed" would fire the
/// heartbeat on every sample of the backfill.
[[nodiscard]] std::optional<std::chrono::milliseconds> elapsedSince(
    const Timestamp& earlier, const Timestamp& later) {
    if (!earlier.hasValue() || !later.hasValue()) {
        return std::nullopt;
    }
    const auto earlierNs = earlier.nanoseconds();
    const auto laterNs = later.nanoseconds();
    if (laterNs < earlierNs) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::nanoseconds{laterNs - earlierNs});
}

}  // namespace

std::optional<Variant::DeadbandMode> parseDeadbandMode(std::string_view name) noexcept {
    if (name == "none") {
        return Variant::DeadbandMode::None;
    }
    if (name == "absolute") {
        return Variant::DeadbandMode::Absolute;
    }
    if (name == "percent") {
        return Variant::DeadbandMode::Percent;
    }
    return std::nullopt;
}

std::string_view deadbandModeName(Variant::DeadbandMode mode) noexcept {
    switch (mode) {
        case Variant::DeadbandMode::None: return "none";
        case Variant::DeadbandMode::Absolute: return "absolute";
        case Variant::DeadbandMode::Percent: return "percent";
    }
    return "none";
}

ArchivePolicy archivePolicyOf(const Object& object) {
    ArchivePolicy policy;

    policy.archive = object.boolProperty(std::string{prop::kArchive}).value_or(true);

    // An unrecognised mode name leaves the default of None, which archives
    // everything. Falling back to "store it all" on a configuration we cannot
    // read is the only safe direction: the alternative is discarding data
    // because of a typo.
    if (const auto name =
            object.stringProperty(std::string{prop::kArchiveDeadbandMode})) {
        if (const auto mode = parseDeadbandMode(*name)) {
            policy.mode = *mode;
        }
    }

    policy.deadband =
        object.doubleProperty(std::string{prop::kArchiveDeadband}).value_or(0.0);

    // A deadband of zero in any mode is no deadband at all: |new - old| >= 0 is
    // true for every sample including an unchanged one, which would store MORE
    // than the default rather than less. Normalise it away so the rest of the
    // filter can treat mode == None as the single "no filtering" case.
    if (policy.deadband <= 0.0) {
        policy.mode = Variant::DeadbandMode::None;
        policy.deadband = 0.0;
    }

    const auto interval =
        object.intProperty(std::string{prop::kArchiveMaxInterval}).value_or(0);
    if (interval > 0) {
        policy.maxInterval = std::chrono::milliseconds{interval};
    }

    return policy;
}

void DeadbandFilter::setPolicy(ObjectId objectId, const ArchivePolicy& policy) {
    state_[objectId].policy = policy;
}

void DeadbandFilter::forget(ObjectId objectId) {
    state_.erase(objectId);
}

void DeadbandFilter::clear() {
    state_.clear();
}

bool DeadbandFilter::shouldArchive(ObjectId objectId, const VQT& value) {
    ++stats_.evaluated;

    const auto entry = state_.find(objectId);
    if (entry == state_.end()) {
        // No policy installed. An object the Core has not been told about
        // archives by default rather than being dropped - a value that arrives
        // ahead of its configuration is still a real reading.
        ++stats_.noPolicy;
        ++stats_.stored;
        return true;
    }

    TagState& tag = entry->second;

    if (!tag.policy.archive) {
        ++stats_.suppressed;
        return false;
    }

    const auto store = [&](std::uint64_t& reason) {
        ++reason;
        ++stats_.stored;
        tag.lastStored = value;
        return true;
    };

    if (tag.policy.mode == Variant::DeadbandMode::None) {
        ++stats_.noPolicy;
        ++stats_.stored;
        tag.lastStored = value;
        return true;
    }

    if (!tag.lastStored.has_value()) {
        return store(stats_.firstSample);
    }

    const VQT& previous = *tag.lastStored;

    // Rule 1: any quality transition is an event in its own right.
    if (previous.quality != value.quality) {
        return store(stats_.qualityChange);
    }

    // Rule 2: a type change cannot be compared numerically, and answering "no
    // significant change" would hide it. Arrays included - an array that gains
    // or loses an element is a different shape, and exceedsDeadband on arrays
    // is a whole-value comparison anyway.
    if (previous.value.type() != value.value.type() ||
        previous.value.isArray() != value.value.isArray()) {
        return store(stats_.typeChange);
    }

    // The heartbeat, before the deadband: a sample that would be suppressed is
    // stored anyway once the interval has passed, which is what keeps a flat
    // series answerable.
    if (tag.policy.maxInterval.count() > 0) {
        const auto elapsed = elapsedSince(previous.sourceTime, value.sourceTime);
        if (elapsed.has_value() && *elapsed >= tag.policy.maxInterval) {
            return store(stats_.heartbeat);
        }
    }

    if (value.value.exceedsDeadband(previous.value, tag.policy.mode,
                                    tag.policy.deadband)) {
        return store(stats_.exceeded);
    }

    ++stats_.suppressed;
    return false;
}

}  // namespace otgate::core
