// HistoryStore - the archive.
//
// Interface first, MongoDB behind it. Two reasons that is not over-abstraction:
// the unit suite needs an in-memory store so the batching and aggregate logic
// can be tested without a database, and the aggregate read path has to produce
// identical answers for an OPC UA HA client and for the REST API - which is only
// guaranteed if both go through one implementation of one interface.

#ifndef OTGATE_REPOSITORY_HISTORY_STORE_HPP
#define OTGATE_REPOSITORY_HISTORY_STORE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/timestamp.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate::repository {

/// One archived value. Keyed by ObjectId, never by path: a rename must not
/// orphan history or graft it onto whatever later takes that name.
struct HistorySample {
    ObjectId objectId;
    VQT vqt;
};

/// Aggregate functions, named to match OPC UA Part 13 so the northbound HA
/// mapping is a lookup rather than a translation.
enum class Aggregate : std::uint8_t {
    /// Raw stored values, no aggregation.
    Raw,
    /// Value interpolated at each interval boundary.
    Interpolative,
    /// Arithmetic mean of the samples in the interval. Each sample counts once,
    /// regardless of how long it held.
    Average,
    /// Mean weighted by how long each value held. This is the one that is
    /// correct for an unevenly-sampled industrial tag: exception-reported data
    /// emits a sample only on change, so a plain Average over-weights a value
    /// that happened to be written twice in quick succession.
    TimeAverage,
    Minimum,
    Maximum,
    /// Number of samples in the interval.
    Count,
    /// Last minus first.
    Delta,
    /// Fraction of the interval covered by Good-quality samples, 0..100.
    /// Lets a consumer judge whether an aggregate is trustworthy, which a bare
    /// Average cannot convey.
    PercentGood,
};

[[nodiscard]] std::string_view aggregateName(Aggregate aggregate) noexcept;
[[nodiscard]] std::optional<Aggregate> parseAggregate(std::string_view name) noexcept;

/// One aggregated interval.
struct AggregateBin {
    Timestamp start;
    Timestamp end;

    /// Absent when the interval held no samples. A gap is not a zero: reporting
    /// 0.0 for an interval where a reactor temperature was simply not sampled
    /// would be actively misleading on a trend.
    std::optional<double> value;

    /// Quality of the aggregate itself, per UA Part 13 semantics: Good when the
    /// interval was fully covered by good data, Uncertain when partially.
    StatusCode quality{StatusCode::Good};

    /// How many raw samples contributed.
    std::uint32_t sampleCount{0};
};

/// A page of raw history. Cursor-based rather than offset-based: an offset into
/// a series that is still being written slides under you, so a paged export
/// would silently skip or duplicate samples.
struct HistoryPage {
    std::vector<HistorySample> samples;

    /// Pass back as `after` to continue. Absent when the page is the last one.
    std::optional<Timestamp> nextCursor;
};

struct RawQuery {
    ObjectId objectId;
    TimeRange range;

    /// Exclusive lower bound, for continuing a previous page.
    std::optional<Timestamp> after;

    /// Maximum samples in the page. Zero means unlimited, which is for bulk
    /// export only - a UI query must always set a bound.
    std::size_t limit{1000};

    /// Newest-first. Used by the UI, which wants the latest values immediately.
    bool descending{false};

    /// Include samples whose quality is Bad. Off by default: a trend should not
    /// plot a reading the device told us not to trust. Diagnostics turn it on.
    bool includeBad{false};
};

struct AggregateQuery {
    ObjectId objectId;
    TimeRange range;
    Aggregate aggregate{Aggregate::TimeAverage};

    /// Interval width. Zero means a single bin spanning the whole range.
    std::chrono::nanoseconds interval{0};

    /// Treat Uncertain samples as usable input. On by default, matching the
    /// model's position that Uncertain is degraded but meaningful.
    bool includeUncertain{true};
};

/// Statistics for a single archived tag, for the UI and for capacity planning.
struct SeriesInfo {
    ObjectId objectId;
    std::uint64_t sampleCount{0};
    Timestamp firstSample;
    Timestamp lastSample;
};

class HistoryStore {
public:
    virtual ~HistoryStore() = default;

    HistoryStore() = default;
    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;
    HistoryStore(HistoryStore&&) = delete;
    HistoryStore& operator=(HistoryStore&&) = delete;

    /// Append samples. Implementations should write them as one bulk operation.
    ///
    /// Must be idempotent for a repeated (objectId, sourceTime) pair, because
    /// store-and-forward replays after a reconnect and the Connector cannot
    /// know how much of its last batch landed. Without idempotence a backfill
    /// duplicates samples and every aggregate over that window is wrong.
    [[nodiscard]] virtual Status write(std::span<const HistorySample> samples) = 0;

    [[nodiscard]] virtual Result<HistoryPage> readRaw(const RawQuery& query) = 0;

    [[nodiscard]] virtual Result<std::vector<AggregateBin>> readAggregate(
        const AggregateQuery& query) = 0;

    /// Most recent sample at or before @p at. Needed by Interpolative and by
    /// "value as of" queries, and it is what lets a trend draw the leading edge
    /// of a window whose first sample predates it.
    [[nodiscard]] virtual Result<std::optional<HistorySample>> readValueAt(
        ObjectId objectId, Timestamp at) = 0;

    [[nodiscard]] virtual Result<SeriesInfo> seriesInfo(ObjectId objectId) = 0;

    /// Delete samples in a range. Retention enforcement and operator-driven
    /// correction of a known-bad window.
    [[nodiscard]] virtual Status erase(ObjectId objectId, TimeRange range) = 0;

    /// Flush anything buffered. Called on shutdown.
    [[nodiscard]] virtual Status flush() = 0;
};

/// Compute aggregates from raw samples.
///
/// Free function rather than a method so every HistoryStore implementation -
/// MongoDB, in-memory, a future Timescale backend - produces identical numbers,
/// and so the logic is unit-testable without any database at all.
///
/// @param samples    ordered by sourceTime, ascending
/// @param priorValue last sample at or before range.start, for interpolation
///                   and time-weighting across the leading edge
[[nodiscard]] std::vector<AggregateBin> computeAggregate(
    std::span<const HistorySample> samples, const AggregateQuery& query,
    const std::optional<HistorySample>& priorValue);

}  // namespace otgate::repository

#endif  // OTGATE_REPOSITORY_HISTORY_STORE_HPP
