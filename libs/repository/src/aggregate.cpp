#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

#include "otgate/repository/history_store.hpp"

namespace otgate::repository {
namespace {

struct AggregateName {
    Aggregate aggregate;
    std::string_view name;
};

constexpr std::array<AggregateName, 10> kAggregateNames{{
    {Aggregate::Raw, "Raw"},
    {Aggregate::Interpolative, "Interpolative"},
    {Aggregate::Average, "Average"},
    {Aggregate::TimeAverage, "TimeAverage"},
    {Aggregate::Minimum, "Minimum"},
    {Aggregate::Maximum, "Maximum"},
    {Aggregate::Count, "Count"},
    {Aggregate::Delta, "Delta"},
    {Aggregate::PercentGood, "PercentGood"},
    // Input alias only - never emitted, because the name lookup stops at the
    // first entry carrying a given enumerator.
    {Aggregate::Raw, "None"},
}};

/// A stretch of time over which one value held.
///
/// Industrial history is exception-reported: a sample is emitted on change, so
/// a value holds from its own timestamp until the next sample. Reconstructing
/// those stretches is what makes TimeAverage correct, and it is the reason a
/// plain Average is usually wrong for this data - Average weights a value that
/// was written twice in a second the same as one that held for an hour.
struct Segment {
    double value;
    StatusCode quality;
    std::chrono::nanoseconds duration;
};

/// Usable means "carries a number we are willing to aggregate". A Bad sample
/// never qualifies: the device told us not to trust it.
bool isUsableSample(const HistorySample& sample, bool includeUncertain) {
    if (!sample.vqt.value.numericValue().has_value()) {
        return false;
    }
    if (sample.vqt.isGood()) {
        return true;
    }
    return includeUncertain && sample.vqt.isUncertain();
}

/// Build the stretches covering [binStart, binEnd).
///
/// @param carry the sample whose value held at binStart, if any
std::vector<Segment> buildSegments(const std::optional<HistorySample>& carry,
                                   std::span<const HistorySample> binSamples,
                                   Timestamp binStart, Timestamp binEnd,
                                   bool includeUncertain) {
    std::vector<Segment> segments;
    segments.reserve(binSamples.size() + 1);

    Timestamp cursor = binStart;
    std::optional<HistorySample> held = carry;

    const auto close = [&](Timestamp until) {
        if (until > cursor && held && isUsableSample(*held, includeUncertain)) {
            segments.push_back(Segment{*held->vqt.value.numericValue(), held->vqt.quality,
                                       until - cursor});
        }
    };

    for (const auto& sample : binSamples) {
        close(sample.vqt.sourceTime);
        cursor = std::max(cursor, sample.vqt.sourceTime);
        held = sample;
    }
    close(binEnd);

    return segments;
}

}  // namespace

std::string_view aggregateName(Aggregate aggregate) noexcept {
    const auto* const it =
        std::ranges::find(kAggregateNames, aggregate, &AggregateName::aggregate);
    return it != kAggregateNames.end() ? it->name : std::string_view{"Unknown"};
}

std::optional<Aggregate> parseAggregate(std::string_view name) noexcept {
    const auto* const it =
        std::ranges::find_if(kAggregateNames, [name](const AggregateName& entry) {
            return std::ranges::equal(entry.name, name, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            });
        });
    return it != kAggregateNames.end() ? std::optional{it->aggregate} : std::nullopt;
}

