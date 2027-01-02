// Exception reporting: what actually gets stored.
//
// A driver reports a value; this decides whether the archive keeps it. That is
// the difference between a gateway that is affordable at 100,000 tags and one
// that is not, and it is also the easiest place in the whole system to lose
// data without noticing.
//
// THE DEFAULT IS TO STORE EVERYTHING. Deadband is opt-in per tag. "Archive all
// tags in real time" is the requirement, and a default that discards data is a
// default an operator has to know to turn off - by which time the samples are
// gone and no replay brings them back. A plant that cannot afford every value
// turns it on deliberately, per tag, knowing what it gives up.
//
// THREE RULES THAT ARE NOT NEGOTIABLE, each of which exists because the obvious
// implementation gets it wrong:
//
//   1. A quality change is always stored. A tag that goes Bad and comes back
//      must show both transitions, whatever its value did. Suppressing a fault
//      because the number did not move enough is how an archive comes to show a
//      healthy signal across an outage.
//   2. A type change is always stored. Comparing an Int32 against a Double
//      through a numeric deadband is meaningful, but comparing a Double against
//      a String is not, and the answer "no significant change" is wrong in a
//      way that hides the event that matters.
//   3. The first sample for a tag is always stored. There is nothing to compare
//      against, and a series that begins at its first *change* has no starting
//      value - every aggregate over the first window is then computed from a
//      leading edge that does not exist.
//
// The heartbeat (archiveMaxIntervalMs) is the fourth thing, and it is what
// makes a deadbanded series answerable at all: a tag flat for a week otherwise
// has one sample at the start of it, and a query for Tuesday afternoon has
// nothing in range. With a heartbeat the series always has a sample within a
// bounded distance of any instant.

#ifndef OTGATE_CORE_DEADBAND_HPP
#define OTGATE_CORE_DEADBAND_HPP

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_map>

#include "otgate/model/object.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate::core {

/// Per-tag archiving policy, resolved once from an object's properties when a
/// configuration is applied - never looked up per sample.
struct ArchivePolicy {
    /// False stores nothing for this object. It still serves its live value
    /// northbound, which is the point of having it separate from "enabled".
    bool archive{true};

    Variant::DeadbandMode mode{Variant::DeadbandMode::None};
    double deadband{0.0};

    /// Store regardless of deadband once this long has passed. Zero disables.
    std::chrono::milliseconds maxInterval{0};

    [[nodiscard]] bool operator==(const ArchivePolicy& other) const = default;
};

/// Read the policy off an object. Absent properties mean the default, which is
/// "store every value": a tag with no archiving configuration at all archives
/// everything, and a tag whose deadband mode is misspelled archives everything
/// rather than silently discarding.
[[nodiscard]] ArchivePolicy archivePolicyOf(const Object& object);

/// Parse a deadband mode name. Returns nullopt for anything unrecognised, so a
/// caller can tell "absent" from "wrong" and log the difference.
[[nodiscard]] std::optional<Variant::DeadbandMode> parseDeadbandMode(
    std::string_view name) noexcept;

[[nodiscard]] std::string_view deadbandModeName(Variant::DeadbandMode mode) noexcept;

/// Why a sample was stored. Kept because "how much is this deadband actually
/// saving, and is it suppressing anything it should not?" is a question an
/// operator asks, and without counters the only answer is a guess.
struct DeadbandStats {
    std::uint64_t evaluated{0};
    std::uint64_t stored{0};
    std::uint64_t suppressed{0};

    std::uint64_t firstSample{0};    ///< nothing to compare against
    std::uint64_t qualityChange{0};  ///< rule 1
    std::uint64_t typeChange{0};     ///< rule 2
    std::uint64_t heartbeat{0};      ///< max interval elapsed
    std::uint64_t exceeded{0};       ///< the value genuinely moved
    std::uint64_t noPolicy{0};       ///< no deadband configured: always stored
};

/// Decides, per object, whether a sample is archived.
///
/// Holds the last STORED sample per object, not the last seen one. Comparing
/// against the last seen value lets a slow drift cross any deadband without
/// ever being recorded: each step is under the threshold, so nothing is stored,
/// and the tag walks from 0 to 100 leaving no trace. Comparing against the last
/// stored value is what makes the deadband a bound on archive error.
///
/// Not thread-safe. One per ingestion thread, or guarded by its caller.
class DeadbandFilter {
public:
    /// Install or replace an object's policy. Clears nothing: a tag whose
    /// deadband is widened keeps its last stored value as the comparison base,
    /// which is what an operator expects from an edit mid-run.
    void setPolicy(ObjectId objectId, const ArchivePolicy& policy);

    /// Drop an object entirely - it left the configuration. Its last stored
    /// value goes with it, so if it comes back its first sample is stored.
    void forget(ObjectId objectId);

    /// Forget every object. For a configuration reload.
    void clear();

    [[nodiscard]] std::size_t trackedObjects() const noexcept { return state_.size(); }

    /// The decision. True means archive this sample.
    ///
    /// An object with no policy installed is archived: an unconfigured tag
    /// defaults to being kept, never to being dropped.
    [[nodiscard]] bool shouldArchive(ObjectId objectId, const VQT& value);

    [[nodiscard]] const DeadbandStats& stats() const noexcept { return stats_; }

private:
    struct TagState {
        ArchivePolicy policy;
        std::optional<VQT> lastStored;
    };

    std::unordered_map<ObjectId, TagState> state_;
    DeadbandStats stats_;
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_DEADBAND_HPP