std::vector<AggregateBin> computeAggregate(
    std::span<const HistorySample> samples, const AggregateQuery& query,
    const std::optional<HistorySample>& priorValue) {
    std::vector<AggregateBin> bins;

    if (query.range.isEmpty()) {
        return bins;
    }

    const auto totalSpan = query.range.duration();
    // A zero interval means one bin spanning the whole range.
    const auto interval = query.interval.count() > 0 ? query.interval : totalSpan;

    // Bound the bin count before allocating. A 1 ns interval over a one-year
    // range would otherwise build 3e16 bins and take the process down; a caller
    // asking for that has made a units mistake, and a historian must not die of
    // one. Returning no bins reads as "no data" rather than as a wrong answer.
    constexpr std::uint64_t kMaxBins = 1'000'000;
    const auto binCount =
        static_cast<std::uint64_t>((totalSpan.count() / interval.count()) +
                                   ((totalSpan.count() % interval.count() != 0) ? 1 : 0));
    if (binCount > kMaxBins) {
        return bins;
    }
    bins.reserve(static_cast<std::size_t>(binCount));

    std::optional<HistorySample> carry = priorValue;
    std::size_t sampleIndex = 0;

    for (Timestamp binStart = query.range.start; binStart < query.range.end;
         binStart += interval) {
        // The final bin is clipped, so an aggregate never covers time outside
        // the range the caller asked about.
        const Timestamp binEnd = std::min(binStart + interval, query.range.end);

        const std::size_t firstInBin = sampleIndex;
        while (sampleIndex < samples.size() &&
               samples[sampleIndex].vqt.sourceTime < binEnd) {
            ++sampleIndex;
        }
        const std::span<const HistorySample> binSamples =
            samples.subspan(firstInBin, sampleIndex - firstInBin);

        AggregateBin bin;
        bin.start = binStart;
        bin.end = binEnd;
        bin.sampleCount = static_cast<std::uint32_t>(binSamples.size());

        const auto segments =
            buildSegments(carry, binSamples, binStart, binEnd, query.includeUncertain);

        // Coverage drives the aggregate's own quality. A consumer has to be able
        // to tell that an average came from half an interval of data, which is
        // exactly what UA Part 13 uses Uncertain to say.
        std::chrono::nanoseconds covered{0};
        std::chrono::nanoseconds goodCovered{0};
        for (const auto& segment : segments) {
            covered += segment.duration;
            if (otgate::isGood(segment.quality)) {
                goodCovered += segment.duration;
            }
        }
        const auto binSpan = binEnd - binStart;
        if (binSpan.count() > 0 && covered >= binSpan) {
            bin.quality = goodCovered >= binSpan ? StatusCode::Good
                                                 : StatusCode::UncertainDataSubNormal;
        } else if (covered.count() > 0) {
            bin.quality = StatusCode::UncertainDataSubNormal;
        } else {
            bin.quality = StatusCode::BadNoData;
        }

        // Usable numbers inside the bin, for the sample-counting functions.
        std::vector<double> values;
        values.reserve(binSamples.size());
        for (const auto& sample : binSamples) {
            if (isUsableSample(sample, query.includeUncertain)) {
                values.push_back(*sample.vqt.value.numericValue());
            }
        }
        switch (query.aggregate) {
            case Aggregate::Count:
                // Count is defined even when it is zero: "no samples" is a real
                // answer, unlike a zero average.
                bin.value = static_cast<double>(binSamples.size());
                bin.quality = StatusCode::Good;
                break;

            case Aggregate::PercentGood:
                bin.value = binSpan.count() > 0
                                ? (100.0 * static_cast<double>(goodCovered.count()) /
                                   static_cast<double>(binSpan.count()))
                                : 0.0;
                bin.quality = StatusCode::Good;
                break;

            case Aggregate::Average:
                if (!values.empty()) {
                    double sum = 0.0;
                    for (const double v : values) {
                        sum += v;
                    }
                    bin.value = sum / static_cast<double>(values.size());
                }
                break;

            case Aggregate::TimeAverage:
                if (covered.count() > 0) {
                    double weighted = 0.0;
                    for (const auto& segment : segments) {
                        weighted +=
                            segment.value * static_cast<double>(segment.duration.count());
                    }
                    bin.value = weighted / static_cast<double>(covered.count());
                }
                break;

            case Aggregate::Minimum:
            case Aggregate::Maximum: {
                // The carried value counts. It WAS the value during part of this
                // interval even though its sample is timestamped earlier, and
                // excluding it would miss a peak reached just before the
                // boundary and held across it.
                const bool wantMin = query.aggregate == Aggregate::Minimum;
                std::optional<double> extreme;
                const auto consider = [&extreme, wantMin](double candidate) {
                    if (!extreme) {
                        extreme = candidate;
                    } else if (wantMin) {
                        extreme = std::min(*extreme, candidate);
                    } else {
                        extreme = std::max(*extreme, candidate);
                    }
                };
                for (const auto& segment : segments) {
                    consider(segment.value);
                }
                for (const double v : values) {
                    consider(v);
                }
                bin.value = extreme;
                break;
            }

            case Aggregate::Delta: {
                // Change across the interval, measured from the value in force
                // at its start - which is the carried value only when no sample
                // lands exactly on the boundary. An interval with no samples but
                // a known carried value has a delta of zero: the value genuinely
                // did not move, one of the few cases where zero is the right
                // answer for a bin containing nothing.
                std::optional<double> startValue;
                std::optional<double> endValue;
                if (!segments.empty()) {
                    startValue = segments.front().value;
                    endValue = segments.back().value;
                }
                if (!values.empty()) {
                    endValue = values.back();
                }
                if (startValue && endValue) {
                    bin.value = *endValue - *startValue;
                }
                break;
            }

            case Aggregate::Interpolative:
            case Aggregate::Raw:
                // Stepped interpolation: the value in force at the bin start.
                // Industrial tags are stepped by default - a setpoint does not
                // ramp between two reported values, it changes at the moment it
                // was written - so sloped interpolation would invent readings
                // that never existed.
                //
                // The first segment is exactly that value: a sample timestamped
                // on the boundary supersedes the carried value there, so taking
                // the carry directly would report a value that had already been
                // overwritten at the instant asked about.
                if (!segments.empty()) {
                    bin.value = segments.front().value;
                }
                break;
        }

        bins.push_back(bin);

        // The last sample of this bin is what holds into the next.
        if (!binSamples.empty()) {
            carry = binSamples.back();
        }
    }

    return bins;
}

}  // namespace otgate::repository
